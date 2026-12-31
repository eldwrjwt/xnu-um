/*
 * xnu-um host: unit test of shape B slots (runtime/cpu.c slot_claim / slot_release / slot entry; scratch nthreads,
 * DESIGN-B.md 4.2), linked with the real cpu.c and stubs for the rest. Each configuration runs in its own child
 * (cpu.c state is per process), confined to 2 host CPUs so that the worker threads outnumber the CPUs and Linux
 * preempts slot holders:
 *   - workers (>= 2 x K threads): claim, enter (the stand-in for XNU: per-slot owner word, a per-slot counter
 *     updated non-atomically, a shared spin lock and counter), sometimes yield while holding the slot, release;
 *   - every 4th worker is a "lock holder" (rule 4): it takes a shared mutex with no slot, claims UM_SLOT_LOCKED,
 *     and half the time releases the slot and re-claims it with the mutex held (a block while holding a mutex);
 *   - one NOWAIT thread claims with UM_SLOT_NOWAIT only and must never wait; the host timer thread probes too;
 *   - K small enough to force waits, with and without reserved slots.
 * Checked: per-slot exclusivity (owner word, no lost per-slot updates), no lost wakeup / deadlock (a watchdog fails
 * the run after 3 s without progress), no starvation (every worker finishes its share; longest single wait per
 * class reported, fails above 2 s), the waits path ran, cpu_self() is restored after release, and misuse aborts.
 * The last configuration runs the XNU_UM_SLOT_STRESS driver itself (the one used in the CLI boot).
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#define _GNU_SOURCE
#include "runtime_int.h"
#include "../loader/loader.h"
#include <um/hostops_b.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

int um_cpus_init(uint32_t ncpus, uint64_t stack);
void um_cpu_fill_ops(struct um_hostops *ops);

static int g_checks, g_fail;
#define CHECK(c, ...) do { g_checks++; if (!(c)) { g_fail++; printf("FAIL %s:%d: ", __FILE__, __LINE__); \
	printf(__VA_ARGS__); printf("\n"); fflush(stdout); } } while (0)

/* ---- stubs for what cpu.c needs from the rest of the runtime ---- */
int um_addr_is_host_text(uint64_t pc) { (void)pc; return 0; }
uint64_t um_arch_uc_pc(void *uc) { (void)uc; return 0; }
void um_arch_redirect_irq(void *uc) { (void)uc; }
int um_arch_iret(void *uc) { (void)uc; return -1; }
uint32_t um_arch_fault_access(void *uc, void *si) { (void)uc; (void)si; return 0; }
void um_arch_ktrap_from_uregs(uint64_t *save, const struct um_uregs *r) { (void)save; (void)r; }
void um_arch_ktrap_to_uregs(const uint64_t *save, struct um_uregs *r) { (void)save; (void)r; }
uint64_t um_arch_ktrap_pc(const uint64_t *save, uint32_t trapno) { (void)save; (void)trapno; return 0; }
void um_arch_ktrap_refault(uint64_t *save, uint32_t trapno) { (void)save; (void)trapno; }
int um_arch_redirect_kfault(void *uc, uint64_t addr, uint32_t access, uint64_t pc)
{
	(void)uc; (void)addr; (void)access; (void)pc;
	return -1;
}
int um_arch_redirect_ktrap(void *uc, uint32_t trapno) { (void)uc; (void)trapno; return -1; }
/* P-M12 stand-ins: the fake frame is { pc, first GPR, sp }; like x86_64, a changed sp is refused */
#if defined(__x86_64__)
#define KF_PC(r) ((r)->rip)
#define KF_G0(r) ((r)->rax)
#define KF_SP(r) ((r)->rsp)
#else
#define KF_PC(r) ((r)->pc)
#define KF_G0(r) ((r)->x[0])
#define KF_SP(r) ((r)->sp)
#endif
void um_arch_kfault_to_uregs(const uint64_t *save, struct um_uregs *r)
{
	KF_PC(r) = save[0];
	KF_G0(r) = save[1];
	KF_SP(r) = save[2];
}
int um_arch_kfault_from_uregs(uint64_t *save, const struct um_uregs *r)
{
	if (KF_SP(r) != save[2])
		return -1;
	save[0] = KF_PC(r);
	save[1] = KF_G0(r);
	return 0;
}
int um_kva_is_kernel(uint64_t va) { (void)va; return 0; }
struct um_image *um_image_for_addr(uint64_t addr) { (void)addr; return NULL; }
uint64_t um_pac_strip(uint64_t p) { return p; }
void um_hstack_thread_init(void) {}
__thread struct um_uregs *um_ktrap_regs;   /* hstack.c is not linked */
void um_hstack_thread_fini(void) {}
void um_hstack_bounds(uint64_t *lo, uint64_t *top) { *lo = *top = 0; }
void um_gpu_window_log(void) {}
void um_kmem_lazy_log(void) {}
void um_slideshare_log(void) {}
void um_host_abort(const char *msg)
{
	fprintf(stderr, "abort: %s\n", msg);
	_exit(99);
}

