/*
 * P-AS2 test: the as_batch2 entry barrier, the engine alone (no XNU). One task with two uthreads (nut = 2, so P-AS1
 * defers its as ops). A helper thread (the kernel thread that took the pmap flush) calls as_batch2 with an UNMAP of a
 * page the task has mapped; the engine stalls between its barrier and the batch (XNU_UM_AS2_TEST_STALL_US, the
 * take-to-enter window made wide). As soon as the helper's entered word reads 0, the sibling uthread is resumed and
 * writes the page:
 *   barrier on (default): the resume waits for the call, the unmap is in place before its user code: FAULT at the
 *                         page, after about the stall time
 *   XNU_UM_AS2_TEST_NOBARRIER=1 (control): the sibling runs on the stale mapping: SYSCALL (the violation); the test
 *                         then expects that and exits 0 only if it saw it ("control")
 * Then: remap + resume (SYSCALL), and as_destroy while an as_batch2 is inside the host (destroy waits for it).
 * Usage (needs XNU_UM_AS_DEFER=1 or =check; 77 = as_batch2 not offered):
 *   XNU_UM_AS_DEFER=1 XNU_UM_AS2_TEST_STALL_US=200000 as2_test [rounds] [control]
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#include "../../host/skas/um_skas.h"

#define PHYS_BASE 0x800000000ull
#define PHYS_SIZE (64ull << 20)
#define PG        4096ull
#define TEXT_VA   0x100000000ull
#define BUF_VA    0x200000000ull
#define STACK_TOP 0x700000100000ull
#define BUF_PA    (PHYS_BASE + (16ull << 20))

static struct um_hostops ops;
static __thread uint32_t my_cpu;
static uint32_t cpu_self(void) { return my_cpu; }
static um_as_t AS;
static int fails, checks;

static uint64_t now_ns(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
}

static void check(int ok, const char *what)
{
	checks++;
	if (!ok) {
		fails++;
		printf("FAIL: %s\n", what);
	}
}

/* run uthread t on vCPU cpu over the fault blob with one page at BUF_VA; returns the event kind (or -1) */
static int run_buf(um_uthread_t t, uint32_t cpu, uint64_t *addr)
{
	struct um_uregs regs;
	memset(&regs, 0, sizeof(regs));
	regs.rip = TEXT_VA; regs.rsp = STACK_TOP - 64 - (uint64_t)cpu * 0x1000; regs.rflags = 0x202;
	regs.rdi = BUF_VA; regs.rsi = 1;
	struct um_uevent ev;
	memset(&ev, 0, sizeof(ev));
	my_cpu = cpu;
	if (ops.uthread_run(t, &regs, &ev) != 0)
		return -1;
	*addr = ev.addr;
	return (int)ev.kind;
}

struct helper { struct um_as_op op; _Atomic uint32_t entered; int64_t r; uint64_t done_ns; };

static void *helper(void *a)
{
	struct helper *h = a;
	my_cpu = 2;
	h->r = ops.as_batch2(AS, &h->op, 1, (volatile uint32_t *)&h->entered);
	h->done_ns = now_ns();
	return NULL;
}

static void start_helper(pthread_t *th, struct helper *h, uint32_t op, uint64_t va, uint64_t size)
{
	memset(h, 0, sizeof(*h));
	h->op.op = op; h->op.va = va; h->op.size = size;
	atomic_store(&h->entered, 1);
	pthread_create(th, NULL, helper, h);
	while (atomic_load_explicit(&h->entered, memory_order_acquire))  /* the kernel's B waits only this long */
		__builtin_ia32_pause();
}

