/*
 * P-DQ1 test (26 Dec): ops queued for a task with no uthread in user mode (P-AS1 / P-PERF3) are applied by a later
 * flush (dq_flush_locked). XNU counts them as done when as_batch returns, so an unmapped page may already belong to
 * someone else and a write-protected page must not change. A uthread resumed on another vCPU while the flush is
 * still applying them must not run user code until they are applied.
 * The TEST ONLY hook um_skas_test_flush_hold (libumskas-test.a only) holds every flush between its start and the
 * stub call, so the window is hit every round:
 *   1. task with 2 uthreads A, B (so the multi-thread queue is used); victim pages VIC (and VIC2) mapped RW; both
 *      uthreads run a reader on VIC once, then are kicked back into the "kernel".
 *   2. unmap round: as_unmap(VIC) (queued), then the page is reused: its next owner's marker is written into it.
 *      protect round: as_protect(VIC, READ) (queued); the page must keep its contents.
 *   3. another thread sends a batch of 72 maps (a full queue): it does not fit behind the queued op, so as_batch
 *      flushes the queue first, and the hook holds that flush. While it is held, A (writer: stores a new word into
 *      VIC) and B (reader of VIC; a writer too in protect rounds) are resumed together, and a third thread makes one
 *      more change (as_unmap of VIC2, whose page is then reused too).
 *   4. pass: B never saw the marker, VIC's page still holds the marker (unmap) or the old word (protect), both runs
 *      came back with a fault on VIC, each queue content went to the stub exactly once (by a flush or with a
 *      resume); then a reader on VIC2 faults and never sees VIC2's marker (the change made during the hold is in
 *      effect). With the engine's TEST ONLY queue log, "exactly once" is checked per content by sequence number
 *      (a third content, e.g. as_unmap(VIC2) queued before the resumes arrive, is fine), and a round where no
 *      uthread was waiting in user mode when the held flush ended counts as a missed window.
 *   fail round (trees with um_skas_test_fail_next): as unmap, but the queued batch also holds an op that fails in the
 *      stub, so the held flush kills the task. Pass: neither resumed uthread ran user code (B never saw the marker,
 *      the reused page is unchanged), both runs ended with DEAD or an error, not a fault.
 * Usage: dqrace_test [rounds per mode] [hold us]   (ring mode, needs the hook: libumskas-test.a)
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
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
extern void um_skas_test_flush_hold(uint32_t us) __attribute__((weak));
extern uint32_t um_skas_test_flush_entered(void) __attribute__((weak));
/* Row C trees only: the next as_batch of the AS gets one op that fails in the stub */
extern void um_skas_test_fail_next(um_as_t as) __attribute__((weak));
/* the engine's TEST ONLY queue event log (x86_64 engine): kind (1 queued, 2 flushed, 3 sent with a resume, 4 dropped,
   task dead), pid, sequence, ops, caller line, lock held, run_n at the start / end of the flush hold */
extern uint32_t um_skas_test_tq_pos(void) __attribute__((weak));
extern int um_skas_test_tq_get(uint32_t i, uint32_t out[8], const char **fn) __attribute__((weak));
static unsigned held_run[3][3], tq_lost[3];
/* events [p0, p1) of this round (one AS exists at a time). Returns 1 if a content was not sent exactly once (and
   prints the round's events); *held_n: uthreads in user mode when the first held flush ended (UINT32_MAX: none) */
static int tq_check(int mode, unsigned rd, uint32_t p0, uint32_t p1, uint32_t *held_n)
{
	uint32_t seqs[32], sends[32], ns = 0, other = 0, ev[8];
	const char *fn;
	int bad = 0;
	*held_n = UINT32_MAX;
	for (uint32_t i = p0; i != p1; i++) {
		if (um_skas_test_tq_get(i, ev, &fn)) {
			tq_lost[mode]++;
			return 0;
		}
		uint32_t k = 0;
		while (k < ns && seqs[k] != ev[2])
			k++;
		if (ev[0] == 1 && k == ns) {
			if (ns == 32)
				return tq_lost[mode]++, 0;
			seqs[ns] = ev[2];
			sends[ns++] = 0;
		}
		if (ev[0] == 2 || ev[0] == 3) {
			if (k < ns)
				sends[k]++;
			else
				other++;
		}
		if (ev[0] == 2 && *held_n == UINT32_MAX)
			*held_n = ev[7];
	}
	for (uint32_t k = 0; k < ns; k++)
		if (sends[k] != 1)
			bad = 1;
	if (other)
		bad = 1;
	if (bad) {
		printf("dqrace %s round %u: queue events:", mode == 1 ? "protect" : "unmap", rd);
		for (uint32_t i = p0; i != p1; i++) {
			if (um_skas_test_tq_get(i, ev, &fn))
				break;
			static const char kc[] = "?QFCD";
			printf(" | %c pid %u seq %u n %u %s:%u lock %s run_n %u->%u", kc[ev[0] < 5 ? ev[0] : 0], ev[1], ev[2], ev[3],
			       fn ? fn : "?", ev[4], ev[5] == 1 ? "held" : ev[5] ? "?" : "NOT held", ev[6], ev[7]);
		}
		printf("\n  by sequence:");
		for (uint32_t k = 0; k < ns; k++)
			printf(" %u sent %u%s", seqs[k], sends[k], sends[k] == 1 ? "" : sends[k] ? " (TWICE)" : " (NEVER)");
		printf("%s\n", other ? ", and a send of a content not queued in this round" : "");
	}
	return bad;
}

