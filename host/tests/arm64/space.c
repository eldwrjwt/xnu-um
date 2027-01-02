// SPDX-License-Identifier: BSD-2-Clause-Patent
/* a64-space MODE: takes the place of the host's main.c, without XNU: user memory on both sides of the kernel in guest
 * processes (user/skas/arm64/skas_arm64.c). User code is a few instructions of our own.
 * full:  two address spaces; every page and edge, operations made in the process itself (1) and from the server (2)
 * reuse: 300 address spaces one after another with pages in both parts; none may see a page of the one before; memory
 * at the end
 * fresh: the same without using a process again; paced, rpaced: both with 10 ms between them, so that the ended ones
 * are gone in time
 * slide: pages of the slide window (mem/mem.c, the real one) in two guest processes at once, beside pages of RAM
 * and of a file
 * mem:   heap of the host per address space, 100 of them (also builds with the old sources: -DOLD) */
#define _GNU_SOURCE
#include <malloc.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <fcntl.h>
#include <unistd.h>
#include "runtime.h"
#include "runtime_int.h"
#include "inproc.h"
#include "um/hostops_b.h"
#include "um_skas.h"
#define PG 16384ull
#define PHYS 0x800000000ull
#define LO (4ull << 30)
#define TOP (1ull << 47)
#define MID 0x600000000000ull
enum { R = UM_PROT_READ, W = UM_PROT_WRITE, X = UM_PROT_EXEC };
enum { I_SVC = 0, I_LDR = 32, I_STR = 48 };
static struct um_hostops O;
static _Atomic int n_chk, n_bad;
static void say(const char *f, ...)
{
	char b[400];
	va_list ap;
	va_start(ap, f);
	const int n = vsnprintf(b, sizeof(b), f, ap);
	va_end(ap);
	(void)!write(1, b, (size_t)(n < (int)sizeof(b) ? n : (int)sizeof(b) - 1));
}
#define CK(c, f, ...) do { \
	atomic_fetch_add(&n_chk, 1); \
	if (!(c)) { \
		atomic_fetch_add(&n_bad, 1); \
		say("BAD line %d: " f "\n", __LINE__, ##__VA_ARGS__); \
	} } while (0)

struct job { um_as_t as; um_uthread_t u; int no; void (*fn)(struct job *); uint64_t va, pa; _Atomic int go, done; };
static uint64_t pa_code(void) { return PHYS + 64 * PG; }
static uint64_t pa_data(int no, int i) { return PHYS + (uint64_t)(128 + no * 32 + i) * PG; }
static uint64_t *host(uint64_t pa) { return um_phys_to_host(pa); }

/* one instruction of user code at pc; then brk */
static struct um_uevent step(struct job *j, uint64_t pc, uint64_t x1, uint64_t x2, struct um_uregs *r)
{
	struct um_uevent e;
	memset(r, 0, sizeof(*r));
	r->x[0] = 42; r->x[1] = x1; r->x[2] = x2;
	/* a system call that reaches Linux ends the process, and the watcher the
	   test */
	r->x[8] = r->x[16] = SYS_exit_group;
	r->pc = pc;
	r->sp = 0x1000;
	do {
		const int64_t rc = O.uthread_run(j->u, r, &e);
		if (rc) { CK(0, "run %lld", (long long)rc); break; }
	} while (e.kind == UM_UEV_INTERRUPT);
	return e;
}
static int brk_at(const struct um_uevent *e, const struct um_uregs *r, uint64_t pc)
{
	return e->kind == UM_UEV_EXCEPTION && e->host_signo == SIGTRAP && r->pc == pc && e->imm16 == 0x77;
}

static int far_op(struct job *j, int op, uint64_t va, uint64_t pa, uint64_t n, uint32_t p, int64_t *r);
static int64_t op(struct job *j, int k, uint64_t va, uint64_t pa, uint64_t n, uint32_t p)
{
	int64_t r;
	if (far_op(j, k, va, pa, n, p, &r)) return r;
	return k == 1 ? O.as_map(j->as, va, pa, n, p) : k == 2 ? O.as_unmap(j->as, va, n) : O.as_protect(j->as, va, n, p);
}
/* number 2: the server makes the operations */
static struct { pthread_mutex_t m; struct job *_Atomic j; int k; uint64_t va, pa, n; uint32_t p; int64_t r;
    _Atomic int st; } F = { .m = PTHREAD_MUTEX_INITIALIZER };
