/*
 * xnu-um host: unit test of the IRQ kicks (cpu/cpu.c), linked with the real cpu.c and stubs for the rest:
 *   - flood: a vCPU thread that cannot take its kick signal (UM_SIG_IRQ blocked, which queues realtime signals the
 * same way as a vCPU thread the host does not schedule) while 5000 IRQs are raised, then takes it. One SIGRTMIN+2 per
 * raise would nest them all in the SA_NODEFER handler on the 128 KiB altstack, and the process would die of SIGSEGV. At
 * most one kick is on its way: the child lives,
 *     the handler runs at most twice, every raised line is seen, and the stats line shows the coalesced raises;
 *   - no lost wakeup: 4 raiser threads each raise their own lines one at a time on a vCPU that spins with IRQs
 *     enabled and wait until the handler has seen that line (2 s limit), racing the handler's clear of kicked.
 *   - timer: timer_arm wakes the timer thread only for an earlier time; near-after-far, later re-arm, and
 *     2000 random rounds against a thread re-arming another vCPU's timer as fast as it can: none lost or early;
 *   - kick signals that find the soft mask on are counted; cpu_wake ends a parked cpu_idle (and a
 *     cpu_idle right after a wake) with no pending bit and no signal.
 * The stubbed um_arch_redirect_irq stands in for the trampoline: it takes the pending bits.
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#define _GNU_SOURCE
#include "runtime_int.h"
#include "loader.h"
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdatomic.h>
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
	printf(__VA_ARGS__); printf("\n"); } } while (0)

#if defined(__aarch64__)
#define NPING 2000   /* under qemu-aarch64 */
#else
#define NPING 20000
#endif
#define NFLOOD 5000
#define NRAISERS 4

static _Atomic uint64_t g_seen;        /* lines taken by the handler */
static _Atomic uint64_t g_runs;        /* handler runs that found something pending */
static _Atomic int g_blocked, g_raised, g_unblocked;
static unsigned long long g_kicks = ~0ull, g_coalesced = ~0ull;
static unsigned long long g_tarms = ~0ull, g_tpokes = ~0ull;   /* stats line */
static unsigned long long g_sigs = ~0ull, g_masked = ~0ull;    /* signals that found the soft mask on */

/* ---- stubs for what cpu.c needs from the rest of the runtime ---- */
int um_addr_is_host_text(uint64_t pc) { (void)pc; return 0; }   /* every kick "delivers" */
uint64_t um_arch_uc_pc(void *uc) { (void)uc; return 0; }
void um_arch_redirect_irq(void *uc)
{
	(void)uc;
	struct um_cpu_shared *c = um_cpu_shared(1);
	uint64_t p = __atomic_exchange_n(&c->pending, 0, __ATOMIC_SEQ_CST);
	atomic_fetch_or(&g_seen, p);
	atomic_fetch_add(&g_runs, 1);
}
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
/* register-entry stand-ins: the fake frame is { pc, first GPR, sp }; like x86_64, a changed sp is refused */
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
void um_log(const char *fmt, ...)
{
	char b[512];
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(b, sizeof(b), fmt, ap);
	va_end(ap);
	printf("  %s\n", b);
	const char *k = strstr(b, "kick signals ");
	if (k)
		sscanf(k, "kick signals %llu sent, %llu coalesced; %llu signals taken, %llu with", &g_kicks,
		       &g_coalesced, &g_sigs, &g_masked);
	if (!strncmp(b, "timers: ", 8))
		sscanf(b, "timers: %llu timer_arm calls, %llu timer-thread", &g_tarms, &g_tpokes);
}

static uint64_t now_ms(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000;
}

uint64_t um_now_ns(void);
static struct um_hostops *g_ops;
static _Atomic int g_idle_req, g_idle_done;
static _Atomic uint64_t g_idle_ns, g_idle_dl_ns;
/* end of the last cpu_idle and the time the waker sent its cpu_wake (idle_round wake_after), both um_now_ns: the
   parked-wake check compares these two, not the idle length, which shrinks by however late the vCPU entered cpu_idle */
static _Atomic uint64_t g_idle_end, g_wake_at;
static _Atomic int g_park, g_park_rc;   /* 1 = the next request parks in lock_park, masked, with a line pending */