#define PHYS_BASE 0x800000000ull
#define PHYS_SIZE (64ull << 20)
#define PG        4096ull
#define TEXT_VA   0x100000000ull
#define DATA_VA   0x110000000ull
#define STACK_VA  0x120000000ull
#define VIC_VA    0x130000000ull
#define VIC2_VA   0x131000000ull
#define SPARE_VA  0x140000000ull
#define TEXT_PA   (PHYS_BASE)
#define DATA_PA   (PHYS_BASE + 0x100000)
#define STACK_PA  (DATA_PA + PG)
#define VIC_PA    (DATA_PA + 12 * PG)
#define VIC2_PA   (DATA_PA + 13 * PG)
#define SPARE_PA  (DATA_PA + 14 * PG)
#define E_READ    0x000
#define E_WRITE   0x040

static struct um_hostops ops;
static uint8_t *physmap;
static int failures, inconclusive;
static _Thread_local uint32_t my_cpu;
static uint32_t cpu_self(void) { return my_cpu; }
#define CHECK(c, ...) do { if (c) printf("PASS "); else { printf("FAIL "); failures++; } printf(__VA_ARGS__); printf("\n"); fflush(stdout); } while (0)
static volatile uint64_t *G2H(uint64_t pa) { return (volatile uint64_t *)(physmap + (pa - PHYS_BASE)); }
static uint64_t now_ns(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
}

struct runner { um_uthread_t t; uint32_t cpu; struct um_uregs u; struct um_uevent ev; int64_t rc; _Atomic int done; };
static void *run_main(void *arg)
{
	struct runner *r = arg;
	my_cpu = r->cpu;
	r->rc = ops.uthread_run(r->t, &r->u, &r->ev);
	atomic_store(&r->done, 1);
	return NULL;
}
/* report area of thread i: DATA_PA + 0x100 * i, words 0 (last read), 1 (count), 2 (value to write) */
static volatile uint64_t *rep(int i) { return G2H(DATA_PA + 0x100 * (uint64_t)i); }
static void setregs(struct runner *r, int i, uint64_t entry, uint64_t vic)
{
	memset(&r->u, 0, sizeof(r->u));
	memset(&r->ev, 0, sizeof(r->ev));
	r->u.rip = TEXT_VA + entry;
	r->u.rsp = STACK_VA + (uint64_t)(2 + 2 * i) * PG;
	r->u.rflags = 0x202;
	r->u.rdi = vic;
	r->u.r8 = DATA_VA + 0x100 * (uint64_t)i;
	atomic_store(&r->done, 0);
}
static int start(struct runner *r, pthread_t *th) { return pthread_create(th, NULL, run_main, r); }
static int wait_count(int i, uint64_t min, uint64_t ns)
{
	const uint64_t t0 = now_ns();
	while (rep(i)[1] < min && now_ns() - t0 < ns)
		usleep(50);
	return rep(i)[1] >= min;
}

/* kind 0: one full queue's worth of maps (MB_MAXOPS, 72, separate pages so nothing coalesces): it does not fit
   behind the queued op, so as_batch flushes the queue first (and the hook holds that flush), then queues its own.
   kind 1: as_unmap(VIC2) */