static int far_op(struct job *j, int k, uint64_t va, uint64_t pa, uint64_t n, uint32_t p, int64_t *r)
{
	if (j->no != 1) return 0;
	F.k = k; F.va = va; F.pa = pa; F.n = n; F.p = p;
	atomic_store(&F.j, j);
	atomic_store(&F.st, 1);
	while (atomic_load(&F.st) != 2) usleep(20);
	*r = F.r;
	atomic_store(&F.st, 0);
	return 1;
}
static void far_serve(void)
{
	if (atomic_load(&F.st) != 1) return;
	struct job *j = atomic_load(&F.j);
	F.r = F.k == 1 ? O.as_map(j->as, F.va, F.pa, F.n, F.p) : F.k == 2 ? O.as_unmap(j->as, F.va, F.n)
	    : O.as_protect(j->as, F.va, F.n, F.p);
	atomic_store(&F.st, 2);
}

/* what Linux has at or above IP_END in this process */
static void __attribute__((unused)) maps(struct job *j, int want_low, const char *when)
{
	static char b[2][1 << 18];
	char *m = b[j->no];
	const int fd = open("/proc/self/maps", O_RDONLY | O_CLOEXEC);
	size_t n = 0;
	ssize_t k;
	while (n < sizeof(b[0]) - 1 && (k = read(fd, m + n, sizeof(b[0]) - 1 - n)) > 0) n += (size_t)k;
	close(fd);
	m[n] = 0;
	int low = 0, high = 0;
	for (char *l = m; l && *l; l = strchr(l, '\n') ? strchr(l, '\n') + 1 : NULL) {
		const uint64_t a = strtoull(l, NULL, 16);
		if (a >= IP_END && a < TOP) low++;
		if (a >= TOP) high++;
	}
	say("as %d, %s: Linux mappings in the upper user part %d, above it %d\n", j->no + 1, when, low, high);
	CK(low == want_low, "%s: %d mappings in the upper part, wanted %d", when, low, want_low);
}