static void UM_HCALL vcpu_entry(uint32_t cpu, void *arg)
{
	(void)arg;
	um_cpu_shared(cpu)->irq_enabled = 1;
	sigset_t s;
	sigemptyset(&s);
	sigaddset(&s, um_sig_irq());
	/* flood: cannot take the kick while the raises come in */
	pthread_sigmask(SIG_BLOCK, &s, NULL);
	atomic_store(&g_blocked, 1);
	while (!atomic_load(&g_raised))
		;
	pthread_sigmask(SIG_UNBLOCK, &s, NULL);   /* without the limit: NFLOOD nested frames, SIGSEGV here */
	atomic_store(&g_unblocked, 1);
	for (;;) {  /* ping: spin with IRQs enabled, the handler takes what is raised */
		__atomic_signal_fence(__ATOMIC_SEQ_CST);
		const int req = atomic_load(&g_idle_req);
		if (req > atomic_load(&g_idle_done)) {   /* one cpu_idle per request */
			const uint64_t t0 = um_now_ns();
#ifdef UM_HOSTOPS_LOCK_PARK
			if (atomic_load(&g_park)) {
				um_cpu_shared(cpu)->irq_enabled = 0;
				__atomic_thread_fence(__ATOMIC_SEQ_CST);
				um_irq_raise(cpu, 41);
				atomic_store(&g_park_rc, (int)g_ops->lock_park(cpu, t0 + atomic_load(&g_idle_dl_ns)) + 2 * (um_cpu_shared(cpu)->pending != 0));
				um_cpu_shared(cpu)->irq_enabled = 1;
				__atomic_thread_fence(__ATOMIC_SEQ_CST);
				g_ops->irq_poll(cpu);
			} else
#endif
			g_ops->cpu_idle(cpu, t0 + atomic_load(&g_idle_dl_ns));
			const uint64_t t1 = um_now_ns();
			atomic_store(&g_idle_end, t1);
			atomic_store(&g_idle_ns, t1 - t0);
			atomic_store(&g_idle_done, req);
		}
	}
}

static void *raiser(void *a)
{
	unsigned r = (unsigned)(uintptr_t)a, lost = 0;
	for (unsigned k = 0; k < NPING; k++) {
		uint32_t line = r * 8 + k % 8;
		uint64_t bit = 1ull << line, t0 = now_ms();
		um_irq_raise(1, line);
		while (!(atomic_load(&g_seen) & bit))
			if (now_ms() - t0 > 2000) {
				lost++;
				break;
			}
		atomic_fetch_and(&g_seen, ~bit);
	}
	return (void *)(uintptr_t)lost;
}

/* ---- timer_arm wakes the timer thread only for an earlier time ---- */
static _Atomic int g_tstop;
static uint64_t g_tstale;   /* timer fires left over from the previous round */


static void *timer_racer(void *a)   /* arms vCPU 0 (no thread: its timer IRQ goes nowhere) to race the scans */
{
	struct um_hostops *ops = a;
	uint64_t x = 88172645463325252ull;
	while (!atomic_load(&g_tstop)) {
		x ^= x << 13; x ^= x >> 7; x ^= x << 17;
		ops->timer_arm(0, um_now_ns() + x % 3000000u);
	}
	return NULL;
}

/* arm vCPU 1 (first_ns, then final_ns after now; first_ns 0 = only the final one) and wait for its timer line;
   returns the delay after the final deadline in us, or -1 if not within lim_ms. early counts fires well before the
   final deadline (strict) or before both deadlines (not strict: the first one may legitimately fire if this thread
   is preempted between the two arms). */