#define BIG_N 72
struct opth { um_as_t as; int kind; int64_t rc; };
static void *op_main(void *arg)
{
	struct opth *o = arg;
	my_cpu = 3;
	if (o->kind) {
		o->rc = ops.as_unmap(o->as, VIC2_VA, PG);
		return NULL;
	}
	struct um_as_op b[BIG_N];
	for (int k = 0; k < BIG_N; k++)
		b[k] = (struct um_as_op){ 1, UM_PROT_READ, SPARE_VA + 2 * (uint64_t)k * PG, SPARE_PA, PG };
	o->rc = ops.as_batch(o->as, b, BIG_N);
	return NULL;
}

/* one round; returns a bit mask of what went wrong (0 = pass) */
enum { W_SETUP = 1, W_SEEN = 2, W_PAGE = 4, W_EV = 8, W_RESENT = 16, W_LOST = 32, W_MISS = 64 };
static unsigned round1(int mode, unsigned rd, unsigned *n_window)
{
	const int protect = mode == 1, fail = mode == 2;
	const uint64_t old = 0x01d0000000ull + rd, marker = 0x5ec2e70000000000ull + rd, newv = 0x9e3779b900000000ull + rd;
	const uint64_t marker2 = 0x5ec2e80000000000ull + rd;
	for (int i = 0; i < 3; i++)
		rep(i)[0] = rep(i)[1] = rep(i)[2] = 0;
	*G2H(VIC_PA) = old;
	*G2H(VIC2_PA) = old;
	um_as_t as = 0;
	struct runner r[2];
	memset(r, 0, sizeof(r));
	if (ops.as_create(&as))
		return W_SETUP;
	int64_t e = ops.as_map(as, TEXT_VA, TEXT_PA, PG, UM_PROT_READ | UM_PROT_EXEC);
	e |= ops.as_map(as, DATA_VA, DATA_PA, PG, UM_PROT_READ | UM_PROT_WRITE);
	e |= ops.as_map(as, STACK_VA, STACK_PA, 8 * PG, UM_PROT_READ | UM_PROT_WRITE);
	e |= ops.as_map(as, VIC_VA, VIC_PA, PG, UM_PROT_READ | UM_PROT_WRITE);
	e |= ops.as_map(as, VIC2_VA, VIC2_PA, PG, UM_PROT_READ | UM_PROT_WRITE);
	unsigned bad = 0;
	int made = 0;
	uint32_t p0 = 0;
	int tq_on = 0, tq_ready = 0;
	if (!e && !ops.uthread_create(as, &r[0].t)) {
		made = 1;
		if (!ops.uthread_create(as, &r[1].t))
			made = 2;
	}
	if (e || made < 2) {
		bad = W_SETUP;
		goto out;
	}
	r[0].cpu = 1;
	r[1].cpu = 2;
	/* 1. both run a reader on VIC once (its page tables are filled), then go back to the kernel */
	pthread_t th[2];
	for (int i = 0; i < 2; i++) {
		setregs(&r[i], i, E_READ, VIC_VA);
		if (start(&r[i], &th[i])) {
			bad = W_SETUP;
			goto out;
		}
	}
	int ok = wait_count(0, 1000, 2000000000ull) && wait_count(1, 1000, 2000000000ull);
	for (int i = 0; i < 2; i++) {
		ops.uthread_kick(r[i].t);
		pthread_join(th[i], NULL);
		if (r[i].rc || r[i].ev.kind != UM_UEV_INTERRUPT)
			ok = 0;
	}
	if (!ok || rep(0)[0] != old || rep(1)[0] != old) {
		bad = W_SETUP;
		goto out;
	}
	if (um_skas_test_tq_pos && um_skas_test_tq_get) {
		p0 = um_skas_test_tq_pos();
		tq_on = 1;
	}
	/* 2. the change XNU counts as done once the call returns */
	if (protect) {
		if (ops.as_protect(as, VIC_VA, PG, UM_PROT_READ)) {
			bad = W_SETUP;
			goto out;
		}
	} else {
		if (fail)
			um_skas_test_fail_next(as);   /* appended to this batch, which is queued with it */
		if (ops.as_unmap(as, VIC_VA, PG)) {
			bad = W_SETUP;
			goto out;
		}
		*G2H(VIC_PA) = marker;        /* the page's next owner */
	}
	const uint64_t want = protect ? old : marker;
	struct um_skas_info i0, i1;
	um_skas_get_info(&i0);
	const uint32_t f0 = um_skas_test_flush_entered();
	/* 3. a later op flushes the queue and is held; resume both uthreads and queue one more change meanwhile */
	struct opth fo = { as, 0, 0 }, qo = { as, 1, 0 };
	pthread_t fth, qth;
	if (pthread_create(&fth, NULL, op_main, &fo)) {
		bad = W_SETUP;
		goto out;
	}
	const uint64_t w0 = now_ns();
	while (um_skas_test_flush_entered() == f0 && now_ns() - w0 < 2000000000ull)
		usleep(20);
	const int in_window = um_skas_test_flush_entered() != f0;
	if (in_window)
		(*n_window)++;
	rep(0)[2] = newv;
	rep(1)[2] = newv + 1;
	setregs(&r[0], 0, E_WRITE, VIC_VA);
	setregs(&r[1], 1, protect ? E_WRITE : E_READ, VIC_VA);   /* a reader of a read-only page never faults */
	int started = 0;
	for (int i = 0; i < 2; i++)
		if (!start(&r[i], &th[i]))
			started++;
	const int qok = fail || !pthread_create(&qth, NULL, op_main, &qo);   /* fail: the task is gone */
	pthread_join(fth, NULL);
	if (!fail && qok)
		pthread_join(qth, NULL);
	*G2H(VIC2_PA) = marker2;              /* VIC2's next owner, once as_unmap(VIC2) has returned */
	/* the runs end with a fault on VIC once the change is applied; an early run loops until then */
	for (int i = 0; i < started; i++)
		pthread_join(th[i], NULL);
	um_skas_get_info(&i1);
	const uint32_t f1 = um_skas_test_flush_entered();
	if (started < 2 || !qok || (!fail && (fo.rc || qo.rc)))
		bad |= W_SETUP;
	static unsigned force_miss = UINT32_MAX, nround;
	if (force_miss == UINT32_MAX) {
		const char *fm = getenv("XNU_UM_TEST_DQ_MISS");
		force_miss = fm ? (unsigned)atoi(fm) : 0;
	}
	if (!in_window || (force_miss && ++nround % force_miss == 0))
		bad |= W_MISS;                    /* the resume missed the held flush: proves nothing */
	if (rep(1)[0] == marker)
		bad |= W_SEEN;                    /* the reader saw the page's next owner's data */
	if (*G2H(VIC_PA) != want)
		bad |= W_PAGE;                    /* the writer changed a page it no longer had (write access) */
	for (int i = 0; i < 2; i++)
		if (fail ? (r[i].rc == 0 && r[i].ev.kind != UM_UEV_DEAD) :
			   (r[i].rc || r[i].ev.kind != UM_UEV_FAULT || (r[i].ev.addr & ~(PG - 1)) != VIC_VA))
			bad |= W_EV;
	if (fail)
		goto out;                         /* no queue accounting and no VIC2 step for a killed task */
	/* two queue contents were sent to the stub: the held one and the big batch queued behind it. Each goes once,
	   either by a flush (counted by the hook) or with a resume (defer_chains) */
	if (tq_on)
		tq_ready = 1;                     /* checked by sequence at the end of the round */
	else if (f1 - f0 + (i1.defer_chains - i0.defer_chains) != 2)
		bad |= W_RESENT;
	/* 4. the change made during the hold is in effect: a reader on VIC2 faults at once */
	rep(1)[0] = rep(1)[1] = 0;
	setregs(&r[1], 1, E_READ, VIC2_VA);
	if (!start(&r[1], &th[1])) {
		const uint64_t t0 = now_ns();
		while (!atomic_load(&r[1].done) && now_ns() - t0 < 200000000ull)
			usleep(50);
		if (!atomic_load(&r[1].done)) {
			bad |= W_LOST;
			ops.uthread_kick(r[1].t);
		}
		pthread_join(th[1], NULL);
		if (rep(1)[0] == marker2 || r[1].ev.kind != UM_UEV_FAULT || (r[1].ev.addr & ~(PG - 1)) != VIC2_VA)
			bad |= W_LOST;
	} else {
		bad |= W_SETUP;
	}
	if (tq_ready) {
		uint32_t hn;
		if (tq_check(mode, rd, p0, um_skas_test_tq_pos(), &hn))
			bad |= W_RESENT;
		held_run[mode][hn == UINT32_MAX ? 0 : hn ? 2 : 1]++;
		if (hn == 0 || hn == UINT32_MAX)
			bad |= W_MISS;              /* no resume waited inside the held flush: proves nothing */
	}
out:
	for (int i = 0; i < made; i++)
		ops.uthread_destroy(r[i].t);
	ops.as_destroy(as);
	*G2H(VIC_PA) = 0;
	*G2H(VIC2_PA) = 0;
	return bad;
}