static unsigned long long g_lw[2] = { ~0ull, ~0ull }, g_lmax[2], g_none = ~0ull, g_stress_done = ~0ull;
void um_log(const char *fmt, ...)
{
	char b[512];
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(b, sizeof(b), fmt, ap);
	va_end(ap);
	printf("  %s\n", b);
	unsigned long long w, sl, avg, mx;
	if (sscanf(b, "shape B: ordinary waits %llu sleeps %llu avg_us %llu max_us %llu", &w, &sl, &avg, &mx) == 4) {
		g_lw[0] = w;
		g_lmax[0] = mx;
	}
	if (sscanf(b, "shape B: locked waits %llu sleeps %llu avg_us %llu max_us %llu", &w, &sl, &avg, &mx) == 4) {
		g_lw[1] = w;
		g_lmax[1] = mx;
	}
	const char *p = strstr(b, " none ");
	if (!strncmp(b, "shape B: slots ", 15) && p)
		sscanf(p, " none %llu", &g_none);
	unsigned dn, tot;
	if (sscanf(b, "shape B: slot stress: %u of %u threads done", &dn, &tot) == 2)
		g_stress_done = dn;
}

uint64_t um_now_ns(void);
uint32_t um_cpu_self(void);

/* ---- the stand-in for XNU's side of an entry ---- */
static uint32_t g_ncpu, g_k;
static _Atomic uint64_t g_owner[UM_MAX_CPUS];
static volatile uint64_t g_pc[UM_MAX_CPUS];        /* non-atomic: a second owner loses updates */
static _Atomic uint64_t g_bodies, g_conflicts, g_badslot, g_selfbad, g_timer_bodies;
static pthread_spinlock_t g_spin;
static uint64_t g_shared;                          /* under g_spin */
static pthread_mutex_t g_mtx[4] = { PTHREAD_MUTEX_INITIALIZER, PTHREAD_MUTEX_INITIALIZER,
	PTHREAD_MUTEX_INITIALIZER, PTHREAD_MUTEX_INITIALIZER };
static _Atomic int g_stop;

static void body(uint32_t slot, uint64_t me)
{
	if (slot < g_ncpu || slot >= g_k) {
		atomic_fetch_add(&g_badslot, 1);
		return;
	}
	if (um_cpu_self() != slot)
		atomic_fetch_add(&g_selfbad, 1);
	uint64_t z = 0;
	if (!atomic_compare_exchange_strong(&g_owner[slot], &z, me))
		atomic_fetch_add(&g_conflicts, 1);
	uint64_t v = g_pc[slot];
	for (volatile int i = 0; i < 64; i++) {
	}
	g_pc[slot] = v + 1;
	pthread_spin_lock(&g_spin);
	g_shared++;
	pthread_spin_unlock(&g_spin);
	atomic_store(&g_owner[slot], 0);
	atomic_fetch_add(&g_bodies, 1);
}