static long timer_wait(struct um_hostops *ops, uint64_t first_ns, uint64_t final_ns, uint64_t *early, unsigned lim_ms,
		       int strict)
{
	const uint64_t bit = 1ull << UM_IRQ_TIMER, t0 = um_now_ns();
	atomic_fetch_and(&g_seen, ~bit);
	if (first_ns)
		ops->timer_arm(1, t0 + first_ns);
	const uint64_t d = t0 + final_ns, lo = strict || !first_ns || final_ns < first_ns ? d : t0 + first_ns;
	ops->timer_arm(1, d);
	int suspect = 0;
	for (;;) {
		const int fired = (atomic_load(&g_seen) & bit) != 0;
		const uint64_t t = um_now_ns();   /* after the check: t is never earlier than the fire */
		if (fired) {
			if (t + 200000u < lo && !suspect) {
				/* well before (200 us slack for the clock reads): either a fire left over from the last round
				   (raised before this round cleared the line; this round's deadline is still armed and fires
				   later) or a real early fire, which consumed this round's deadline: nothing more comes */
				suspect = 1;
				atomic_fetch_and(&g_seen, ~bit);
				continue;
			}
			if (suspect)
				g_tstale++;
			if (t < d) {
				/* the first deadline fired (preempted between the arms): the final one is still armed and
				   must not fire into the next round. Disarmed before d, it cannot be on its way; after d, give
				   an in-flight raise time to land before the next round clears the line. */
				ops->timer_arm(1, UINT64_MAX);
				if (um_now_ns() >= d) {
					const uint64_t e = um_now_ns() + 50000000u;
					while (um_now_ns() < e)
						;
				}
			}
			return t > d ? (long)((t - d) / 1000u) : 0;
		}
		if (t > d + (uint64_t)lim_ms * 1000000u) {
			if (suspect) {
				if (++*early <= 2)
					um_cpu_irq_dump();   /* what the vCPU and its timer look like after a real early fire */
				return 0;
			}
			return -1;
		}
	}
}

static void timer_phase(struct um_hostops *ops)
{
#if defined(__aarch64__)
	const unsigned rounds = 200, lim = 1000;
#else
	const unsigned rounds = 2000, lim = 200;
#endif
	uint64_t early = 0, x = 2463534242ull;
	long worst = 0;
	unsigned missed = 0;
	/* earlier: a far deadline, then a near one (needs the wake) */
	long w = timer_wait(ops, 10000000000ull, 2000000u, &early, lim, 1);
	CHECK(w >= 0, "near deadline after a far one fired");
	/* later: a near deadline, then a later one (no wake; the thread rescans at the near time) */
	w = timer_wait(ops, 3000000u, 20000000u, &early, lim, 1);
	CHECK(w >= 0, "later re-arm fired");
	CHECK(early == 0, "later re-arm did not fire at the earlier, replaced deadline");
	pthread_t rt;
	pthread_create(&rt, NULL, timer_racer, ops);
	for (unsigned k = 0; k < rounds; k++) {
		x ^= x << 13; x ^= x >> 7; x ^= x << 17;
		const uint64_t a = x % 2000000u, b = (x >> 24) % 2000000u;
		w = timer_wait(ops, k & 1 ? a : 0, b, &early, lim, 0);
		if (w < 0)
			missed++;
		else if (w > worst)
			worst = w;
	}
	atomic_store(&g_tstop, 1);
	pthread_join(rt, NULL);
	CHECK(missed == 0, "timer race: %u of %u deadlines not fired within %u ms", missed, rounds, lim);
	CHECK(early == 0, "timer race: %llu fired before their deadline", (unsigned long long)early);
	um_cpu_stats();
	CHECK(g_tpokes != ~0ull && g_tpokes < g_tarms, "stats: %llu timer wakes for %llu arms", g_tpokes, g_tarms);
	printf("  timer: %u rounds against a racer, worst %ld us late, %llu left-over fires, %llu arms, %llu timer-thread "
	       "wakes\n", rounds, worst, (unsigned long long)g_tstale, g_tarms, g_tpokes);
}

/* ---- kick signals that find the soft mask on are counted (and leave pending for the unmask) ---- */
static void m2_phase(void)
{
	struct um_cpu_shared *c = um_cpu_shared(1);
	um_cpu_stats();
	const unsigned long long m0 = g_masked, s0 = g_sigs;
	c->irq_enabled = 0;
	atomic_store(&g_seen, 0);
	for (unsigned k = 0; k < 20; k++) {
		um_irq_raise(1, 40);
		const uint64_t t = um_now_ns() + 2000000u;
		while (um_now_ns() < t)
			;
	}
	const int left = (__atomic_load_n(&c->pending, __ATOMIC_SEQ_CST) >> 40) & 1;
	um_cpu_stats();
	const unsigned long long m1 = g_masked, s1 = g_sigs;
	c->irq_enabled = 1;
	um_irq_raise(1, 41);   /* stands in for the kernel's unmask poll: takes 40 and 41 */
	const uint64_t lim = um_now_ns() + 2000000000ull;
	while ((atomic_load(&g_seen) & (3ull << 40)) != (3ull << 40) && um_now_ns() < lim)
		;
	CHECK(left && atomic_load(&g_seen) == (3ull << 40), "masked raises left pending, taken after the unmask");
	CHECK(m1 > m0 && m1 - m0 == s1 - s0 && m1 - m0 <= 20, "M2: %llu of %llu signals taken while masked", m1 - m0,
	      s1 - s0);
	printf("  M2: 20 raises while masked: %llu signals, all counted masked\n", s1 - s0);
}