static void __attribute__((unused)) good(struct job *j, uint64_t va, int i)
{
	const uint64_t pa = pa_data(j->no, i), code = LO + PG * 8, v = 0x1000000ull * (uint64_t)(j->no + 1) + (uint64_t)i;
	struct um_uregs r;
	struct um_uevent e = step(j, code + I_LDR, va, 0, &r);
	CK(e.kind == UM_UEV_FAULT && e.addr == va && e.not_present && e.access == R, "%#llx before the map: kind %u",
	    (unsigned long long)va, e.kind);
	CK(op(j, 1, va, pa, PG, R | W) == 0, "map %#llx", (unsigned long long)va);
	e = step(j, code + I_STR, va + PG - 8, v, &r);
	CK(brk_at(&e, &r, code + I_STR + 4) && host(pa)[PG / 8 - 1] == v, "store %#llx: kind %u", (unsigned long long)va,
	    e.kind);
	e = step(j, code + I_LDR, va + PG - 8, 0, &r);
	CK(brk_at(&e, &r, code + I_LDR + 4) && r.x[3] == v, "load %#llx", (unsigned long long)va);
	CK(op(j, 3, va, 0, PG, R) == 0, "protect %#llx", (unsigned long long)va);
	e = step(j, code + I_STR, va + PG - 8, 1, &r);
	CK(e.kind == UM_UEV_FAULT && e.addr == va + PG - 8 && !e.not_present && e.access == W,
	    "store to read-only %#llx: kind %u", (unsigned long long)va, e.kind);
	e = step(j, code + I_LDR, va + PG - 8, 0, &r);
	CK(brk_at(&e, &r, code + I_LDR + 4) && r.x[3] == v, "load read-only %#llx", (unsigned long long)va);
	CK(op(j, 2, va, 0, PG, 0) == 0, "unmap %#llx", (unsigned long long)va);
	e = step(j, code + I_LDR, va, 0, &r);
	CK(e.kind == UM_UEV_FAULT && e.not_present, "after unmap %#llx: kind %u", (unsigned long long)va, e.kind);
	/* code there: a system call is an event, and the next instruction runs */
	CK(op(j, 1, va, pa_code(), PG, R | X) == 0, "map code %#llx", (unsigned long long)va);
	e = step(j, va + I_SVC, 0, 0, &r);
	CK(e.kind == UM_UEV_SYSCALL && r.pc == va + 4 && r.x[0] == 42, "svc at %#llx: kind %u pc %#llx",
	    (unsigned long long)va, e.kind, (unsigned long long)r.pc);
	e = step(j, va + I_SVC + 4, 0, 0, &r);
	CK(brk_at(&e, &r, va + 4), "brk at %#llx: kind %u", (unsigned long long)va, e.kind);
	CK(op(j, 2, va, 0, PG, 0) == 0, "unmap code %#llx", (unsigned long long)va);
}
static void __attribute__((unused)) refused(struct job *j, uint64_t va, uint64_t n)
{
	for (int k = 1; k <= 3; k++) {
		const int64_t r = op(j, k, va, pa_data(j->no, 20), n, R | W);
		CK(r == -22, "operation %d on %#llx + %#llx gave %lld", k, (unsigned long long)va, (unsigned long long)n,
		    (long long)r);
	}
}
#ifndef OLD
static void full(struct job *j)
{
	struct um_uregs r;
	maps(j, 0, "at the start");
	void *q = mmap(NULL, 1 << 20, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	say("as %d: mmap without an address gives %p\n", j->no + 1, q);
	CK((uint64_t)(uintptr_t)q >= TOP, "in the user range");
	munmap(q, 1 << 20);
	CK(op(j, 1, LO + PG * 8, pa_code(), PG, R | X) == 0, "code");
	static const uint64_t at[] = { LO, LO + PG, UM_KWIN_BASE - 2 * PG, UM_KWIN_BASE - PG, IP_END, IP_END + PG, MID,
	    0x7ffffdffc000ull /* XNU's last */, TOP - 2 * PG, TOP - PG };
	for (int i = 0; i < 10; i++) good(j, at[i], i);
	/* first page inside each edge of the kernel range and past the top; ranges that cross an edge; sizes that wrap */
	refused(j, UM_KWIN_BASE, PG);
	refused(j, IP_END - PG, PG);
	refused(j, IP_HOST, PG);
	refused(j, TOP, PG);
	refused(j, TOP * 2, PG);
	refused(j, UM_KWIN_BASE - PG, 2 * PG);
	refused(j, IP_END - PG, 2 * PG);
	refused(j, UM_KWIN_BASE - PG, IP_END - UM_KWIN_BASE + 2 * PG);
	refused(j, LO, TOP - LO);
	refused(j, TOP - PG, 2 * PG);
	refused(j, TOP - PG, 0 - PG);
	refused(j, IP_END, 0 - PG);
	refused(j, IP_END, 0);
	refused(j, IP_END + 4096, PG);
	/* below 4 GiB: left out, as before; across 4 GiB: the upper half is mapped */
	CK(op(j, 1, LO - PG, pa_data(j->no, 21), PG, R) == 0, "below 4 GiB");
	CK(op(j, 1, LO - PG, pa_data(j->no, 21), 2 * PG, R | W) == 0, "across 4 GiB");
	struct um_uevent e = step(j, LO + PG * 8 + I_STR, LO, 77, &r);
	CK(e.kind == UM_UEV_EXCEPTION && host(pa_data(j->no, 22))[0] == 77, "across 4 GiB: kind %u", e.kind);
	e = step(j, LO + PG * 8 + I_LDR, LO - 8, 0, &r);
	CK(e.kind == UM_UEV_FAULT && e.not_present, "below 4 GiB: kind %u", e.kind);
	CK(op(j, 2, LO, 0, PG, 0) == 0, "unmap");
	/* a load past the top is this program's fault, nothing else */
	e = step(j, LO + PG * 8 + I_LDR, TOP, 0, &r);
	CK(e.kind == UM_UEV_FAULT && e.addr == TOP, "at the top: kind %u", e.kind);
	/* one address, two address spaces */
	CK(op(j, 1, MID, pa_data(j->no, 0), PG, R | W) == 0, "map");
	for (int i = 0; i < 300; i++) {
		const uint64_t v = (uint64_t)(j->no + 1) << 32 | (uint64_t)i;
		e = step(j, LO + PG * 8 + I_STR, MID + 64, v, &r);
		CK(e.kind == UM_UEV_EXCEPTION, "store: kind %u", e.kind);
		if (i % 16 == 0) usleep(100);
		e = step(j, LO + PG * 8 + I_LDR, MID + 64, 0, &r);
		CK(e.kind == UM_UEV_EXCEPTION && r.x[3] == v, "the other one's value %#llx", (unsigned long long)r.x[3]);
	}
	CK(op(j, 1, IP_END, pa_data(j->no, 1), PG, R | W) == 0 && op(j, 1, TOP - PG, pa_data(j->no, 2), PG, R) == 0, "map");
	maps(j, 3, "with three pages there");
	/* one unmap over the whole upper part */
	CK(op(j, 2, IP_END, 0, TOP - IP_END, 0) == 0 && op(j, 2, LO, 0, UM_KWIN_BASE - LO, 0) == 0, "unmap a whole part");
	maps(j, 0, "after unmapping all");
}
#endif
#define SI 2000                         /* page number in the slide window, and of the RAM pages with the same number */
static uint64_t S_pa, S_size, S_file;
static _Atomic int S_at[4];
static uint64_t sval(int kind, int i) { return 0x51de000000000000ull | (uint64_t)kind << 32 | (uint64_t)i; }
static void both(int n) { atomic_fetch_add(&S_at[n], 1); while (atomic_load(&S_at[n]) < 2) usleep(50); }
static void sees(struct job *j, uint64_t va, uint64_t v, const char *what)
{
	struct um_uregs r;
	for (int k = 0; k < 2; k++) {
		const uint64_t x = va + (k ? PG - 8 : 0);
		struct um_uevent e = step(j, LO + PG * 8 + I_LDR, x, 0, &r);
		CK(brk_at(&e, &r, LO + PG * 8 + I_LDR + 4) && r.x[3] == v, "as %d, %s, %#llx: kind %u, %#llx, wanted %#llx",
		    j->no + 1, what, (unsigned long long)x, e.kind, (unsigned long long)r.x[3], (unsigned long long)v);
	}
}
static void empty(struct job *j, uint64_t va, const char *what)
{
	struct um_uregs r;
	struct um_uevent e = step(j, LO + PG * 8 + I_LDR, va, 0, &r);
	CK(e.kind == UM_UEV_FAULT && e.not_present && e.addr == va, "as %d, %s: kind %u", j->no + 1, what, e.kind);
}
static void slide(struct job *j)
{
	const uint64_t pa = S_pa + SI * PG, low = LO + 20 * PG;
	struct um_uregs r;
	struct um_uevent e;
	int64_t k;
	CK(op(j, 1, LO + PG * 8, pa_code(), PG, R | X) == 0, "code");
	/* 1: four pages of the window in one map, and one of them at a second address */
	k = op(j, 1, MID, pa, 4 * PG, R);
	CK(k == 0, "as %d: map slide pages: %lld", j->no + 1, (long long)k);
	k = op(j, 1, low, pa + 2 * PG, PG, R);
	CK(k == 0, "as %d: map a slide page again: %lld", j->no + 1, (long long)k);
	if (k) {
		both(0); both(1); both(2);
		return;
	}
	for (int i = 0; i < 4; i++) sees(j, MID + (uint64_t)i * PG, sval(1, i), "slide page");
	sees(j, low, sval(1, 2), "slide page at a second address");
	/* the last page of the window */
	CK(op(j, 1, low + PG, S_pa + S_size - PG, PG, R) == 0, "last page");
	sees(j, low + PG, sval(1, 99), "last slide page");
	/* execute on and off: the pages are mapped again */
	CK(op(j, 3, MID, 0, 4 * PG, R | X) == 0, "to rx");
	for (int i = 0; i < 4; i++) sees(j, MID + (uint64_t)i * PG, sval(1, i), "rx slide page");
	CK(op(j, 3, MID, 0, 4 * PG, R) == 0, "to r");
	for (int i = 0; i < 4; i++) sees(j, MID + (uint64_t)i * PG, sval(1, i), "r slide page");
	/* the kernel writes, the program sees it: one page, no copy */
	both(0);
	if (j->no == 0) host(pa + 3 * PG)[0] = host(pa + 3 * PG)[PG / 8 - 1] = sval(2, 3);
	both(1);
	sees(j, MID + 3 * PG, sval(2, 3), "after a write by the kernel");
	/* 2: never writable */
	k = op(j, 1, low + 2 * PG, pa, PG, R | W);
	CK(k == -13, "map with write: %lld", (long long)k);
	empty(j, low + 2 * PG, "after the refused map");
	k = op(j, 3, MID, 0, PG, R | W);
	CK(k == -13, "protect to write: %lld", (long long)k);
	e = step(j, LO + PG * 8 + I_STR, MID, 1, &r);
	CK(e.kind == UM_UEV_FAULT && !e.not_present && e.access == W && host(pa)[0] == sval(1, 0), "store: kind %u", e.kind);
	sees(j, MID, sval(1, 0), "after the refused store");
	/* 3: a range that leaves the window at its end, or begins before it */
	k = op(j, 1, low + 3 * PG, S_pa + S_size - PG, 2 * PG, R);
	CK(k == -22, "across the end: %lld", (long long)k);
	k = op(j, 1, low + 3 * PG, S_pa - PG, 2 * PG, R);
	CK(k == -22, "across the start: %lld", (long long)k);
	empty(j, low + 3 * PG, "after the refused map, first page");
	empty(j, low + 4 * PG, "after the refused map, second page");
	/* 5: RAM pages with the same page numbers, and file pages, beside them; then in one address after another */
	CK(op(j, 1, low + 5 * PG, PHYS + SI * PG, 2 * PG, R) == 0 && op(j, 1, low + 7 * PG, S_file, 2 * PG, R) == 0,
	    "map RAM and file pages");
	for (int i = 0; i < 2; i++) {
		sees(j, low + (uint64_t)(5 + i) * PG, sval(3, i), "RAM page");
		sees(j, low + (uint64_t)(7 + i) * PG, sval(4, i), "file page");
		sees(j, MID + (uint64_t)i * PG, sval(1, i), "slide page beside them");
	}
	CK(op(j, 1, low + 5 * PG, pa + PG, PG, R) == 0, "slide over RAM");
	sees(j, low + 5 * PG, sval(1, 1), "slide page in the place of a RAM page");
	CK(op(j, 1, low + 5 * PG, S_file + PG, PG, R) == 0, "file over slide");
	sees(j, low + 5 * PG, sval(4, 1), "file page in the place of a slide page");
	/* 4: unmapped everywhere, given back, mapped again: zeros; its neighbour stays */
	CK(op(j, 2, MID, 0, 4 * PG, 0) == 0 && op(j, 2, low, 0, 10 * PG, 0) == 0, "unmap");
	empty(j, MID + 2 * PG, "after unmap");
	both(2);
	if (j->no == 0) CK(um_slide_discard(pa + 2 * PG, PG) == 0, "discard");
	both(3);
	CK(op(j, 1, MID, pa, 4 * PG, R) == 0, "map again");
	sees(j, MID + 2 * PG, 0, "page given back");
	sees(j, MID + PG, sval(1, 1), "its neighbour");
	CK(op(j, 2, MID, 0, 4 * PG, 0) == 0, "unmap");
}
static void slide_setup(void)
{
	uint64_t off;
	int64_t k = -1;
	uint64_t *w;
	CK(um_slide_window(&S_pa, &S_size, &off) && S_size > (SI + 8) * PG && off == um_physmem_size(), "no slide window");
	const int fd = memfd_create("upt-file", 0);
	CK(fd >= 0 && ftruncate(fd, 2 * PG) == 0, "file");
	for (int i = 0; i < 4; i++) {
		w = host(S_pa + (uint64_t)(SI + i) * PG);
		w[0] = w[PG / 8 - 1] = sval(1, i);
		w = host(PHYS + (uint64_t)(SI + i) * PG);
		w[0] = w[PG / 8 - 1] = sval(3, i);
	}
	w = host(S_pa + S_size - PG);
	w[0] = w[PG / 8 - 1] = sval(1, 99);
	for (int i = 0; i < 2; i++) {
		const uint64_t v = sval(4, i);
		CK(pwrite(fd, &v, 8, (off_t)((uint64_t)i * PG)) == 8 && pwrite(fd, &v, 8, (off_t)((uint64_t)(i + 1) * PG - 8)) == 8,
		    "file page");
	}
	k = um_dax_map_fd(fd, 0, 2 * PG, &S_file);
	CK(k == 0, "file window: %lld", (long long)k);
	say("slide window %#llx + %#llx, file page at %#llx\n", (unsigned long long)S_pa, (unsigned long long)S_size,
	    (unsigned long long)S_file);
}
static void again(struct job *j)
{
	struct um_uregs r;
	const uint64_t code = LO + PG * 8;
	CK(op(j, 1, code, pa_code(), PG, R | X) == 0, "code");
#ifdef OLD
	static const uint64_t at[] = { LO, UM_KWIN_BASE - PG, 1ull << 35, 1ull << 36, 1ull << 37 };
#else
	static const uint64_t at[] = { LO, UM_KWIN_BASE - PG, IP_END, MID, TOP - PG };
#endif
	for (int i = 0; i < 5; i++) {
		struct um_uevent e = step(j, code + I_LDR, at[i], 0, &r);
		CK(e.kind == UM_UEV_FAULT && e.not_present, "%#llx: a page of the one before, kind %u", (unsigned long long)at[i],
		    e.kind);
		CK(op(j, 1, at[i], pa_data(0, i), PG, R | W) == 0, "map");
		e = step(j, code + I_STR, at[i], 5, &r);
		CK(e.kind == UM_UEV_EXCEPTION, "store: kind %u", e.kind);
	}
}
static void touch(struct job *j)
{
	struct um_uregs r;
	const uint64_t code = LO + PG * 8;
	CK(op(j, 1, code, pa_code(), PG, R | X) == 0, "code");
	static const uint64_t at[] = { LO, 1ull << 35, UM_KWIN_BASE - PG };
	for (int i = 0; i < 3; i++) {
		CK(op(j, 1, at[i], pa_data(0, i), PG, R | W) == 0, "map");
		(void)step(j, code + I_STR, at[i], 5, &r);
	}
}
static void body(void *a)
{
	struct job *j = a;
	while (!atomic_load(&j->go)) usleep(50);
	j->fn(j);
	atomic_store(&j->done, 1);
}
static struct job J[100];
static void start(struct job *j, int no, void (*fn)(struct job *), uint32_t fl)
{
	memset(j, 0, sizeof(*j));
	j->no = no;
	j->fn = fn;
	int64_t r = um_skas_ip_as_create2(&j->as, fl);
	if (r || (r = O.uthread_create(j->as, &j->u)) || (r = um_skas_ip_thread(j->as, body, j))) {
		say("BAD start %lld\n", (long long)r);
		um_host_exit(3);
	}
	atomic_store(&j->go, 1);
}
static void finish(struct job *j)
{
	const uint64_t end = um_now_ns() + 30000000000ull;
	while (!atomic_load(&j->done)) {
		far_serve();
		if (um_now_ns() > end) { say("BAD: a thread hangs\n"); um_host_exit(4); }
	}
	CK(O.uthread_destroy(j->u) == 0 && O.as_destroy(j->as) == 0, "destroy");
}
static size_t heap(void)                        /* resident bytes of the shared heap (ipsync.c) */
{
	static unsigned char v[IP_HEAPSZ / 4096];
	const size_t n = (mallinfo2().arena + 4095) / 4096;
	size_t k = 0;
	if (n > sizeof(v) || mincore((void *)IP_HEAP, n * 4096, v)) { CK(0, "mincore"); return 0; }
	for (size_t i = 0; i < n; i++) k += v[i] & 1;
	return k * 4096;
}
/* the reaper frees later: wait until the number stands still */
static size_t heap_still(void)
{
	size_t a = heap(), b;
	for (int i = 0, k = 0; i < 100 && k < 5; i++, a = b) { usleep(20000); b = heap(); k = b == a ? k + 1 : 0; }
	return a;
}
static void code_put(unsigned off, uint32_t a, uint32_t b)
{
	uint32_t *p = (uint32_t *)(void *)((uint8_t *)host(pa_code()) + off);
	p[0] = a; p[1] = b;
}
int main(int argc, char **argv)
{
	um_ip_share_self(argc, &argv);
	const char *mode = argc > 1 ? argv[1] : "full";
	if (prctl(60, 15, 0, 0, 0)) perror("pointer keys off");
	const struct um_runtime_cfg cfg = { .ncpus = 1, .mem_size = 256ull << 20, .phys_base = PHYS, .host_mem = 64ull << 20,
	    .vcpu_stack = 1ull << 20 };
	if (um_runtime_init(&cfg)) return 1;
	um_ip_init();
	if (!um_ip_on) { fprintf(stderr, "guest processes are off (XNU_UM_INPROC=1)\n"); return 1; }
	um_runtime_fill_ops(&O);
	um_install_modules(&O);
	code_put(I_SVC, 0xd4001001u, 0xd4200ee0u);      /* svc #0x80; brk #0x77 */
	code_put(I_LDR, 0xf9400023u, 0xd4200ee0u);      /* ldr x3, [x1]; brk */
	code_put(I_STR, 0xf9000022u, 0xd4200ee0u);      /* str x2, [x1]; brk */
	__builtin___clear_cache((char *)host(pa_code()), (char *)host(pa_code()) + PG);
#ifndef OLD
	if (!strcmp(mode, "full")) {
		start(&J[0], 0, full, 0);
		start(&J[1], 1, full, 0);
		while (!atomic_load(&J[0].done)) far_serve();
		finish(&J[1]);
		finish(&J[0]);
	} else
#endif
	if (!strcmp(mode, "slide")) {
		slide_setup();
		start(&J[0], 0, slide, 0);
		start(&J[1], 1, slide, 0);
		while (!atomic_load(&J[0].done)) far_serve();
		finish(&J[1]);
		finish(&J[0]);
	} else if (!strcmp(mode, "reuse") || !strcmp(mode, "fresh") || !strcmp(mode, "paced") || !strcmp(mode, "rpaced")) {
		const int n = 300, slow = strstr(mode, "paced") != NULL;
		size_t h0 = 0, a0 = 0;
		for (int i = 0; i < n; i++) {
			if (i == 20) h0 = heap_still(), a0 = mallinfo2().arena;
			start(&J[0], 0, again, mode[0] == 'r' ? UM_IP_AS_REUSE : 0);
			finish(&J[0]);
			if (slow) usleep(10000);
		}
		const size_t h1 = heap_still();
		say("heap after 20 address spaces %zu (%zu used at most), after %d %zu (%zu)\n", h0, a0, n, h1, mallinfo2().arena);
		if (slow) CK(mallinfo2().arena <= a0 + (1 << 20) && h1 <= h0 + 131072, "the heap grew");
	} else if (!strcmp(mode, "mem")) {
		const size_t h0 = heap_still();
		for (int i = 0; i < 100; i++) start(&J[i], 0, touch, 0);
		for (int i = 0; i < 100; i++) while (!atomic_load(&J[i].done)) usleep(100);
		const size_t h1 = heap_still();
		for (int i = 0; i < 100; i++) finish(&J[i]);
		const size_t h2 = heap_still();
		say("heap of the host per address space: %zu bytes; left after all have ended: %zu bytes in all\n", (h1 - h0) / 100,
		    h2 > h0 ? h2 - h0 : 0);
	} else return 2;
	say("%s %s: %d checks, %d bad\n", atomic_load(&n_bad) ? "FAIL" : "PASS", mode, atomic_load(&n_chk),
	    atomic_load(&n_bad));
	um_host_exit(atomic_load(&n_bad) != 0);
}