/* The host timer thread keeps probing after the workers end, so g_pc and g_bodies can be read across one in-flight
   entry (pc bumped, bodies not yet). Take a snapshot where bodies did not move and pc matches it; a lost update keeps
   the sum below bodies for good, so it never matches. Returns the matched sum, or the last sum seen. */
static uint64_t pc_sum_stable(uint64_t *bodies)
{
	uint64_t pcs = 0, b0 = 0;
	for (int t = 0; t < 200; t++) {
		b0 = atomic_load(&g_bodies);
		pcs = 0;
		for (uint32_t i = 0; i < UM_MAX_CPUS; i++)
			pcs += g_pc[i];
		if (pcs == b0 && __atomic_load_n(&g_shared, __ATOMIC_SEQ_CST) == b0 && atomic_load(&g_bodies) == b0)
			break;
		struct timespec ts = { 0, 1000000 };
		nanosleep(&ts, NULL);
	}
	*bodies = b0;
	return pcs;
}

static void entry(uint32_t slot, uint32_t kind)
{
	if (kind == UM_SLOT_KIND_TIMER)
		atomic_fetch_add(&g_timer_bodies, 1);
	body(slot, (uint64_t)pthread_self());
}

struct worker {
	pthread_t th;
	int locked, mtx;
	uint32_t iters;
	uint64_t done, maxwait_ns;
};
static const struct um_slot_ops *g_ops;

static uint32_t claim_timed(struct worker *w, uint32_t flags)
{
	uint64_t t0 = um_now_ns();
	uint32_t s = g_ops->slot_claim(flags);
	uint64_t d = um_now_ns() - t0;
	if (d > w->maxwait_ns)
		w->maxwait_ns = d;
	return s;
}

static void *worker_main(void *a)
{
	struct worker *w = a;
	const uint64_t me = (uint64_t)pthread_self();
	for (uint32_t i = 0; i < w->iters && !atomic_load(&g_stop); i++) {
		if (w->locked) {
			pthread_mutex_lock(&g_mtx[w->mtx]);         /* slotless, like a parked mutex waiter (rule 2) */
			uint32_t s = claim_timed(w, UM_SLOT_LOCKED);
			body(s, me);
			if (i & 1) {                                 /* blocks holding the mutex: release, re-claim */
				g_ops->slot_release(s);
				sched_yield();
				s = claim_timed(w, UM_SLOT_LOCKED);
				body(s, me);
			}
			g_ops->slot_release(s);
			pthread_mutex_unlock(&g_mtx[w->mtx]);
		} else {
			uint32_t s = claim_timed(w, 0);
			body(s, me);
			if (i & 1)
				sched_yield();                           /* preempted while holding the slot */
			g_ops->slot_release(s);
		}
		if (um_cpu_self() != UINT32_MAX)
			atomic_fetch_add(&g_selfbad, 1);
		w->done++;
	}
	return NULL;
}

static _Atomic uint64_t g_nw_ok, g_nw_none, g_nw_max_ns;
static void *nowait_main(void *a)
{
	(void)a;
	const uint64_t me = (uint64_t)pthread_self();
	while (!atomic_load(&g_stop)) {
		uint64_t t0 = um_now_ns();
		uint32_t s = g_ops->slot_claim(UM_SLOT_NOWAIT);
		uint64_t d = um_now_ns() - t0;
		if (d > atomic_load(&g_nw_max_ns))
			atomic_store(&g_nw_max_ns, d);
		if (s == UM_SLOT_NONE) {
			atomic_fetch_add(&g_nw_none, 1);
		} else {
			body(s, me);
			g_ops->slot_release(s);
			atomic_fetch_add(&g_nw_ok, 1);
		}
		sched_yield();
	}
	return NULL;
}

static void confine(int ncpu)
{
	cpu_set_t cur, set;
	CPU_ZERO(&set);
	if (sched_getaffinity(0, sizeof(cur), &cur))
		return;
	for (int i = 0, n = 0; i < CPU_SETSIZE && n < ncpu; i++)
		if (CPU_ISSET(i, &cur)) {
			CPU_SET(i, &set);
			n++;
		}
	sched_setaffinity(0, sizeof(set), &set);
}

