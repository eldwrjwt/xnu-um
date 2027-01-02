// SPDX-License-Identifier: BSD-2-Clause-Patent
/* a64-text: takes the place of the host's main.c, without XNU and without any Apple file. Changed copies of code pages
 * (a64text.c) in guest processes: executable mappings show the copy, all others the file, after every way
 * to get there. The file is made here. */
#define _GNU_SOURCE
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <unistd.h>
#include "runtime.h"
#include "runtime_int.h"
#include "inproc.h"
#include "um/hostops_b.h"
#include "um_skas.h"
#include "a64text.h"

#define PG 16384ul
#define NP 8u
#define U 0x200000000ull
#define R UM_PROT_READ
#define X UM_PROT_EXEC
enum { RRO = 0xd53bd060u, RW = 0xd53bd040u, RET = 0xd65f03c0u, BRK = 0xd4200ee0u };
static const uint64_t ORIG = RRO | (uint64_t)RET << 32, COPY = RW | (uint64_t)RET << 32;

static struct um_hostops O;
static um_as_t A[2];
static int g_bad, g_n;
#define CHECK(c, ...) do { \
	g_n++; \
	if (!(c)) { \
		g_bad++; \
		printf("BAD line %d: ", __LINE__); printf(__VA_ARGS__); printf("\n"); \
	} } while (0)

struct job { void (*fn)(struct job *); uint64_t va, v[NP]; int64_t rc; struct um_uregs r; struct um_uevent ev;
    um_uthread_t ut; _Atomic int stop, done; uint64_t n, other; };
static void job_main(void *a) { struct job *j = a; j->fn(j); atomic_store(&j->done, 1); }
static void start(um_as_t as, struct job *j)
{
	atomic_store(&j->done, 0);
	if (um_skas_ip_thread(as, job_main, j)) { printf("BAD thread\n"); fflush(stdout); um_host_exit(3); }
}
static void finish(struct job *j) { while (!atomic_load(&j->done)) usleep(20); }

/* no isolation: a thread in the process reads and calls the program's pages itself */
static void j_peek(struct job *j)
{
	for (unsigned i = 0; i < NP; i++) j->v[i] = *(volatile uint64_t *)(j->va + i * PG + 64);
}
static void j_call(struct job *j)
{
	j->v[0] = ((uint64_t (*)(void))(uintptr_t)(j->va + 64))(); j->v[1] = (uint64_t)(uintptr_t)__builtin_thread_pointer();
}
static void j_run(struct job *j) { j->rc = O.uthread_run(j->ut, &j->r, &j->ev); }
static void j_loop(struct job *j)
{
	while (!atomic_load(&j->stop)) {
		const uint64_t v = *(volatile uint64_t *)(j->va + 64);
		j->n++;
		if (v != ORIG && v != COPY) j->other++;
	}
}
static struct job J, L;
static void look(um_as_t as, uint64_t va, unsigned copies, int line)
{
	J.fn = j_peek; J.va = va;
	start(as, &J); finish(&J);
	for (unsigned i = 0; i < NP; i++) {
		g_n++;
		if (J.v[i] != (copies >> i & 1 ? COPY : ORIG)) { g_bad++; printf("BAD line %d: page %u shows %llx\n", line, i,
		    (unsigned long long)J.v[i]); }
	}
}
#define LOOK(as, va, copies) look(as, va, copies, __LINE__)

static int newfile(void)
{
	const int fd = memfd_create("tc-file", 0);
	CHECK(fd >= 0 && ftruncate(fd, NP * PG) == 0, "file");
	for (unsigned i = 0; i < NP; i++) CHECK(pwrite(fd, &ORIG, 8, (off_t)(i * PG + 64)) == 8, "file page");
	return fd;
}