/* ---- cpu_wake ends cpu_idle without an IRQ ---- */
static int idle_round(int req, uint64_t dl_ns, int wake_before, int wake_after, uint64_t *ns)
{
	atomic_store(&g_idle_dl_ns, dl_ns);
	if (wake_before)
		g_ops->cpu_wake(1);   /* the vCPU spins (not in cpu_idle): its next cpu_idle returns at once */
	atomic_store(&g_idle_req, req);
	if (wake_after) {
		const uint64_t t = um_now_ns() + 50000000u;   /* 50 ms: parked in cpu_idle by then */
		while (um_now_ns() < t)
			;
		atomic_store(&g_wake_at, um_now_ns());
		g_ops->cpu_wake(1);
	}
	const uint64_t lim = um_now_ns() + dl_ns + 2000000000ull;
	while (atomic_load(&g_idle_done) < req)
		if (um_now_ns() > lim)
			return -1;
	*ns = atomic_load(&g_idle_ns);
	return 0;
}

static void wake_phase(struct um_hostops *ops)
{
#ifdef UM_HOSTOPS_CPU_WAKE
	CHECK(ops->cpu_wake != NULL, "cpu_wake filled");
	if (!ops->cpu_wake)
		return;
	um_cpu_stats();
	const unsigned long long k0 = g_kicks;
	uint64_t a = 0, b = 0, c = 0;
	/* parked, not returned early: it ended after the waker's cpu_wake (and well before the 3 s deadline). Its length
	   alone is no proof under load: a vCPU that entered cpu_idle late shows less than the waker's 50 ms. */
	const int r1 = idle_round(1, 3000000000ull, 0, 1, &a);
	const uint64_t wk = atomic_load(&g_wake_at), ie = atomic_load(&g_idle_end);
	CHECK(r1 == 0 && ie >= wk && ie - wk < 1000000000u && a < 1000000000u,
	      "cpu_wake ended a parked cpu_idle (3 s deadline) %.3f ms after the wake, idle %.1f ms",
	      ie >= wk ? (double)(ie - wk) / 1e6 : -(double)(wk - ie) / 1e6, (double)a / 1e6);
	CHECK(idle_round(2, 3000000000ull, 1, 0, &b) == 0 && b < 20000000u,
	      "a cpu_wake sent before cpu_idle ended it at once (%.1f ms)", (double)b / 1e6);
	CHECK(idle_round(3, 100000000u, 0, 0, &c) == 0 && c >= 90000000u,
	      "the token was consumed: the next cpu_idle ran to its 100 ms deadline (%.1f ms)", (double)c / 1e6);
	CHECK(um_cpu_shared(1)->pending == 0, "cpu_wake set no pending bit");
	um_cpu_stats();
	CHECK(g_kicks == k0, "cpu_wake sent no signal (%llu kicks before, %llu after)", k0, g_kicks);
	printf("  cpu_wake: parked idle woken after %.1f ms, pre-wake %.3f ms, token idle %.1f ms\n", (double)a / 1e6,
	       (double)b / 1e6, (double)c / 1e6);
#else
	(void)ops;
	(void)idle_round;
#endif
}