static void setenvu(const char *k, unsigned v)
{
	char b[16];
	snprintf(b, sizeof(b), "%u", v);
	setenv(k, b, 1);
}

/* one configuration; returns the number of failed checks */
static int run_config(const char *name, uint32_t ncpus, uint32_t k, uint32_t nworkers, uint32_t iters, int expect_waits)
{
	g_ncpu = ncpus;
	g_k = k;
	confine(2);
	setenv("XNU_UM_SHAPE_B", "1", 1);
	setenvu("XNU_UM_SLOTS", k);
	setenvu("XNU_UM_ALLOW_CPUS", 2);
	pthread_spin_init(&g_spin, 0);
	printf("config %s: %u vCPUs, K %u, %u workers x %u, 2 host CPUs\n", name, ncpus, k, nworkers, iters);
	CHECK(um_cpus_init(ncpus, 0) == 0, "um_cpus_init");
	CHECK(um_slots_n() == k, "um_slots_n %u, want %u", um_slots_n(), k);
	g_ops = um_slots_ops();
	g_ops->set_slot_entry(entry);

	struct worker *w = calloc(nworkers, sizeof(*w));
	for (uint32_t i = 0; i < nworkers; i++) {
		w[i].locked = (i % 4) == 0;
		w[i].mtx = (int)((i / 4) % 4);
		w[i].iters = iters;
		pthread_create(&w[i].th, NULL, worker_main, &w[i]);
	}
	pthread_t nw;
	pthread_create(&nw, NULL, nowait_main, NULL);

	/* watchdog: progress at least every 3 s */
	uint64_t last = 0, last_t = um_now_ns(), t_start = last_t;
	int stalled = 0;
	for (;;) {
		uint64_t tot = 0, fin = 0;
		for (uint32_t i = 0; i < nworkers; i++) {
			tot += __atomic_load_n(&w[i].done, __ATOMIC_RELAXED);
			fin += __atomic_load_n(&w[i].done, __ATOMIC_RELAXED) == iters;
		}
		if (fin == nworkers)
			break;
		uint64_t now = um_now_ns();
		if (tot != last) {
			last = tot;
			last_t = now;
		} else if (now - last_t > 3000000000ull) {
			stalled = 1;
			break;
		}
		struct timespec ts = { 0, 50000000 };
		nanosleep(&ts, NULL);
	}
	uint64_t elapsed_ms = (um_now_ns() - t_start) / 1000000;
	CHECK(!stalled, "no progress for 3 s (lost wakeup or deadlock): %llu entries done", (unsigned long long)last);
	if (stalled) {
		printf("config %s: STALLED, free/waiters state dumped by the exit line\n", name);
		um_slots_stats();
		fflush(stdout);
		_exit(g_fail ? g_fail : 1);
	}
	atomic_store(&g_stop, 1);
	pthread_join(nw, NULL);
	uint64_t min = UINT64_MAX, maxw[2] = { 0, 0 }, sum = 0, slowest = 0;
	for (uint32_t i = 0; i < nworkers; i++) {
		pthread_join(w[i].th, NULL);
		sum += w[i].done;
		if (w[i].done < min)
			min = w[i].done;
		if (w[i].maxwait_ns > maxw[w[i].locked])
			maxw[w[i].locked] = w[i].maxwait_ns;
		if (w[i].maxwait_ns > slowest)
			slowest = w[i].maxwait_ns;
	}
	/* let the timer thread finish an in-flight probe */
	struct timespec ts = { 0, 30000000 };
	nanosleep(&ts, NULL);
	uint64_t pcb, pcs = pc_sum_stable(&pcb);
	um_slots_stats();
	printf("config %s: %llu worker rounds in %llu ms, %llu entries (timer %llu, nowait ok %llu / none %llu, "
	       "nowait claim max %llu us); worker longest wait: ordinary %llu us, locked %llu us\n",
	       name, (unsigned long long)sum, (unsigned long long)elapsed_ms, (unsigned long long)atomic_load(&g_bodies),
	       (unsigned long long)atomic_load(&g_timer_bodies), (unsigned long long)atomic_load(&g_nw_ok),
	       (unsigned long long)atomic_load(&g_nw_none), (unsigned long long)(atomic_load(&g_nw_max_ns) / 1000),
	       (unsigned long long)(maxw[0] / 1000), (unsigned long long)(maxw[1] / 1000));
	CHECK(atomic_load(&g_conflicts) == 0, "%llu entries found their slot owned", (unsigned long long)atomic_load(&g_conflicts));
	CHECK(atomic_load(&g_badslot) == 0, "%llu claims returned a slot outside [ncpus, K)", (unsigned long long)atomic_load(&g_badslot));
	CHECK(atomic_load(&g_selfbad) == 0, "%llu cpu_self() mismatches", (unsigned long long)atomic_load(&g_selfbad));
	CHECK(pcs == pcb, "per-slot counters %llu != entries %llu (lost updates: two owners)",
	      (unsigned long long)pcs, (unsigned long long)pcb);
	CHECK(g_shared >= pcb, "shared counter %llu != entries %llu", (unsigned long long)g_shared,
	      (unsigned long long)atomic_load(&g_bodies));
	CHECK(min == iters, "a worker finished only %llu of %u rounds (starved)", (unsigned long long)min, iters);
	CHECK(slowest < 2000000000ull, "longest single wait %llu ms", (unsigned long long)(slowest / 1000000));
	CHECK(atomic_load(&g_nw_max_ns) < 200000000ull, "a NOWAIT claim took %llu ms", (unsigned long long)(atomic_load(&g_nw_max_ns) / 1000000));
	if (expect_waits)
		CHECK(g_lw[0] != ~0ull && g_lw[0] > 0, "the waits path did not run: ordinary %llu locked %llu", g_lw[0], g_lw[1]);
	CHECK(atomic_load(&g_timer_bodies) > 0 || g_none > 0, "the timer probe neither entered nor got NONE");
	free(w);
	fflush(stdout);
	return g_fail;
}

