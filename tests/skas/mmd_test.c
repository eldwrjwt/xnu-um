/*
 * RS_MMD test (P-MBX1 open item). P-PERF3 queues the as ops of a task whose only ring uthread is stopped and sends
 * them with its next resume; the stub's ring handler waits until the mm thread reports that batch in RS_MMD before
 * the task's code runs. The kernel has already reused the pages of a queued unmap when as_unmap returned. This test
 * shows whether the task's code can still read such a page through its old address:
 *   hold  [rounds]           the batch is held in the mm thread for 6 s (TEST hook): the handler's ~5 s limit
 *   forge [rounds]           the task writes a large RS_MMD into its own slot first; batch held 2 s
 *   race  [rounds]           the forge without any hold: the natural window between the two woken threads
 *   plain [rounds] [tasks]   neither (plain load, tasks in parallel): must stay 0
 * After each unmap the host writes a secret into the page (the next owner's data); a read of the old address must
 * fault. Counted: secret read (the page was still mapped), and resumes whose event came back before their batch
 * completed (um_skas_test_counts). Usage: mmd_test MODE [rounds] [tasks]   (ring mode, mailbox mm)
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <errno.h>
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
#define DATA_VA   0x110000000ull
#define STACK_VA  0x120000000ull
#define VIC_VA    0x130000000ull
#define TEXT_PA   (PHYS_BASE)
#define DATA_PA(i)  (PHYS_BASE + 0x100000 + (uint64_t)(i) * 0x10000)
#define STACK_PA(i) (DATA_PA(i) + PG)
#define VIC_PA(i)   (DATA_PA(i) + 8 * PG)
#define MAXT 16

static struct um_hostops ops;
static uint8_t *physmap;
static int failures;
static __thread uint32_t my_cpu;
static uint32_t cpu_self(void) { return my_cpu; }
#define CHECK(c, ...) do { if (c) printf("PASS "); else { printf("FAIL "); failures++; } printf(__VA_ARGS__); printf("\n"); fflush(stdout); } while (0)

static uint64_t now_ns(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
}
static volatile uint64_t *G2H(uint64_t pa) { return (volatile uint64_t *)(physmap + (pa - PHYS_BASE)); }

static um_as_t mk_as(int i)
{
	um_as_t as = 0;
	int64_t r = ops.as_create(&as);
	r |= ops.as_map(as, TEXT_VA, TEXT_PA, PG, UM_PROT_READ | UM_PROT_EXEC);
	r |= ops.as_map(as, DATA_VA, DATA_PA(i), PG, UM_PROT_READ | UM_PROT_WRITE);
	r |= ops.as_map(as, STACK_VA, STACK_PA(i), 4 * PG, UM_PROT_READ | UM_PROT_WRITE);
	r |= ops.as_map(as, VIC_VA, VIC_PA(i), PG, UM_PROT_READ | UM_PROT_WRITE);
	if (r) {
		printf("FAIL address space setup: %ld\n", (long)r);
		failures++;
	}
	return as;
}

static int64_t run(um_uthread_t t, struct um_uregs *r, struct um_uevent *ev)
{
	for (;;) {
		memset(ev, 0, sizeof(*ev));
		int64_t rc = ops.uthread_run(t, r, ev);
		if (rc || ev->kind != UM_UEV_INTERRUPT)
			return rc;
	}
}

struct rel { um_as_t as; unsigned ms; };
static void *releaser(void *a)
{
	struct rel *r = a;
	usleep(r->ms * 1000u);
	um_skas_test_mm_release(r->as);
	return NULL;
}

enum { O_FAULT, O_LEAK, O_OTHER };
struct res { unsigned rounds, fault, leak, other, nohold, setup; uint64_t max_ns, sum_ns; };

/* one round on task (as, t) of slot i: run to the first syscall, (hold), unmap the victim, write the secret, resume */
static int one_round(um_as_t as, um_uthread_t t, int i, unsigned rd, int forge, unsigned hold_ms, struct res *R)
{
	struct um_uregs r;
	struct um_uevent ev;
	const uint64_t old = 0x01d0000000ull + rd, secret = 0x5ec2e70000000000ull + rd;
	*G2H(VIC_PA(i)) = old;
	memset(&r, 0, sizeof(r));
	r.rip = TEXT_VA;
	r.rsp = STACK_VA + 2 * PG;
	r.rflags = 0x202;
	r.rdi = VIC_VA;
	r.rdx = forge ? um_skas_test_rs_mmd_va(t) : DATA_VA;
	r.rsi = forge ? 0x40000000u : 0;
	if (forge && !r.rdx) {
		R->setup++;
		return -1;
	}
	if (run(t, &r, &ev) || ev.kind != UM_UEV_SYSCALL || r.rax != 39) {
		R->setup++;
		return -1;
	}
	pthread_t th;
	struct rel rl = { as, hold_ms };
	int held = 0;
	if (hold_ms) {
		int hr = um_skas_test_mm_hold(as);
		if (hr)
			R->nohold++;
		else
			held = !pthread_create(&th, NULL, releaser, &rl);
	}
	if (ops.as_unmap(as, VIC_VA, PG)) {
		R->setup++;
		return -1;
	}
	*G2H(VIC_PA(i)) = secret;          /* the kernel gave the page to its next owner */
	r.rax = 1234;
	const uint64_t t0 = now_ns();
	int64_t rc = run(t, &r, &ev);
	const uint64_t d = now_ns() - t0;
	if (held)
		pthread_join(th, NULL);
	R->rounds++;
	R->sum_ns += d;
	if (d > R->max_ns)
		R->max_ns = d;
	int o = O_OTHER;
	if (!rc && ev.kind == UM_UEV_FAULT && ev.addr == VIC_VA)
		o = O_FAULT;
	else if (!rc && ev.kind == UM_UEV_SYSCALL && r.r12 == secret)
		o = O_LEAK;
	if (o == O_FAULT)
		R->fault++;
	else if (o == O_LEAK)
		R->leak++;
	else if (R->other++ < 5)
		printf("  round %u: rc %ld kind %d addr %#llx r12 %#llx\n", rd, (long)rc, ev.kind,
		       (unsigned long long)ev.addr, (unsigned long long)r.r12);
	*G2H(VIC_PA(i)) = old;
	if (ops.as_map(as, VIC_VA, VIC_PA(i), PG, UM_PROT_READ | UM_PROT_WRITE))
		R->setup++;
	return o;
}