int main(int argc, char **argv)
{
	setvbuf(stdout, NULL, _IOLBF, 0);
	int rounds = 3, control = 0;
	for (int i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "control"))
			control = 1;
		else
			rounds = atoi(argv[i]);
	}
	const char *sv = getenv("XNU_UM_AS2_TEST_STALL_US");
	const uint64_t stall_ns = sv ? strtoull(sv, NULL, 0) * 1000ull : 0;
	const char *nb = getenv("XNU_UM_AS2_TEST_NOBARRIER");
	if (control != (nb && !strcmp(nb, "1"))) {
		fprintf(stderr, "as2_test: 'control' goes with XNU_UM_AS2_TEST_NOBARRIER=1 and only with it\n");
		return 2;
	}
	if (stall_ns < 20000000ull || rounds < 1 || rounds > 100) {
		fprintf(stderr, "as2_test: needs XNU_UM_AS2_TEST_STALL_US >= 20000 and rounds 1..100\n");
		return 2;
	}
	struct um_skas_config cfg = { .size = sizeof(cfg), .phys_base = PHYS_BASE, .phys_size = PHYS_SIZE,
				      .cpu_self = cpu_self, .run_mode = UM_SKAS_RUN_RING, .spin_ns = 5000, .stub_spin_ns = 5000 };
	int mfd = memfd_create("physmem", MFD_CLOEXEC);
	if (mfd < 0 || ftruncate(mfd, PHYS_SIZE) < 0) { perror("memfd"); return 2; }
	uint8_t *physmap = mmap(NULL, PHYS_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, mfd, 0);
	if (physmap == MAP_FAILED) { perror("mmap"); return 2; }
	FILE *bf = fopen(FAULTBLOB_PATH, "rb");
	if (!bf) { perror(FAULTBLOB_PATH); return 2; }
	size_t bl = fread(physmap, 1, PG, bf);
	fclose(bf);
	ops.version = UM_HOSTOPS_VERSION; ops.size = sizeof(ops);
	if (um_skas_install(&ops, mfd, &cfg) != 0 || bl < 32) { fprintf(stderr, "install\n"); return 2; }
	if (!ops.as_batch2) {
		printf("as2_test: as_batch2 not offered (XNU_UM_AS_DEFER off): skipped\n");
		return 77;
	}
	um_uthread_t U[2];
	int64_t r = ops.as_create(&AS);
	r |= ops.as_map(AS, TEXT_VA, PHYS_BASE, PG, UM_PROT_READ | UM_PROT_EXEC);
	r |= ops.as_map(AS, STACK_TOP - 16 * PG, PHYS_BASE + PG, 16 * PG, UM_PROT_READ | UM_PROT_WRITE);
	r |= ops.as_map(AS, BUF_VA, BUF_PA, PG, UM_PROT_READ | UM_PROT_WRITE);
	for (uint32_t i = 0; i < 2; i++) {
		my_cpu = i;
		r |= ops.uthread_create(AS, &U[i]);
	}
	if (r) { fprintf(stderr, "setup %lld\n", (long long)r); return 2; }
	uint64_t addr = 0;
	check(run_buf(U[0], 0, &addr) == UM_UEV_SYSCALL, "U0 on the mapped page: SYSCALL");
	check(run_buf(U[1], 1, &addr) == UM_UEV_SYSCALL, "U1 on the mapped page: SYSCALL");
	int violations = 0;
	uint64_t wmin = ~0ull, wmax = 0;
	for (int k = 0; k < rounds; k++) {
		struct helper h;
		pthread_t th;
		start_helper(&th, &h, 2 /* unmap */, BUF_VA, PG);
		const uint64_t t0 = now_ns();
		const int kind = run_buf(U[1], 1, &addr);  /* the sibling resumes inside the take-to-enter window */
		const uint64_t t1 = now_ns();
		pthread_join(th, NULL);
		check(h.r == 0, "as_batch2 returned 0");
		const uint64_t w = t1 - t0;
		if (w < wmin) wmin = w;
		if (w > wmax) wmax = w;
		if (kind == UM_UEV_SYSCALL)
			violations++;
		else if (!control) {
			check(kind == UM_UEV_FAULT && (addr & ~(PG - 1)) == BUF_VA, "sibling resumed in the window: FAULT at the unmapped page");
			check(w >= stall_ns / 2, "the resume waited for the as_batch2 call");
			check(t1 + 1000000ull >= h.done_ns, "the resume returned after the batch");
		}
		/* back to mapped for the next round; the next resume of U1 must see it */
		check(ops.as_map(AS, BUF_VA, BUF_PA, PG, UM_PROT_READ | UM_PROT_WRITE) == 0, "remap");
		check(run_buf(U[1], 1, &addr) == UM_UEV_SYSCALL, "U1 after the remap: SYSCALL");
		check(run_buf(U[0], 0, &addr) == UM_UEV_SYSCALL, "U0 after the remap: SYSCALL");
	}
	if (control)
		check(violations > 0, "control (no barrier): the sibling ran on the stale mapping");
	else
		check(violations == 0, "no resume ran user code on the stale mapping");
	for (int i = 0; i < 2; i++)
		ops.uthread_destroy(U[i]);
	/* as_destroy while an as_batch2 is inside the host */
	struct helper h;
	pthread_t th;
	start_helper(&th, &h, 2, STACK_TOP - 16 * PG, 16 * PG);
	const uint64_t d0 = now_ns();
	const int64_t dr = ops.as_destroy(AS);
	const uint64_t d1 = now_ns();
	pthread_join(th, NULL);
	check(dr == 0, "as_destroy returned 0");
	check(h.r == 0, "the as_batch2 racing as_destroy returned 0");
	if (!control)
		check(d1 - d0 >= stall_ns / 2 && d1 + 1000000ull >= h.done_ns, "as_destroy waited for the as_batch2 call");
	printf("as2_test%s: %d rounds, stall %llu us: resume waits %.1f..%.1f ms, %d stale-mapping runs, as_destroy waited "
	       "%.1f ms; %d checks, %d failures\n", control ? " (control, no barrier)" : "", rounds,
	       (unsigned long long)(stall_ns / 1000ull), (double)wmin / 1e6, (double)wmax / 1e6, violations,
	       (double)(d1 - d0) / 1e6, checks, fails);
	return fails ? 1 : 0;
}