static int run_driver(void)
{
	g_ncpu = 3;
	g_k = 16;
	confine(2);
	setenv("XNU_UM_SHAPE_B", "1", 1);
	setenv("XNU_UM_SLOTS", "16", 1);
	setenv("XNU_UM_ALLOW_CPUS", "2", 1);
	setenv("XNU_UM_SLOT_STRESS", "32", 1);
	setenv("XNU_UM_SLOT_STRESS_N", "3000", 1);
	pthread_spin_init(&g_spin, 0);
	printf("config driver: XNU_UM_SLOT_STRESS=32 x 3000, K 16, 3 vCPUs, 2 host CPUs\n");
	CHECK(um_cpus_init(3, 0) == 0, "um_cpus_init");
	g_ops = um_slots_ops();
	g_ops->set_slot_entry(entry);
	uint64_t t0 = um_now_ns();
	for (;;) {
		uint64_t b = atomic_load(&g_bodies);
		if (b >= 32ull * 3000 + atomic_load(&g_timer_bodies))
			break;
		if (um_now_ns() - t0 > 30000000000ull)
			break;
		struct timespec ts = { 0, 50000000 };
		nanosleep(&ts, NULL);
	}
	struct timespec ts = { 0, 50000000 };
	nanosleep(&ts, NULL);
	um_slots_stats();
	CHECK(g_stress_done == 32, "stress driver: %llu of 32 threads done in %llu ms", g_stress_done,
	      (unsigned long long)((um_now_ns() - t0) / 1000000));
	CHECK(atomic_load(&g_conflicts) == 0 && atomic_load(&g_badslot) == 0 && atomic_load(&g_selfbad) == 0,
	      "driver: conflicts %llu bad %llu self %llu", (unsigned long long)atomic_load(&g_conflicts),
	      (unsigned long long)atomic_load(&g_badslot), (unsigned long long)atomic_load(&g_selfbad));
	uint64_t pcb, pcs = pc_sum_stable(&pcb);
	CHECK(pcs == pcb, "driver: per-slot counters %llu != entries %llu", (unsigned long long)pcs,
	      (unsigned long long)pcb);
	printf("config driver: %llu entries in %llu ms\n", (unsigned long long)atomic_load(&g_bodies),
	       (unsigned long long)((um_now_ns() - t0) / 1000000));
	fflush(stdout);
	return g_fail;
}