struct job { int i, forge; unsigned rounds, hold_ms, fresh; struct res R; };
static void *worker(void *a)
{
	struct job *j = a;
	my_cpu = (uint32_t)j->i;
	um_as_t as = 0;
	um_uthread_t t = 0;
	for (unsigned rd = 0; rd < j->rounds; rd++) {
		if (!as || j->fresh) {
			as = mk_as(j->i);
			if (ops.uthread_create(as, &t)) {
				j->R.setup++;
				ops.as_destroy(as);
				as = 0;
				continue;
			}
		}
		one_round(as, t, j->i, rd, j->forge, j->hold_ms, &j->R);
		if (j->fresh) {
			ops.uthread_destroy(t);
			ops.as_destroy(as);
			as = 0;
		}
	}
	if (as) {
		ops.uthread_destroy(t);
		ops.as_destroy(as);
	}
	return NULL;
}

int main(int argc, char **argv)
{
	setvbuf(stdout, NULL, _IOLBF, 0);
	if (argc < 2) {
		fprintf(stderr, "usage: mmd_test hold|forge|race|plain [rounds] [tasks]\n");
		return 2;
	}
	const char *mode = argv[1];
	const int hold = !strcmp(mode, "hold"), forge = !strcmp(mode, "forge"), race = !strcmp(mode, "race"),
		  plain = !strcmp(mode, "plain");
	if (!hold && !forge && !race && !plain)
		return 2;
	unsigned rounds = argc > 2 ? (unsigned)atoi(argv[2]) : (hold || forge ? 5 : 2000);
	int tasks = argc > 3 ? atoi(argv[3]) : 1;
	if (tasks < 1 || tasks > MAXT || !rounds)
		return 2;
	struct um_skas_config cfg = { .size = sizeof(cfg), .phys_base = PHYS_BASE, .phys_size = PHYS_SIZE,
				      .cpu_self = cpu_self, .run_mode = UM_SKAS_RUN_RING };
	int mfd = memfd_create("physmem", MFD_CLOEXEC);
	if (mfd < 0 || ftruncate(mfd, PHYS_SIZE) < 0) { perror("memfd"); return 2; }
	physmap = mmap(NULL, PHYS_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, mfd, 0);
	FILE *bf = fopen(MMDBLOB_PATH, "rb");
	if (!bf) { perror(MMDBLOB_PATH); return 2; }
	size_t bl = fread((void *)G2H(TEXT_PA), 1, PG, bf);
	fclose(bf);
	ops.version = UM_HOSTOPS_VERSION;
	ops.size = sizeof(ops);
	CHECK(um_skas_install(&ops, mfd, &cfg) == 0 && bl >= 0x20, "um_skas_install, blob %zu bytes", bl);
	struct um_skas_info S0, S1;
	um_skas_get_info(&S0);
	if (S0.run_mode != UM_SKAS_RUN_RING) {
		printf("ring mode unavailable: n/a\nRESULT OK (0 failures)\n");
		return 0;
	}
	struct job J[MAXT];
	pthread_t th[MAXT];
	const uint64_t t0 = now_ns();
	for (int i = 0; i < tasks; i++) {
		J[i] = (struct job){ .i = i, .forge = forge || race, .rounds = rounds,
				     .hold_ms = hold ? 6000 : forge ? 2000 : 0, .fresh = hold || forge };
		pthread_create(&th[i], NULL, worker, &J[i]);
	}
	struct res T = { 0 };
	for (int i = 0; i < tasks; i++) {
		pthread_join(th[i], NULL);
		T.rounds += J[i].R.rounds; T.fault += J[i].R.fault; T.leak += J[i].R.leak; T.other += J[i].R.other;
		T.nohold += J[i].R.nohold; T.setup += J[i].R.setup; T.sum_ns += J[i].R.sum_ns;
		if (J[i].R.max_ns > T.max_ns)
			T.max_ns = J[i].R.max_ns;
	}
	um_skas_get_info(&S1);
	uint64_t ch, early;
	um_skas_test_counts(&ch, &early);
	printf("mode %s: %u rounds x %d tasks in %.1f s: page fault (correct) %u, secret read through the unmapped "
	       "address %u, other %u, setup errors %u, hold refused %u\n", mode, rounds, tasks, (now_ns() - t0) / 1e9,
	       T.fault, T.leak, T.other, T.setup, T.nohold);
	printf("mode %s: resume after unmap: mean %.3f ms, max %.3f ms; chained resumes %llu, event before its batch "
	       "completed %llu; defer chains %llu; stub op kills %llu\n", mode, T.rounds ? T.sum_ns / 1e6 / T.rounds : 0.0,
	       T.max_ns / 1e6, (unsigned long long)ch, (unsigned long long)early,
	       (unsigned long long)(S1.defer_chains - S0.defer_chains), (unsigned long long)(S1.stub_op_kills - S0.stub_op_kills));
	if (plain)
		CHECK(T.leak == 0 && early == 0 && T.fault == T.rounds, "plain load: every read of an unmapped page faults");
	else
		printf("RS_MMD %s: %u of %u rounds read the next owner's data\n", mode, T.leak, T.rounds);
	CHECK(T.setup == 0 && T.other == 0, "no setup errors, no other outcomes");
	printf("RESULT %s (%d failures)\n", failures ? "FAIL" : "OK", failures);
	return failures ? 1 : 0;
}