/* ---- lock_park ends on its own wake or the deadline, whatever is pending ---- */
static void park_phase(struct um_hostops *ops)
{
#ifdef UM_HOSTOPS_LOCK_PARK
	uint64_t a = 0, b = 0, c = 0, d = 0;
	int req = atomic_load(&g_idle_done);
	CHECK(ops->lock_park != NULL, "lock_park filled");
	if (!ops->lock_park)
		return;
	atomic_store(&g_park, 1);
	CHECK(idle_round(++req, 100000000u, 0, 0, &a) == 0 && a >= 90000000u && atomic_load(&g_park_rc) == 2,
	      "a pending masked line does not end a park: %.1f ms of 100, rc %d", (double)a / 1e6, atomic_load(&g_park_rc));
	ops->cpu_wake(1);
	CHECK(idle_round(++req, 100000000u, 0, 0, &b) == 0 && b >= 90000000u, "a cpu_wake token does not end a park (%.1f ms)", (double)b / 1e6);
	ops->lock_park(1, 0);
	CHECK(idle_round(++req, 3000000000ull, 0, 0, &c) == 0 && c < 20000000u && (atomic_load(&g_park_rc) & 1),
	      "a wake sent before the park ended it at once (%.1f ms)", (double)c / 1e6);
	atomic_store(&g_idle_dl_ns, 3000000000ull);
	atomic_store(&g_idle_req, ++req);
	usleep(50000);
	ops->lock_park(1, 0);
	const uint64_t lim = um_now_ns() + 4000000000ull;
	while (atomic_load(&g_idle_done) < req && um_now_ns() < lim)
		;
	d = atomic_load(&g_idle_ns);
	CHECK(atomic_load(&g_idle_done) == req && d < 1000000000u && (atomic_load(&g_park_rc) & 1), "a wake ended a park after %.1f ms", (double)d / 1e6);
	CHECK(ops->lock_park(0, um_now_ns() + 1000000) == 0, "not the caller's vCPU: refused");
	atomic_store(&g_park, 0);
	CHECK(idle_round(++req, 100000000u, 0, 0, &a) == 0 && a < 20000000u, "the cpu_wake token was still there for cpu_idle (%.1f ms)", (double)a / 1e6);
	printf("  lock_park: checks done\n");
#else
	(void)ops;
#endif
}

/* ---- which kfault entry runs, and what comes back ---- */
static int g_kf_old, g_kf_new, g_kf_mode, g_kf_rest_zero;
static uint64_t g_kf_pc_seen, g_kf_g0_seen;
static int UM_HCALL kf_old(uint32_t cpu, uint64_t addr, uint32_t access, uint64_t pc)
{
	(void)cpu; (void)addr; (void)access;
	g_kf_old++;
	g_kf_pc_seen = pc;
	return 0;
}
#ifdef UM_HOSTOPS_KFAULT_REGS
static int UM_HCALL kf_new(uint32_t cpu, uint64_t addr, uint32_t access, struct um_uregs *r)
{
	(void)cpu; (void)addr; (void)access;
	g_kf_new++;
	g_kf_pc_seen = KF_PC(r);
	g_kf_g0_seen = KF_G0(r);
	g_kf_rest_zero = r->flags == 0;
	KF_G0(r) = 0x5151;         /* a completed load */
	KF_PC(r) += 4;             /* past the instruction */
	if (g_kf_mode == 2)
		KF_SP(r) += 16;        /* not resumable */
	return g_kf_mode == 1;     /* 1 = fatal */
}
#endif

static void kf_phase(struct um_hostops *ops)
{
	uint64_t save[3] = { 0x7000, 0x11, 0x9000 };
	ops->set_kfault_entry(kf_old);
	um_kfault_dispatch(0xa000, UM_PROT_READ, 0x7000, save);
	CHECK(g_kf_old == 1 && g_kf_new == 0 && g_kf_pc_seen == 0x7000, "old entry only: old %d new %d pc 0x%llx", g_kf_old,
	      g_kf_new, (unsigned long long)g_kf_pc_seen);
	CHECK(save[0] == 0x7000 && save[1] == 0x11, "old entry: frame untouched");
#ifdef UM_HOSTOPS_KFAULT_REGS
	CHECK(ops->set_kfault_entry_regs != NULL, "set_kfault_entry_regs filled");
	if (!ops->set_kfault_entry_regs)
		return;
	ops->set_kfault_entry_regs(kf_new);
	g_kf_mode = 0;
	um_kfault_dispatch(0xa000, UM_PROT_READ, 0x7000, save);
	CHECK(g_kf_old == 1 && g_kf_new == 1, "both registered: only the new entry runs (old %d new %d)", g_kf_old, g_kf_new);
	CHECK(g_kf_pc_seen == 0x7000 && g_kf_g0_seen == 0x11 && g_kf_rest_zero, "new entry sees the frame's registers");
	CHECK(save[0] == 0x7004 && save[1] == 0x5151, "return 0: registers written back (pc 0x%llx g0 0x%llx)",
	      (unsigned long long)save[0], (unsigned long long)save[1]);
	g_kf_mode = 1;
	save[0] = 0x7000; save[1] = 0x11;
	um_kfault_dispatch(0xa000, UM_PROT_READ, 0x7000, save);
	CHECK(g_kf_new == 2 && save[0] == 0x7000 && save[1] == 0x11, "nonzero: nothing written back");
	g_kf_mode = 2;
	um_kfault_dispatch(0xa000, UM_PROT_READ, 0x7000, save);
	CHECK(g_kf_new == 3 && save[0] == 0x7000 && save[1] == 0x11 && save[2] == 0x9000,
	      "a change the frame cannot resume: refused, nothing written back");
	CHECK(g_kf_old == 1, "the old entry never ran once the new one was registered");
#else
	printf("  kfault: header without set_kfault_entry_regs: the old path only\n");
#endif
}