/* Stage 1b (PV ticket wait on a borrowed slot): the "set waitmask, recheck, cpu_idle(deadline)" / "store, check
   waitmask, cpu_wake" pairing must lose no wake. PW pairs: the waiter holds a borrowed slot for the whole run and
   waits for its turn k; its kicker (no slot) publishes k after a random delay and wakes the slot if the mask is set.
   A wait that ends by its deadline although the turn was already published before it is a lost wake ("late"). */
#define PW 4
#define PW_N 20000
static _Atomic uint32_t pw_serving[PW], pw_mask[PW], pw_ack[PW];
static uint32_t pw_slot[PW];
static _Atomic uint64_t pw_waits, pw_late, pw_spur, pw_maxwait, pw_fast;   /* fast: park ended < 3 us (the wake raced it) */
static struct um_hostops pw_ops;

static void *pw_waiter(void *a)
{
	uint32_t i = (uint32_t)(uintptr_t)a;
	uint32_t s = g_ops->slot_claim(0);
	pw_slot[i] = s;
	atomic_store(&pw_ack[i], UINT32_MAX);   /* slot known */
	for (uint32_t k = 1; k <= PW_N; k++) {
		for (;;) {
			atomic_store(&pw_mask[i], 1);                /* seq_cst: publish, then recheck */
			if (atomic_load(&pw_serving[i]) == k)
				break;
			uint64_t t0 = um_now_ns(), dl = t0 + 50000000ull;   /* 50 ms backstop */
			pw_ops.cpu_idle(s, dl);
			uint64_t t1 = um_now_ns(), d = t1 - t0;
			atomic_fetch_add(&pw_waits, 1);
			uint64_t m = atomic_load(&pw_maxwait);
			while (d > m && !atomic_compare_exchange_weak(&pw_maxwait, &m, d))
				;
			if (atomic_load(&pw_serving[i]) == k) {
				if (t1 >= dl)
					atomic_fetch_add(&pw_late, 1);       /* our turn came, but no wake ended the wait */
				if (d < 3000)
					atomic_fetch_add(&pw_fast, 1);
				break;
			}
			atomic_fetch_add(&pw_spur, 1);               /* an older token or the deadline before our turn */
		}
		atomic_store(&pw_mask[i], 0);
		atomic_store(&pw_ack[i], k);
	}
	g_ops->slot_release(s);
	return NULL;
}

#if defined(__x86_64__)
#define PW_PAUSE() __builtin_ia32_pause()
#elif defined(__aarch64__)
#define PW_PAUSE() __asm__ __volatile__("yield")
#else
#define PW_PAUSE() ((void)0)
#endif
static void *pw_kicker(void *a)
{
	uint32_t i = (uint32_t)(uintptr_t)a;
	uint32_t r = 0x9e3779b9u * (i + 1);
	while (atomic_load(&pw_ack[i]) != UINT32_MAX)
		sched_yield();
	for (uint32_t k = 1; k <= PW_N; k++) {
		r = r * 1664525u + 1013904223u;
		for (uint32_t n = (r >> 24) & 255; n; n--)       /* 0-255 pauses: vary where the race lands */
			PW_PAUSE();
		if ((r & 0x700) == 0)
			sched_yield();
		atomic_store(&pw_serving[i], k);                 /* seq_cst: the turn, then the waitmask */
		if (atomic_load(&pw_mask[i]))
			pw_ops.cpu_wake(pw_slot[i]);
		while (atomic_load(&pw_ack[i]) != k)
			sched_yield();
	}
	return NULL;
}