int main(int argc, char **argv)
{
	setvbuf(stdout, NULL, _IOLBF, 0);
	const unsigned rounds = argc > 1 ? (unsigned)atoi(argv[1]) : 100;
	const unsigned hold = argc > 2 ? (unsigned)atoi(argv[2]) : 5000;
	if (!rounds || rounds > 100000 || hold > 1000000)
		return 2;
	if (!um_skas_test_flush_hold || !um_skas_test_flush_entered) {
		printf("dqrace: this tree has no um_skas_test_flush_hold: n/a\nRESULT OK (0 failures)\n");
		return 0;
	}
	struct um_skas_config cfg = { .size = sizeof(cfg), .phys_base = PHYS_BASE, .phys_size = PHYS_SIZE,
				      .cpu_self = cpu_self, .run_mode = UM_SKAS_RUN_RING };
	int mfd = memfd_create("physmem", MFD_CLOEXEC);
	if (mfd < 0 || ftruncate(mfd, PHYS_SIZE) < 0) { perror("memfd"); return 2; }
	physmap = mmap(NULL, PHYS_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, mfd, 0);
	if (physmap == MAP_FAILED) { perror("mmap"); return 2; }
	FILE *bf = fopen(DQBLOB_PATH, "rb");
	if (!bf) { perror(DQBLOB_PATH); return 2; }
	size_t bl = fread((void *)G2H(TEXT_PA), 1, PG, bf);
	fclose(bf);
	ops.version = UM_HOSTOPS_VERSION;
	ops.size = sizeof(ops);
	CHECK(um_skas_install(&ops, mfd, &cfg) == 0 && bl >= 0x60, "um_skas_install, blob %zu bytes", bl);
	struct um_skas_info S0;
	um_skas_get_info(&S0);
	if (S0.run_mode != UM_SKAS_RUN_RING || !S0.defer) {
		printf("ring mode or queueing unavailable (run_mode %u, defer %u): n/a\nRESULT OK (0 failures)\n", S0.run_mode,
		       S0.defer);
		return 0;
	}
	um_skas_test_flush_hold(hold);
	static const char *const wn[] = { "setup", "reader saw the next owner's data", "victim page changed",
					  "run did not end with a fault on the victim (fail: with DEAD)", "queue contents not sent exactly once",
					  "change made during the hold lost" };
	static const char *const mn[] = { "unmap", "protect", "fail" };
	for (int mode = 0; mode < 3; mode++) {
		if (mode == 2 && !um_skas_test_fail_next) {
			printf("dqrace fail: this tree has no um_skas_test_fail_next: n/a\n");
			continue;
		}
		unsigned nbad = 0, win = 0, why[6] = { 0 }, tries = 0, miss = 0, hit = 0;
		for (unsigned rd = 0; hit < rounds && tries < 3 * rounds; rd++, tries++) {
			unsigned b = round1(mode, rd, &win);
			if (b & W_MISS) {
				miss++;
				b &= ~(unsigned)W_MISS;
			} else
				hit++;
			if (b)
				nbad++;
			for (int k = 0; k < 6; k++)
				if (b & (1u << k))
					why[k]++;
		}
		printf("dqrace %s: %u rounds asked, %u tries, flush held %u us, resumes inside the held flush %u, missed %u, "
		       "counted %u, bad rounds %u", mn[mode], rounds, tries, hold, win, miss, hit, nbad);
		for (int k = 0; k < 6; k++)
			if (why[k])
				printf(" | %s %u", wn[k], why[k]);
		printf("\n");
		if (um_skas_test_tq_pos)
			printf("dqrace %s: held flushes that ended with a uthread waiting in user mode %u, with none %u, rounds without "
			       "a held flush %u, log overruns %u\n", mn[mode], held_run[mode][2], held_run[mode][1], held_run[mode][0],
			       tq_lost[mode]);
		if (nbad || hit >= rounds)
			CHECK(nbad == 0, "dqrace %s: %u rounds hit the window and none broke the queue contract", mn[mode], hit);
		else {
			inconclusive++;
			printf("INCONCLUSIVE dqrace %s: only %u of %u rounds hit the window in %u tries (no bad round): run it "
			       "again on a quieter CPU\n", mn[mode], hit, rounds, tries);
		}
	}
	um_skas_test_flush_hold(0);
	printf("RESULT %s (%d failures, %d inconclusive)\n", failures ? "FAIL" : inconclusive ? "INCONCLUSIVE" : "OK",
	       failures, inconclusive);
	return failures ? 1 : 0;
}