static int child(void)
{
	struct um_hostops ops;
	memset(&ops, 0, sizeof(ops));
	if (um_cpus_init(2, 0))
		return 100;
	um_cpu_fill_ops(&ops);
	g_ops = &ops;
	if (ops.cpu_start(1, vcpu_entry, NULL))
		return 101;
	while (!atomic_load(&g_blocked))
		;
	for (unsigned k = 0; k < NFLOOD; k++)
		um_irq_raise(1, k % 64);
	atomic_store(&g_raised, 1);
	uint64_t t0 = now_ms();
	while ((atomic_load(&g_seen) != ~0ull || !atomic_load(&g_unblocked)) && now_ms() - t0 < 2000)
		;
	CHECK(atomic_load(&g_unblocked), "the vCPU took its kick after the flood");
	CHECK(atomic_load(&g_seen) == ~0ull, "every line raised during the flood was seen (seen 0x%llx)",
	      (unsigned long long)atomic_load(&g_seen));
	uint64_t runs = atomic_load(&g_runs);
	CHECK(runs >= 1 && runs <= 2, "the flood of %u raises ran the handler %llu times (at most 2)", NFLOOD,
	      (unsigned long long)runs);
	um_cpu_stats();
	CHECK(g_coalesced != ~0ull && g_coalesced >= NFLOOD - 1, "stats: %llu of %u raises coalesced, %llu kicks sent",
	      g_coalesced, NFLOOD, g_kicks);
	atomic_store(&g_seen, 0);
	pthread_t th[NRAISERS];
	for (unsigned r = 0; r < NRAISERS; r++)
		pthread_create(&th[r], NULL, raiser, (void *)(uintptr_t)r);
	unsigned long lost = 0;
	for (unsigned r = 0; r < NRAISERS; r++) {
		void *v;
		pthread_join(th[r], &v);
		lost += (unsigned long)(uintptr_t)v;
	}
	CHECK(lost == 0, "no lost wakeup: %u raisers x %u raises, %lu not seen within 2 s", NRAISERS, NPING, lost);
	um_cpu_stats();
	printf("  ping: %u raises, handler runs %llu, kicks sent %llu, coalesced %llu\n", NRAISERS * NPING,
	       (unsigned long long)atomic_load(&g_runs), g_kicks, g_coalesced);
	timer_phase(&ops);
	m2_phase();
	wake_phase(&ops);
	park_phase(&ops);
	kf_phase(&ops);
	printf("  flood child: %d checks, %d failures\n", g_checks, g_fail);
	fflush(stdout);
	return g_fail;
}

int main(void)
{
	fflush(stdout);
	pid_t p = fork();
	if (p == 0)
		_exit(child());
	int st = 0;
	waitpid(p, &st, 0);
	CHECK(WIFEXITED(st), "the flood child was killed by signal %d (kicks nested on the altstack)",
	      WIFSIGNALED(st) ? WTERMSIG(st) : 0);
	int cf = WIFEXITED(st) ? WEXITSTATUS(st) : 0;
	CHECK(cf == 0, "child checks: %d failed", cf);
	printf("test-irq: %d checks, %d failures\n", g_checks, g_fail);
	return g_fail != 0;
}