static int run_pvwake(void)
{
	confine(2);
	setenv("XNU_UM_SHAPE_B", "1", 1);
	setenv("XNU_UM_SLOTS", "8", 1);
	setenv("XNU_UM_ALLOW_CPUS", "2", 1);
	printf("config pvwake: %u waiter/kicker pairs x %u turns on borrowed slots, K 8, 2 vCPUs, 2 host CPUs\n", PW, PW_N);
	CHECK(um_cpus_init(2, 0) == 0, "um_cpus_init");
	g_ops = um_slots_ops();
	um_cpu_fill_ops(&pw_ops);
	CHECK(pw_ops.cpu_idle != NULL && pw_ops.cpu_wake != NULL, "cpu_idle / cpu_wake present");
	pthread_t w[PW], k[PW];
	uint64_t t0 = um_now_ns();
	for (uint32_t i = 0; i < PW; i++) {
		pthread_create(&w[i], NULL, pw_waiter, (void *)(uintptr_t)i);
		pthread_create(&k[i], NULL, pw_kicker, (void *)(uintptr_t)i);
	}
	for (uint32_t i = 0; i < PW; i++) {
		pthread_join(w[i], NULL);
		pthread_join(k[i], NULL);
	}
	printf("config pvwake: %llu parks (%llu ended < 3 us: the wake raced the park), %llu spurious returns, %llu late "
	       "(lost wake), max park %llu us, %llu ms\n", (unsigned long long)pw_waits, (unsigned long long)pw_fast,
	       (unsigned long long)pw_spur, (unsigned long long)pw_late,
	       (unsigned long long)(pw_maxwait / 1000), (unsigned long long)((um_now_ns() - t0) / 1000000));
	CHECK(pw_late == 0, "pvwake: %llu lost wakes", (unsigned long long)pw_late);
	CHECK(pw_waits > 1000, "pvwake: only %llu parks, the race was not exercised", (unsigned long long)pw_waits);
	fflush(stdout);
	return g_fail;
}

static int misuse(int which)
{
	setenv("XNU_UM_SHAPE_B", "1", 1);
	setenv("XNU_UM_SLOTS", "8", 1);
	if (um_cpus_init(2, 0))
		return 1;
	const struct um_slot_ops *o = um_slots_ops();
	uint32_t s = o->slot_claim(0);
	if (which == 0)
		o->slot_release(s + 1);     /* not this thread's slot */
	else
		(void)o->slot_claim(0);    /* second claim */
	return 0;                       /* not reached when the host aborts (exit 99) */
}

static int child_status(pid_t p)
{
	int st = 0;
	waitpid(p, &st, 0);
	if (WIFSIGNALED(st))
		return 1000 + WTERMSIG(st);
	return WEXITSTATUS(st);
}

/* kb_futex_wait / kb_futex_wake must use the same futex flags (lockcut, 29 Dec: a shared wake never reached the private
   waiter in the normal build, so every kernel-half wake waited for the 1 s deadline). The waiter parks with a 1 s
   deadline; 10 ms later the waker changes the word and wakes once. It must return 0 well before the deadline. */
static volatile uint32_t g_kbw_word;
static _Atomic int g_kbw_ready, g_kbw_rc = -1;
static _Atomic uint64_t g_kbw_ns;
static const struct um_slot_ops_b1 *g_kbw_ops;
static void *kbw_waiter(void *a)
{
	(void)a;
	atomic_store(&g_kbw_ready, 1);
	uint64_t t0 = um_now_ns();
	int rc = g_kbw_ops->kb_futex_wait(&g_kbw_word, 0, t0 + 1000000000ull);
	atomic_store(&g_kbw_ns, um_now_ns() - t0);
	atomic_store(&g_kbw_rc, rc);
	return NULL;
}