int main(int argc, char **argv)
{
	um_ip_share_self(argc, &argv);
	setvbuf(stdout, NULL, _IOLBF, 0);
	if (prctl(60, 15, 0, 0, 0)) perror("pointer keys off");
	const struct um_runtime_cfg cfg = { .ncpus = 1, .mem_size = 256ull << 20, .phys_base = 0x800000000ull,
	    .host_mem = 64ull << 20, .vcpu_stack = 1ull << 20 };
	if (um_runtime_init(&cfg)) return 1;
	um_ip_init();
	if (!um_ip_on) { printf("BAD guest processes are off\n"); return 1; }
	um_runtime_fill_ops(&O);
	um_install_modules(&O);
	if (!O.text_copy) { printf("BAD no text_copy\n"); fflush(stdout); um_host_exit(1); }
	for (int i = 0; i < 2; i++) if (um_skas_ip_as_create2(&A[i], 0)) { printf("BAD create\n"); fflush(stdout);
	    um_host_exit(3); }

	static uint32_t pg[PG / 4];
	uint64_t pa = 0;
	int fd = newfile();
	CHECK(um_dax_map_fd(fd, 0, NP * PG, &pa) == 0 && pa, "extent");
	memcpy((uint8_t *)pg + 64, &COPY, 8);
	CHECK(O.text_copy(pa + 2 * PG, pg) == 0 && O.text_copy(pa + 5 * PG, pg) == 0 && um_a64_text_count() == 2,
	    "two copies");
	pg[100] = 0xd503201fu;
	CHECK(O.text_copy(pa + 3 * PG, pg) == -1 /* EPERM */ && um_a64_text_count() == 2, "any other change is refused");
	pg[100] = 0;

	/* map, change of rights in both directions, whole and in part, map again over it */
	CHECK(O.as_map(A[0], U, pa, NP * PG, R) == 0, "map r");
	LOOK(A[0], U, 0);
	CHECK(O.as_protect(A[0], U, NP * PG, R | X) == 0, "to rx");
	LOOK(A[0], U, 1 << 2 | 1 << 5);
	CHECK(O.as_protect(A[0], U + PG, 2 * PG, R) == 0, "part to r");
	LOOK(A[0], U, 1 << 5);
	CHECK(O.as_protect(A[0], U, NP * PG, R | X) == 0, "mixed to rx");
	LOOK(A[0], U, 1 << 2 | 1 << 5);
	CHECK(O.as_protect(A[0], U, NP * PG, R) == 0, "back to r");
	LOOK(A[0], U, 0);
	CHECK(O.as_protect(A[0], U, NP * PG, R | UM_PROT_WRITE) < 0 && O.as_map(A[0], U, pa, PG, R | UM_PROT_WRITE | X) < 0,
	    "no write");
	CHECK(O.as_map(A[0], U, pa, NP * PG, R | X) == 0, "map rx over it");
	LOOK(A[0], U, 1 << 2 | 1 << 5);
	CHECK(O.as_map(A[1], U, pa, NP * PG, R) == 0 && O.as_protect(A[1], U + 2 * PG, PG, R | X) == 0, "second process");
	LOOK(A[1], U, 1 << 2);
	LOOK(A[0], U, 1 << 2 | 1 << 5);
	/* from the process itself, no helper */
	const struct um_as_op op[3] = { { .op = 2, .va = U, .size = NP * PG },
	    { .op = 1, .va = U, .pa = pa, .size = NP * PG, .prot = R },
	    { .op = 3, .va = U + 4 * PG, .size = 2 * PG, .prot = R | X } };
	CHECK(O.as_batch(A[1], op, 3) == 0, "batch");
	LOOK(A[1], U, 1 << 5);

	/* it runs: the changed word gives the thread pointer, the original one 0 */
	J.fn = j_call; J.va = U + 2 * PG;
	start(A[0], &J); finish(&J);
	CHECK(J.v[0] == J.v[1] && J.v[0], "copy called: %llx, thread pointer %llx", (unsigned long long)J.v[0],
	    (unsigned long long)J.v[1]);
	J.va = U;
	start(A[0], &J); finish(&J);
	CHECK(J.v[0] == 0, "original called: %llx", (unsigned long long)J.v[0]);
	/* as a user thread: x0 = the thread register that XNU gave it */
	const uint32_t brk = BRK;
	CHECK(pwrite(fd, &brk, 4, (off_t)(6 * PG + 68)) == 4, "file page");
	pg[17] = BRK;
	CHECK(O.text_copy(pa + 6 * PG, pg) == 0 && O.as_map(A[0], U + 6 * PG, pa + 6 * PG, PG, R | X) == 0 &&
	    O.uthread_create(A[0], &J.ut) == 0, "third copy");
	memset(&J.r, 0, sizeof(J.r));
	J.r.pc = U + 6 * PG + 64;
	J.r.tpidrro_el0 = 0x7654321000ull;
	J.fn = j_run;
	start(A[0], &J); finish(&J);
	CHECK(J.rc == 0 && J.ev.kind == UM_UEV_EXCEPTION && J.r.x[0] == 0x7654321000ull && J.r.pc == U + 6 * PG + 68,
	    "user run: rc %lld kind %u x0 %llx pc %llx",
	      (long long)J.rc, J.ev.kind, (unsigned long long)J.r.x[0], (unsigned long long)J.r.pc);
	CHECK(O.uthread_destroy(J.ut) == 0, "thread destroy");
	pg[17] = RET;

	/* the file changes in place: the copy is not shown by a new mapping */
	const uint64_t z = 0x1111111122222222ull;
	CHECK(pwrite(fd, &z, 8, (off_t)(5 * PG + 64)) == 8 && O.text_copy(pa + 5 * PG, NULL) == 0 &&
	    O.as_map(A[0], U + 5 * PG, pa + 5 * PG, PG, R | X) == 0, "drop");
	J.fn = j_peek; J.va = U;
	start(A[0], &J); finish(&J);
	CHECK(J.v[5] == z, "the file again: %llx", (unsigned long long)J.v[5]);

	/* a program reads the page while its rights change */
	memset(&L, 0, sizeof(L));
	L.fn = j_loop; L.va = U + 2 * PG;
	start(A[0], &L);
	uint64_t t = um_now_ns();
	for (int i = 0; i < 5000; i++) if (O.as_protect(A[0], U + 2 * PG, PG, i & 1 ? R | X : R)) { CHECK(0, "round %d", i);
	    break; }
	t = um_now_ns() - t;
	atomic_store(&L.stop, 1);
	finish(&L);
	CHECK(L.other == 0 && L.n > 1000, "reader: %llu reads, %llu wrong", (unsigned long long)L.n,
	    (unsigned long long)L.other);

	/* extents come and go: no copy stays, no copy of an older file shows */
	CHECK(O.as_unmap(A[0], U, NP * PG) == 0 && O.as_unmap(A[1], U, NP * PG) == 0 && um_dax_unmap(pa, NP * PG) == 0 &&
	    um_a64_text_count() == 0, "extent gone: %u copies", um_a64_text_count());
	close(fd);
	for (int i = 0; i < 300 && !g_bad; i++) {
		fd = newfile();
		CHECK(um_dax_map_fd(fd, 0, NP * PG, &pa) == 0, "extent %d", i);
		const unsigned k = (unsigned)i % NP;
		CHECK(O.as_map(A[i & 1], U, pa, NP * PG, R | X) == 0, "map %d", i);
		LOOK(A[i & 1], U, 0);
		CHECK(O.text_copy(pa + k * PG, pg) == 0 && O.as_map(A[i & 1], U, pa, NP * PG, R | X) == 0, "copy %d", i);
		LOOK(A[i & 1], U, 1u << k);
		CHECK(O.as_unmap(A[i & 1], U, NP * PG) == 0 && um_dax_unmap(pa, NP * PG) == 0 && um_a64_text_count() == 0, "end %d",
		    i);
		close(fd);
	}
	/* pages of guest RAM with a copy (the kernel's copy of a file's last page) */
	const uint64_t ram = um_physmem_base() + (128ull << 20);
	uint8_t *rp = um_phys_to_host(ram);
	memset(rp, 0, NP * PG);
	for (unsigned i = 0; i < NP; i++) memcpy(rp + i * PG + 64, &ORIG, 8);
	for (int i = 0; i < 100 && !g_bad; i++) {
		const unsigned k = (unsigned)i % NP;
		CHECK(O.text_copy(ram + k * PG, pg) == 0 && um_a64_text_count() == 1, "RAM copy %d", i);
		CHECK(O.as_map(A[i & 1], U, ram, NP * PG, R | X) == 0, "RAM map %d", i);
		LOOK(A[i & 1], U, 1u << k);
		CHECK(O.as_protect(A[i & 1], U, NP * PG, R) == 0, "RAM to r");
		LOOK(A[i & 1], U, 0);
		CHECK(O.as_protect(A[i & 1], U, NP * PG, R | X) == 0, "RAM to rx");
		LOOK(A[i & 1], U, 1u << k);
		CHECK(memcmp(rp + k * PG + 64, &ORIG, 8) == 0, "RAM itself unchanged");
		CHECK(O.as_unmap(A[i & 1], U, NP * PG) == 0 && O.text_copy(ram + k * PG, NULL) == 0 && um_a64_text_count() == 0,
		    "RAM copy ends");
		CHECK(O.as_map(A[i & 1], U, ram, NP * PG, R | X) == 0, "RAM map again");
		LOOK(A[i & 1], U, 0);
		CHECK(O.as_unmap(A[i & 1], U, NP * PG) == 0, "RAM unmap");
	}
	pg[100] = 0xd503201fu;
	CHECK(O.text_copy(ram, pg) == -1 && um_a64_text_count() == 0, "RAM: any other change is refused");
	pg[100] = 0;
	/* one address space ends with a copy mapped: the last line names the other one only */
	fd = newfile();
	CHECK(um_dax_map_fd(fd, 0, NP * PG, &pa) == 0 && O.text_copy(pa, pg) == 0 &&
	    O.as_map(A[1], U, pa, NP * PG, R | X) == 0 && O.as_destroy(A[1]) == 0, "end with a copy");
	CHECK(O.as_map(A[1], U, pa, PG, R) < 0 && O.as_destroy(A[1]) < 0, "a destroyed one is refused");
	CHECK(um_dax_unmap(pa, NP * PG) == 0 && um_a64_text_count() == 0, "extent of it");
	usleep(300000);
	printf("%s: %d checks, %d bad; reader %llu reads; change of rights with a copy %llu ns\n", g_bad ? "FAIL" : "PASS",
	    g_n, g_bad, (unsigned long long)L.n, (unsigned long long)t / 5000);
	fflush(stdout);
	um_host_exit(g_bad != 0);
}