static int run_kbwake(void)
{
	setenv("XNU_UM_SHAPE_B", "1", 1);
	setenv("XNU_UM_SLOTS", "16", 1);
	CHECK(um_cpus_init(3, 0) == 0, "um_cpus_init");
	g_kbw_ops = (const struct um_slot_ops_b1 *)(const void *)um_slots_ops();
	CHECK(g_kbw_ops != NULL && g_kbw_ops->size >= offsetof(struct um_slot_ops_b1, kb_futex_wake) + sizeof(void *),
	      "slot ops lack kb_futex_wake");
	if (g_fail)
		return g_fail;
	int best_ok = 0;
	for (int round = 0; round < 3 && !best_ok; round++) {   /* a waiter not parked yet after 10 ms is retried */
		g_kbw_word = 0;
		atomic_store(&g_kbw_ready, 0);
		atomic_store(&g_kbw_rc, -1);
		pthread_t th;
		CHECK(pthread_create(&th, NULL, kbw_waiter, NULL) == 0, "pthread_create");
		while (!atomic_load(&g_kbw_ready))
			sched_yield();
		struct timespec ts = { 0, 10000000 };
		nanosleep(&ts, NULL);
		__atomic_store_n(&g_kbw_word, 1, __ATOMIC_SEQ_CST);
		g_kbw_ops->kb_futex_wake(&g_kbw_word, 1);
		pthread_join(th, NULL);
		const uint64_t ns = atomic_load(&g_kbw_ns);
		printf("config kbwake: round %d rc %d after %llu ms\n", round, atomic_load(&g_kbw_rc),
		       (unsigned long long)(ns / 1000000));
		best_ok = atomic_load(&g_kbw_rc) == 0 && ns < 500000000ull;
	}
	CHECK(best_ok, "kb_futex_wake did not wake kb_futex_wait (lost wake: waiter ran to its 1 s deadline)");
	fflush(stdout);
	return g_fail;
}

int main(void)
{
	static const struct { const char *name; uint32_t ncpus, k, workers, iters; int waits; } cfg[] = {
		{ "K16", 3, 16, 32, 4000, 1 },          /* default K for allowance 4; 13 borrowable, R = 2 */
		{ "K6", 3, 6, 12, 3000, 1 },            /* 3 borrowable: 1 ordinary + 2 reserved */
		{ "K4c1", 1, 4, 8, 3000, 1 },           /* 1 vCPU: 3 borrowable, 1 ordinary + 2 reserved */
		{ "K5noR", 3, 5, 16, 3000, 1 },         /* 2 borrowable: no reserve, one shared class pool */
#if defined(__aarch64__)
		{ "K32", 3, 32, 128, 1000, 0 },         /* the arm64 kernel's MAX_CPUS: cpu.c caps the slots there */
#else
		{ "K64", 3, 64, 128, 1000, 0 },         /* full bitmap width */
#endif
	};
	for (unsigned i = 0; i < sizeof(cfg) / sizeof(cfg[0]); i++) {
		fflush(stdout);
		pid_t p = fork();
		if (p == 0)
			_exit(run_config(cfg[i].name, cfg[i].ncpus, cfg[i].k, cfg[i].workers, cfg[i].iters, cfg[i].waits));
		int r = child_status(p);
		CHECK(r == 0, "config %s: child status %d", cfg[i].name, r);
	}
	fflush(stdout);
	pid_t p = fork();
	if (p == 0)
		_exit(run_driver());
	int r = child_status(p);
	CHECK(r == 0, "config driver: child status %d", r);
	fflush(stdout);
	p = fork();
	if (p == 0)
		_exit(run_pvwake());
	r = child_status(p);
	CHECK(r == 0, "config pvwake: child status %d", r);
	fflush(stdout);
	p = fork();
	if (p == 0)
		_exit(run_kbwake());
	r = child_status(p);
	CHECK(r == 0, "config kbwake: child status %d", r);
	for (int m = 0; m < 2; m++) {
		fflush(stdout);
		p = fork();
		if (p == 0) {
			int devnull_rc = freopen("/dev/null", "w", stderr) == NULL;
			(void)devnull_rc;
			_exit(misuse(m));
		}
		r = child_status(p);
		CHECK(r == 99, "misuse %d (%s): status %d, want the host abort (99)", m, m ? "second claim" : "wrong release", r);
	}
	printf("test-slots: %d checks, %d failures\n", g_checks, g_fail);
	return g_fail != 0;
}
