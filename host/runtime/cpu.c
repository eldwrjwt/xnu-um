/*
 * xnu-um host runtime: vCPU threads, soft interrupts, per-vCPU deadline timers, idle.
 *
 * Soft-IRQ model (implements the contract in include/um/hostops.h, details in host/README.md):
 *  - um_cpu_shared[cpu].pending gets a bit per raised line (atomic OR), then the vCPU thread is woken:
 *    futex wake if it sits in cpu_idle(), else tgkill(UM_SIG_IRQ).
 *  - The UM_SIG_IRQ handler runs on the vCPU's sigaltstack. It delivers only if
 *    irq_enabled != 0 AND the interrupted PC is not host (ELF) code. Delivery = rewrite the signal
 *    context so that, after sigreturn, the interrupted kernel thread "calls" the arch trampoline on its
 *    own stack (red zone skipped). The trampoline saves every register, calls um_irq_dispatch()
 *    (irq_enabled=0, in_irq=1, irq_entry(cpu, lines) until pending is empty) and resumes the exact
 *    interrupted state. irq_entry therefore runs in normal (non-signal) context and may context-switch.
 *  - If the interrupted PC is host code (the kernel is inside a hostops call) the IRQ stays pending and a
 *    retry kick is scheduled 1 ms later. The kernel should also check pending after hostops calls that
 *    ran with interrupts enabled.
 *  - Every raise also calls the kick hook (SKAS: um_skas_kick_cpu, so a vCPU blocked in uthread_run
 *    returns UM_UEV_INTERRUPT), as host/skas/README.md requires.
 *  - Preemption (hostops v2, P-M2): if irq_entry returns 1 on the trampoline path, x86_64 leaves the
 *    trampoline into the registered preempt trampoline exactly as if the interrupted instruction had
 *    been "call fn" ([rsp] = interrupted rip, rsp = interrupted rsp - 8, every other register as
 *    interrupted). arm64 cannot return to an arbitrary pc without a scratch register, so there the host
 *    calls fn() as a plain function from the IRQ return path (interrupted state saved by the host,
 *    restored after fn returns). From irq_poll the return value is ignored (the kernel is at a
 *    synchronous point and handles preemption itself).
 *  - irq_enabled == 0: just pending; the kernel drains with irq_poll() when it unmasks.
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#define _GNU_SOURCE
#include "runtime_int.h"
#include "../loader/loader.h"
#include <errno.h>
#include <fcntl.h>
#include <linux/futex.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#define RETRY_NS 1000000ull
#define ALTSTACK_SIZE (128 * 1024)

struct vcpu {
	_Atomic int started;
	_Atomic int tid;
	_Atomic uint32_t wake_seq;
	_Atomic int idle;
	_Atomic uint64_t deadline;   /* timer_arm, UINT64_MAX = none */
	_Atomic uint64_t retry_at;   /* deferred-IRQ retry, 0 = none */
	_Atomic int kicked;          /* a UM_SIG_IRQ is on its way (P-IRQ1: at most one queued per vCPU) */
	pthread_t th;
	void (*entry)(uint32_t, void *);
	void *arg;
	uint64_t irqs, deferred, preempts, kfaults; /* statistics */
	_Atomic uint64_t kicks, coalesced;          /* signals sent / raises that found one on its way */
	uint64_t sigs, masked;     /* P-PVL M2: kick signals taken / taken with pending set but the soft mask on */
	_Atomic uint32_t park;     /* P-PVL H2: 0 = running, 1 = wake not consumed yet, 2 = asleep in lock_park */
	_Atomic int wake_tok;      /* P-PVL H1: a cpu_wake not consumed by cpu_idle yet */
	_Atomic uint64_t wakes, wakes_idle;         /* cpu_wake calls / those that found the vCPU in cpu_idle */
	uint64_t hp_ns;                             /* P-PERF24 R2: this vCPU's current halt-poll window */
	uint64_t hp_idles, hp_hits, hp_grow, hp_shrink, hp_spin_ns;   /* P-PERF24 R2 statistics (owner thread only) */
	_Atomic int in_handler;                     /* dump: irq_signal running on this vCPU */
};

static struct vcpu g_vcpu[UM_MAX_CPUS];
static struct um_cpu_shared *g_shared;
static uint32_t g_ncpus;
static uint64_t g_vcpu_stack = 8u << 20;
static int (*_Atomic g_irq_entry)(uint32_t, uint64_t);
void (*_Atomic um_preempt_fn)(void); /* read by x86_64/irq.S */
static void (*_Atomic g_kick_hook)(uint32_t);
static _Atomic uint32_t g_tseq;
/* P-IDLE1: the time the timer thread sleeps until; UINT64_MAX while it scans the deadlines (and before its first scan)
   and when it sleeps with none, so any deadline stored then wakes it. timer_poke wakes it only for an earlier time. */
static _Atomic uint64_t g_tnext = UINT64_MAX;
static _Atomic uint64_t g_tarms, g_tpokes;
static void futex_wake_all(_Atomic uint32_t *a);
static inline void timer_poke(uint64_t at)
{
	if (at < atomic_load(&g_tnext)) {  /* seq_cst: pairs with the scan in timer_thread */
		atomic_fetch_add_explicit(&g_tpokes, 1, memory_order_relaxed);
		futex_wake_all(&g_tseq);
	}
}
static __thread uint32_t t_cpu = UINT32_MAX;
/* P-PERF24 R2: XNU_UM_CPU_HALTPOLL_NS = the most a vCPU spins in cpu_idle before its futex sleep (0 = off, default).
   The window adapts per vCPU the KVM way: it grows (10 us, then x2, up to the cap) after a sleep that ended within the
   cap, and halves after a sleep longer than the cap; a wake seen while spinning keeps it. */
static uint64_t g_hp_max;
#define HP_START_NS 10000ull
static inline void cpu_relax(void)
{
#if defined(__x86_64__)
	__builtin_ia32_pause();
#elif defined(__aarch64__)
	__asm__ volatile("yield" ::: "memory");
#endif
}
static int g_sig_irq, g_sig_iret;

int um_sig_irq(void) { return g_sig_irq; }
int um_sig_iret(void) { return g_sig_iret; }
uint32_t um_ncpus(void) { return g_ncpus; }
uint32_t um_cpu_self(void) { return t_cpu; }
struct um_cpu_shared *um_cpus_array(void) { return g_shared; }
struct um_cpu_shared *um_cpu_shared(uint32_t cpu) { return cpu < g_ncpus ? &g_shared[cpu] : NULL; }
int um_cpu_tid(uint32_t cpu) { return cpu < g_ncpus ? atomic_load(&g_vcpu[cpu].tid) : 0; }
void um_cpu_set_kick_hook(void (*hook)(uint32_t)) { atomic_store(&g_kick_hook, hook); }

uint64_t um_now_ns(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static long futex(_Atomic uint32_t *a, int op, uint32_t v, const struct timespec *ts)
{
	return syscall(SYS_futex, (uint32_t *)a, op, v, ts, NULL, 0);
}

static void futex_wake_all(_Atomic uint32_t *a)
{
	atomic_fetch_add(a, 1);
	futex(a, FUTEX_WAKE_PRIVATE, INT32_MAX, NULL);
}

/* wait while *a == v, up to deadline (absolute now_ns), UINT64_MAX = forever */
static void futex_wait_until(_Atomic uint32_t *a, uint32_t v, uint64_t deadline)
{
	struct timespec ts, *tp = NULL;
	if (deadline != UINT64_MAX) {
		uint64_t now = um_now_ns();
		if (deadline <= now)
			return;
		uint64_t d = deadline - now;
		ts.tv_sec = (time_t)(d / 1000000000ull);
		ts.tv_nsec = (long)(d % 1000000000ull);
		tp = &ts;
	}
	futex(a, FUTEX_WAIT_PRIVATE, v, tp);
}

static int tgkill_(int tid, int sig) { return (int)syscall(SYS_tgkill, getpid(), tid, sig); }

/* P-IRQ1: UM_SIG_IRQ is a realtime signal, so every tgkill queues one more instance. A vCPU thread that the host
   does not schedule for a while (busy host) then gets all of them at once, each frame (3.3 KiB with xsave) nested on
   the last; 39-40 of them filled the 128 KiB altstack and the kernel killed the process with a silent SIGSEGV
   (sa-p8 core: two vCPU threads at irq_signal entry, rsp 0x578 above the altstack base). So at most one signal is
   on its way per vCPU: the raise sets pending first, then sends only if kicked was 0; the handler clears kicked
   before it reads pending (all seq_cst), so a raise either finds the handler's clear and sends, or its pending bit
   is seen by that handler. The handler also runs without SA_NODEFER (vcpu_init). */
static void wake_cpu(uint32_t cpu)
{
	struct vcpu *v = &g_vcpu[cpu];
	/* P-IDLE1: the futex only for a vCPU in cpu_idle (a running one has no waiter: that was one wasted syscall per
	   raise). pending was stored seq_cst before this load; cpu_idle stores idle before it reads pending, so a vCPU
	   that sets idle after this load sees the bit and does not sleep. */
	int idle = atomic_load(&v->idle);
	if (idle == 2) {
		/* P-PERF24 R2: spinning in cpu_idle: it sees the pending bit without a futex wake */
	} else if (idle) {
		futex_wake_all(&v->wake_seq);
	} else {
		int tid = atomic_load(&v->tid);
		if (!tid)
			return;
		if (atomic_exchange(&v->kicked, 1)) {
			atomic_fetch_add_explicit(&v->coalesced, 1, memory_order_relaxed);
			return;
		}
		atomic_fetch_add_explicit(&v->kicks, 1, memory_order_relaxed);
		if (tgkill_(tid, g_sig_irq) && errno != EAGAIN)
			atomic_store(&v->kicked, 0);  /* not sent (EAGAIN: the queue is full, so one is on its way) */
	}
}

void um_irq_raise(uint32_t cpu, uint32_t line)
{
	if (cpu >= g_ncpus || line > 63)
		return;
	__atomic_fetch_or(&g_shared[cpu].pending, 1ull << line, __ATOMIC_SEQ_CST);
	wake_cpu(cpu);
	void (*hook)(uint32_t) = atomic_load(&g_kick_hook);
	if (hook)
		hook(cpu); /* async-signal-safe by contract (um_skas_kick_cpu) */
}

/* ---------------- interrupt delivery ---------------- */

/* returns the OR of irq_entry results (1 = kernel asks for preemption) */
static int drain(uint32_t cpu)
{
	int (*entry)(uint32_t, uint64_t) = atomic_load(&g_irq_entry);
	struct um_cpu_shared *c = &g_shared[cpu];
	uint64_t lines;
	int rc = 0;
	while ((lines = __atomic_exchange_n(&c->pending, 0, __ATOMIC_SEQ_CST)) != 0) {
		g_vcpu[cpu].irqs++;
		if (entry)
			rc |= entry(cpu, lines) == 1;
		/* irq_entry may have switched kernel threads and come back on another host thread */
		cpu = t_cpu;
		c = &g_shared[cpu];
	}
	return rc;
}

/* trampoline target: we are on the interrupted kernel thread's stack, interrupts were enabled.
   Returns 1 if the trampoline must leave through um_preempt_fn (x86_64). */
int um_irq_dispatch(void)
{
	uint32_t cpu = t_cpu;
	struct um_cpu_shared *c = &g_shared[cpu];
	int preempt = 0;
	c->irq_enabled = 0;
	for (;;) {
		c->in_irq = 1;
		preempt |= drain(cpu);
		/* irq_entry may have switched kernel threads and come back on another host thread */
		cpu = t_cpu;
		c = &g_shared[cpu];
		c->in_irq = 0;
		c->irq_enabled = 1;
		__atomic_thread_fence(__ATOMIC_SEQ_CST);
		if (!c->pending)
			break;
		c->irq_enabled = 0;
	}
	void (*fn)(void) = atomic_load(&um_preempt_fn);
	if (!preempt || !fn)
		return 0;
	g_vcpu[t_cpu].preempts++;
#if defined(__x86_64__)
	return 1;
#else
	fn(); /* soft IRQs enabled, on the interrupted kernel stack; the trampoline restores everything after */
	return 0;
#endif
}

static void irq_signal(int sig, siginfo_t *si, void *uc)
{
	(void)sig; (void)si;
	int saved = errno;
	uint32_t cpu = t_cpu;
	if (cpu >= g_ncpus)
		goto out;
	atomic_store(&g_vcpu[cpu].in_handler, 1);
	atomic_store(&g_vcpu[cpu].kicked, 0);  /* P-IRQ1: before pending is read (see wake_cpu) */
	atomic_thread_fence(memory_order_seq_cst);
	struct um_cpu_shared *c = &g_shared[cpu];
	g_vcpu[cpu].sigs++;
	if (!c->pending || !c->irq_enabled) {
		if (c->pending)
			g_vcpu[cpu].masked++;  /* P-PVL M2: the kernel is at splsched (or in an IRQ): hold-time inflation */
		goto out;
	}
	if (um_addr_is_host_text(um_arch_uc_pc(uc))) {
		/* inside a hostops call (or the runtime itself): leave pending (um_irq_raise already ran the
		   kick hook, so SKAS interrupts its tracee) and retry later */
		g_vcpu[cpu].deferred++;
		if (!atomic_load(&g_vcpu[cpu].idle)) {
			const uint64_t at = um_now_ns() + RETRY_NS;
			atomic_store(&g_vcpu[cpu].retry_at, at);
			timer_poke(at);
		}
		goto out;
	}
	um_arch_redirect_irq(uc);
out:
	if (cpu < g_ncpus)
		atomic_store(&g_vcpu[cpu].in_handler, 0);
	errno = saved;
}

/* ---------------- P-M6: kernel page-fault upcall ---------------- */

static int (*_Atomic g_kfault)(uint32_t, uint64_t, uint32_t, uint64_t);
/* set when kfault returned nonzero: the retried instruction faults again and takes the crash dump */
static __thread uint64_t t_kf_fatal_pc, t_kf_fatal_addr;

static void op_set_kfault_entry(int (*fn)(uint32_t, uint64_t, uint32_t, uint64_t))
{
	atomic_store(&g_kfault, (int (*)(uint32_t, uint64_t, uint32_t, uint64_t))(uintptr_t)um_pac_strip((uint64_t)(uintptr_t)fn));
}

/* fault handler (signal context, sigaltstack). Conditions (hostops.h, P-M6): vCPU thread, kfault set,
   interrupted pc is kernel code (a loaded image or kernel VA, never host text), fault address is kernel VA. */
int um_kfault_try(int sig, void *vsi, void *uc)
{
	siginfo_t *si = vsi;
	if (sig != SIGSEGV && sig != SIGBUS)
		return 0;
	if (!atomic_load(&g_kfault) || t_cpu >= g_ncpus)
		return 0;
	uint64_t pc = um_arch_uc_pc(uc), addr = (uint64_t)(uintptr_t)si->si_addr;
	if (um_addr_is_host_text(pc) || !um_kva_is_kernel(addr))
		return 0;
	if (!um_image_for_addr(pc) && !um_kva_is_kernel(pc))
		return 0;
	if (t_kf_fatal_pc == pc && t_kf_fatal_addr == addr) {
		t_kf_fatal_pc = t_kf_fatal_addr = 0;
		static const char m[] = "xnu-um: kfault returned nonzero (unresolved kernel page fault)\n";
		write(2, m, sizeof(m) - 1);
		return 0;
	}
	if (um_arch_redirect_kfault(uc, addr, um_arch_fault_access(uc, si), pc))
		return 0; /* interrupted stack not writable: crash dump */
	g_vcpu[t_cpu].kfaults++;
	return 1;
}

/* trampoline target, on the interrupted kernel stack in normal context; irq_enabled untouched */
int um_kfault_dispatch(uint64_t addr, uint32_t access, uint64_t pc)
{
	int (*fn)(uint32_t, uint64_t, uint32_t, uint64_t) = atomic_load(&g_kfault);
	int rc = fn ? fn(t_cpu, addr, access, pc) : -1;
	/* fn may have switched kernel threads: t_ variables are those of the host thread that resumes */
	if (rc) {
		t_kf_fatal_pc = pc;
		t_kf_fatal_addr = addr;
	}
	return 0;
}

/* ---------------- P-M9: kernel-mode exception upcall (v5) ---------------- */

static int (*_Atomic g_ktrap)(uint32_t, uint32_t, void *);
static __thread uint64_t t_kt_fatal_pc; /* ktrap returned nonzero for this pc: next trap there takes the crash path */

static void op_set_ktrap_entry(int (*fn)(uint32_t, uint32_t, void *))
{
	atomic_store(&g_ktrap, (int (*)(uint32_t, uint32_t, void *))(uintptr_t)um_pac_strip((uint64_t)(uintptr_t)fn));
}

/* fault handler (signal context). Same conditions as kfault: vCPU thread, ktrap set, pc is kernel code. */
int um_ktrap_try(int sig, void *vsi, void *uc)
{
	siginfo_t *si = vsi;
	uint32_t trapno;
	if (sig == SIGILL) trapno = 6;                                            /* #UD: ud2, ud1 */
	else if (sig == SIGTRAP && (si->si_code == SI_KERNEL || si->si_code == TRAP_BRKPT)) trapno = 3; /* #BP: int3 */
	else if (sig == SIGFPE) trapno = 0;                                       /* #DE */
	else return 0;
	if (!atomic_load(&g_ktrap) || t_cpu >= g_ncpus)
		return 0;
	uint64_t pc = um_arch_uc_pc(uc);
	if (um_addr_is_host_text(pc) || (!um_image_for_addr(pc) && !um_kva_is_kernel(pc)))
		return 0;
	if (t_kt_fatal_pc == pc) {
		t_kt_fatal_pc = 0;
		static const char m[] = "xnu-um: ktrap returned nonzero (unhandled kernel exception)\n";
		write(2, m, sizeof(m) - 1);
		return 0;
	}
	return um_arch_redirect_ktrap(uc, trapno) == 0;
}

/* trampoline target, on the interrupted kernel stack in normal context. save = the SAVE_ALL frame
   (x86_64: r15..rax at 0..112, rflags 120, return rip 128; interrupted rsp = save + 288). */
void um_ktrap_dispatch(uint32_t trapno, uint64_t *save)
{
	/* no host allocation here: this runs on a small kernel stack. ktrap may not block, so one per-thread
	   register file suffices; a trap inside ktrap itself takes the crash path. */
	static __thread struct um_uregs t_kt_regs;
	static __thread int t_kt_busy;
	int (*fn)(uint32_t, uint32_t, void *) = atomic_load(&g_ktrap);
	if (!fn || t_kt_busy) {
		t_kt_fatal_pc = um_arch_ktrap_pc(save, trapno);
		um_arch_ktrap_refault(save, trapno);
		return;
	}
	t_kt_busy = 1;
	struct um_uregs *r = &t_kt_regs;
	memset(r, 0, sizeof(*r));
	um_arch_ktrap_to_uregs(save, r);
	int rc = fn(t_cpu, trapno, r);
	if (rc == 0) {
		um_arch_ktrap_from_uregs(save, r);
	} else {
		t_kt_fatal_pc = um_arch_ktrap_pc(save, trapno);
		um_arch_ktrap_refault(save, trapno);
	}
	t_kt_busy = 0;
}

static void iret_signal(int sig, siginfo_t *si, void *uc)
{
	(void)sig; (void)si;
	if (um_arch_iret(uc) != 0) {
		static const char m[] = "xnu-um: bad IRQ return frame\n";
		write(2, m, sizeof(m) - 1);
		_exit(134);
	}
}

/* ---------------- timer thread ---------------- */

/* P-TS1 (prom24, off by default): Linux timer slack of the timer thread and the vCPU threads, in ns. Linux gives
   every thread 50 us, so each timed futex wait (the timer thread's sleep to the next guest deadline, a vCPU's
   timed idle) may end up to 50 us late. --skas tslack=<ns> (run-macos SKAS_OPTS tslack=1000) sets it with
   PR_SET_TIMERSLACK on these threads only: each thread's own setting, nothing host-wide, other threads (stubs,
   backends) keep the default. XNU's own timer coalescing is not touched. 0 = unchanged.
   The skas module parses the option (um_cpu_set_timerslack, at module install): that is after the timer thread
   started (it applies the value at its next loop, woken here) and before any vCPU thread starts. */
static _Atomic unsigned long g_tslack_ns;

static void tslack_apply(void)
{
	unsigned long n = atomic_load(&g_tslack_ns);
	if (n)
		prctl(PR_SET_TIMERSLACK, n, 0, 0, 0);
}

void um_cpu_set_timerslack(unsigned long ns)
{
	atomic_store(&g_tslack_ns, ns);
	futex_wake_all(&g_tseq);                      /* the timer thread re-reads its state */
}

static void *timer_thread(void *a)
{
	(void)a;
	unsigned long ts_done = 0;
	for (;;) {
		unsigned long ts = atomic_load(&g_tslack_ns);
		if (ts != ts_done) {
			tslack_apply();
			ts_done = ts;
		}
		uint32_t seq = atomic_load(&g_tseq);
		atomic_store(&g_tnext, UINT64_MAX);  /* P-IDLE1: before the deadlines are read */
		uint64_t now = um_now_ns(), next = UINT64_MAX;
		for (uint32_t i = 0; i < g_ncpus; i++) {
			struct vcpu *v = &g_vcpu[i];
			uint64_t d = atomic_load(&v->deadline);
			if (d != UINT64_MAX) {
				if (d <= now) {
					if (atomic_compare_exchange_strong(&v->deadline, &d, UINT64_MAX))
						um_irq_raise(i, UM_IRQ_TIMER);
				} else if (d < next) {
					next = d;
				}
			}
			uint64_t r = atomic_load(&v->retry_at);
			if (r) {
				if (r <= now) {
					atomic_store(&v->retry_at, 0);
					if (g_shared[i].pending)
						wake_cpu(i);
				} else if (r < next) {
					next = r;
				}
			}
		}
		atomic_store(&g_tnext, next);
		futex_wait_until(&g_tseq, seq, next);
	}
	return NULL;
}

/* XNU_UM_TRACE_TIMER=N: log the first N timer_arm / cpu_idle calls (deadline relative to now) */
static _Atomic long g_ttrace = -1;

static void ttrace(const char *what, uint32_t cpu, uint64_t deadline)
{
	long n = atomic_load(&g_ttrace);
	if (n < 0) {
		const char *e = getenv("XNU_UM_TRACE_TIMER");
		n = e ? atol(e) : 0;
		atomic_store(&g_ttrace, n);
	}
	if (n == 0 || atomic_fetch_sub(&g_ttrace, 1) <= 0)
		return;
	char buf[128];
	uint64_t now = um_now_ns();
	int k;
	if (deadline == UINT64_MAX)
		k = snprintf(buf, sizeof(buf), "xnu-um: trace %s cpu %u deadline none (now %llu ns)\n", what, cpu,
		             (unsigned long long)now);
	else
		k = snprintf(buf, sizeof(buf), "xnu-um: trace %s cpu %u deadline now%+lld ns (now %llu ns)\n", what, cpu,
		             (long long)(deadline - now), (unsigned long long)now);
	write(2, buf, (size_t)k);
}

static void op_timer_arm(uint32_t cpu, uint64_t deadline)
{
	ttrace("timer_arm", cpu, deadline);
	if (cpu >= g_ncpus)
		return;
	atomic_fetch_add_explicit(&g_tarms, 1, memory_order_relaxed);
	/* P-IDLE1: a later or equal deadline needs no wake: the timer thread rescans at its planned time anyway */
	if (atomic_exchange(&g_vcpu[cpu].deadline, deadline) != deadline)
		timer_poke(deadline);
}

/* ---------------- vCPU threads ---------------- */

static void vcpu_thread_setup(uint32_t cpu)
{
	t_cpu = cpu;
	tslack_apply();
	/* XNU_UM_PIN_VCPUS=1 (implied by XNU_UM_SKAS_COLOC=1): vCPU n runs on the n-th CPU this process may use (modulo
	   their number), for the SKAS co-located handoff, where the stub threads follow their vCPU thread's CPU */
	const char *pv = getenv("XNU_UM_PIN_VCPUS"), *cv = getenv("XNU_UM_SKAS_COLOC");
	if ((pv && atoi(pv) > 0) || (cv && atoi(cv) > 0)) {
		/* the set this process may use, read once: later vCPU threads are started by a pinned one */
		static cpu_set_t all;
		static _Atomic int have;
		cpu_set_t one;
		if (!atomic_load(&have) && sched_getaffinity(0, sizeof(all), &all) == 0)
			atomic_store(&have, 1);
		if (atomic_load(&have) && CPU_COUNT(&all) > 0) {
			int k = (int)(cpu % (uint32_t)CPU_COUNT(&all)), c = -1;
			for (int i = 0; i < CPU_SETSIZE && k >= 0; i++)
				if (CPU_ISSET(i, &all) && k-- == 0)
					c = i;
			CPU_ZERO(&one);
			CPU_SET(c, &one);
			if (c >= 0 && sched_setaffinity(0, sizeof(one), &one) == 0)
				fprintf(stderr, "xnu-um: vCPU %u pinned to host CPU %d\n", cpu, c);
		}
	}
	atomic_store(&g_vcpu[cpu].tid, (int)syscall(SYS_gettid));
	stack_t ss;
	ss.ss_sp = mmap(NULL, ALTSTACK_SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	ss.ss_size = ALTSTACK_SIZE;
	ss.ss_flags = 0;
	if (ss.ss_sp == MAP_FAILED || sigaltstack(&ss, NULL))
		um_host_abort("sigaltstack failed");
	um_hstack_thread_init(); /* hostops run on this, not on the 16 KiB kernel stacks (hstack.c) */
	sigset_t s;
	sigemptyset(&s);
	sigaddset(&s, g_sig_irq);
	sigaddset(&s, g_sig_iret);
	pthread_sigmask(SIG_UNBLOCK, &s, NULL);
}

static void *vcpu_main(void *a)
{
	uint32_t cpu = (uint32_t)(uintptr_t)a;
	vcpu_thread_setup(cpu);
	g_vcpu[cpu].entry(cpu, g_vcpu[cpu].arg);
	char m[96];
	snprintf(m, sizeof(m), "vCPU %u: cpu entry returned", cpu);
	um_host_abort(m);
}

static int start_thread(uint32_t cpu, void (*entry)(uint32_t, void *), void *arg)
{
	struct vcpu *v = &g_vcpu[cpu];
	int exp = 0;
	if (!atomic_compare_exchange_strong(&v->started, &exp, 1))
		return -16; /* EBUSY */
	v->entry = entry;
	v->arg = arg;
	pthread_attr_t at;
	pthread_attr_init(&at);
	pthread_attr_setstacksize(&at, g_vcpu_stack);
	char name[16];
	int r = pthread_create(&v->th, &at, vcpu_main, (void *)(uintptr_t)cpu);
	pthread_attr_destroy(&at);
	if (r) {
		atomic_store(&v->started, 0);
		return -(int64_t)um_errno_linux_to_darwin(r);
	}
	snprintf(name, sizeof(name), "vcpu%u", cpu);
	pthread_setname_np(v->th, name);
	return 0;
}

static int64_t op_cpu_start(uint32_t cpu, void (*entry)(uint32_t, void *), void *arg)
{
	if (cpu == 0 || cpu >= g_ncpus || !entry)
		return -UM_DARWIN_EINVAL;
	/* arm64e kernels pass IA-signed function pointers; host code is built without PAC */
	entry = (void (*)(uint32_t, void *))(uintptr_t)um_pac_strip((uint64_t)(uintptr_t)entry);
	return start_thread(cpu, entry, arg);
}

void um_run_boot_cpu(void (*fn)(uint32_t, void *), void *arg)
{
	if (start_thread(0, fn, arg))
		um_host_abort("cannot start vCPU 0");
	for (;;)
		pause();
}

static uint32_t op_cpu_self(void) { return t_cpu; }

static void op_cpu_kick(uint32_t cpu, uint32_t line) { um_irq_raise(cpu, line); }

static void op_cpu_idle(uint32_t cpu, uint64_t deadline)
{
	if (cpu >= g_ncpus || cpu != t_cpu)
		return;
	ttrace("cpu_idle", cpu, deadline);
	struct vcpu *v = &g_vcpu[cpu];
	if (g_hp_max) {
		/* P-PERF24 R2: idle 2 = spinning. A raise or cpu_wake that loads 2 skips the futex wake: it stored its
		   pending bit or token (seq_cst) before that load, and the store of idle 1 below comes after it, so the
		   checks after that store see the bit or token. */
		atomic_store(&v->idle, 2);
		const uint64_t t0 = um_now_ns();
		v->hp_idles++;
		if (v->hp_ns) {
			const uint64_t end = t0 + v->hp_ns < deadline ? t0 + v->hp_ns : deadline;
			uint64_t t = t0;
			while (!atomic_load_explicit(&v->wake_tok, memory_order_relaxed) &&
			       !__atomic_load_n(&g_shared[cpu].pending, __ATOMIC_RELAXED) && t < end) {
				cpu_relax();
				t = um_now_ns();
			}
			v->hp_spin_ns += t - t0;
			if (t < end || atomic_load(&v->wake_tok) || g_shared[cpu].pending)
				v->hp_hits++;
		}
		atomic_store(&v->idle, 1);
		int slept = 0;
		for (;;) {
			uint32_t seq = atomic_load(&v->wake_seq);
			if (atomic_exchange(&v->wake_tok, 0) || g_shared[cpu].pending || um_now_ns() >= deadline)
				break;
			slept = 1;
			futex_wait_until(&v->wake_seq, seq, deadline);
		}
		atomic_store(&v->idle, 0);
		if (slept) {
			const uint64_t blk = um_now_ns() - t0;
			if (blk <= g_hp_max) {
				if (v->hp_ns < g_hp_max) {
					v->hp_ns = v->hp_ns ? v->hp_ns * 2 : HP_START_NS;
					if (v->hp_ns > g_hp_max)
						v->hp_ns = g_hp_max;
					v->hp_grow++;
				}
			} else if (v->hp_ns) {
				v->hp_ns = v->hp_ns / 2 < HP_START_NS ? 0 : v->hp_ns / 2;
				v->hp_shrink++;
			}
		}
		return;
	}
	atomic_store(&v->idle, 1);
	for (;;) {
		uint32_t seq = atomic_load(&v->wake_seq);
		/* P-PVL H1: a cpu_wake since the last cpu_idle returned ends this one, even one sent just before it */
		if (atomic_exchange(&v->wake_tok, 0) || g_shared[cpu].pending || um_now_ns() >= deadline)
			break;
		futex_wait_until(&v->wake_seq, seq, deadline);
	}
	atomic_store(&v->idle, 0);
}

/* P-PVL H1: end the target's cpu_idle (or its next one) without an IRQ: no pending bit, no signal. The kernel's PV
   lock kick uses it for a waiter that parked in cpu_idle with a deadline. */
static void op_cpu_wake(uint32_t cpu)
{
	if (cpu >= g_ncpus)
		return;
	struct vcpu *v = &g_vcpu[cpu];
	atomic_fetch_add_explicit(&v->wakes, 1, memory_order_relaxed);
	atomic_store(&v->wake_tok, 1);   /* seq_cst: the token before the idle check, against the store-then-check above */
	int idle = atomic_load(&v->idle);
	if (idle) {
		atomic_fetch_add_explicit(&v->wakes_idle, 1, memory_order_relaxed);
		if (idle == 1)   /* P-PERF24 R2: a spinning one (2) sees the token itself */
			futex_wake_all(&v->wake_seq);
	}
}

/* P-PVL H2 (hostops.h). A signal (IRQ kick) only restarts the futex wait: the soft mask is off, the line stays pending. */
static uint32_t op_lock_park(uint32_t cpu, uint64_t deadline)
{
	if (cpu >= g_ncpus)
		return 0;
	_Atomic uint32_t *w = &g_vcpu[cpu].park;
	if (deadline == 0) {
		if (atomic_exchange(w, 1) == 2)
			futex(w, FUTEX_WAKE_PRIVATE, 1, NULL);
		return 1;
	}
	if (cpu != t_cpu)
		return 0;
	uint32_t z = 0;
	if (atomic_compare_exchange_strong(w, &z, 2)) {
		while (atomic_load(w) == 2 && um_now_ns() < deadline)
			futex_wait_until(w, 2, deadline);
	}
	return atomic_exchange(w, 0) == 1;
}

static void op_irq_poll(uint32_t cpu)
{
	if (cpu >= g_ncpus || cpu != t_cpu)
		return;
	struct um_cpu_shared *c = &g_shared[cpu];
	uint32_t was = c->irq_enabled;
	c->irq_enabled = 0;
	c->in_irq = 1;
	(void)drain(cpu); /* preempt requests are ignored here: the kernel is at a synchronous point */
	c = &g_shared[t_cpu];
	c->in_irq = 0;
	c->irq_enabled = was;
}

static void op_set_irq_entry(int (*e)(uint32_t, uint64_t))
{
	atomic_store(&g_irq_entry, (int (*)(uint32_t, uint64_t))(uintptr_t)um_pac_strip((uint64_t)(uintptr_t)e));
}

static void op_set_preempt_trampoline(void (*fn)(void))
{
	atomic_store(&um_preempt_fn, (void (*)(void))(uintptr_t)um_pac_strip((uint64_t)(uintptr_t)fn));
}

/* ---------------- init ---------------- */

int um_cpus_init(uint32_t ncpus, uint64_t stack)
{
	g_ncpus = ncpus;
	if (stack)
		g_vcpu_stack = stack;
	size_t sz = sizeof(struct um_cpu_shared) * ncpus;
	g_shared = aligned_alloc(64, (sz + 63) & ~(size_t)63);
	if (!g_shared)
		return -1;
	memset(g_shared, 0, sz);
	for (uint32_t i = 0; i < UM_MAX_CPUS; i++)
		atomic_store(&g_vcpu[i].deadline, UINT64_MAX);
	const char *hp = getenv("XNU_UM_CPU_HALTPOLL_NS");
	if (hp && *hp) {
		char *e;
		unsigned long long n = strtoull(hp, &e, 10);
		if (*e || n > 1000000ull)
			fprintf(stderr, "xnu-um: XNU_UM_CPU_HALTPOLL_NS=%s ignored (0..1000000 ns)\n", hp);
		else if (n) {
			g_hp_max = n;
			fprintf(stderr, "xnu-um: P-PERF24 R2 halt-polling in cpu_idle, adaptive window up to %llu ns\n", n);
		}
	}
	g_sig_irq = SIGRTMIN + 2;
	g_sig_iret = SIGRTMIN + 3;
	/* only vCPU threads take these signals */
	sigset_t s;
	sigemptyset(&s);
	sigaddset(&s, g_sig_irq);
	sigaddset(&s, g_sig_iret);
	pthread_sigmask(SIG_BLOCK, &s, NULL);
	struct sigaction sa;
	memset(&sa, 0, sizeof(sa));
	sa.sa_sigaction = irq_signal;
	/* SA_RESTART: host syscalls in backends are restarted. No SA_NODEFER (P-IRQ1): queued kicks must not nest on
	   the altstack; a kick during the (short) handler stays pending and comes right after its sigreturn, and
	   pending is re-checked by the trampoline anyway. */
	sa.sa_flags = SA_SIGINFO | SA_ONSTACK | SA_RESTART;
	sigemptyset(&sa.sa_mask);
	if (sigaction(g_sig_irq, &sa, NULL))
		return -1;
	sa.sa_sigaction = iret_signal;
	sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
	if (sigaction(g_sig_iret, &sa, NULL))
		return -1;
	pthread_t t;
	if (pthread_create(&t, NULL, timer_thread, NULL))
		return -1;
	pthread_setname_np(t, "um-timer");
	pthread_detach(t);
	return 0;
}

void um_cpu_fill_ops(struct um_hostops *ops)
{
	ops->timer_arm = op_timer_arm;
	ops->cpu_start = op_cpu_start;
	ops->cpu_self = op_cpu_self;
	ops->cpu_kick = op_cpu_kick;
	ops->cpu_idle = op_cpu_idle;
#ifdef UM_HOSTOPS_CPU_WAKE
	ops->cpu_wake = op_cpu_wake;   /* P-PVL H1 */
#else
	(void)op_cpu_wake;
#endif
#ifdef UM_HOSTOPS_LOCK_PARK
	ops->lock_park = op_lock_park;   /* P-PVL H2 */
#else
	(void)op_lock_park;
#endif
	ops->set_kfault_entry = op_set_kfault_entry;
	ops->set_ktrap_entry = op_set_ktrap_entry;
	ops->irq_poll = op_irq_poll;
	ops->set_irq_entry = op_set_irq_entry;
	ops->set_preempt_trampoline = op_set_preempt_trampoline;
}

/* dump (SIGUSR2): the IRQ delivery state of every vCPU, and its thread's signal masks from /proc (P-IRQ1 hang triage) */
void um_cpu_irq_dump(void)
{
	char b[512];
	const uint64_t now = um_now_ns();
	for (uint32_t i = 0; i < g_ncpus; i++) {
		struct vcpu *v = &g_vcpu[i];
		if (!atomic_load(&v->started))
			continue;
		const uint64_t d = atomic_load(&v->deadline), r = atomic_load(&v->retry_at);
		const int tid = atomic_load(&v->tid);
		int n = snprintf(b, sizeof(b),
				 "irqstate vCPU %u tid %d: idle %d kicked %d in_handler %d pending %#llx irq_enabled %u in_irq %u "
				 "deadline %s%lld us retry %s%lld us kicks %llu coalesced %llu deferred %llu irqs %llu\n",
				 i, tid, atomic_load(&v->idle), atomic_load(&v->kicked), atomic_load(&v->in_handler),
				 (unsigned long long)g_shared[i].pending, g_shared[i].irq_enabled, g_shared[i].in_irq,
				 d == UINT64_MAX ? "none " : "", d == UINT64_MAX ? 0ll : (long long)(d - now) / 1000,
				 r ? "" : "none ", r ? (long long)(r - now) / 1000 : 0ll,
				 (unsigned long long)atomic_load(&v->kicks), (unsigned long long)atomic_load(&v->coalesced),
				 (unsigned long long)v->deferred, (unsigned long long)v->irqs);
		if (n > 0)
			write(2, b, (size_t)n < sizeof(b) ? (size_t)n : sizeof(b) - 1);
		char p[64];
		snprintf(p, sizeof(p), "/proc/self/task/%d/status", tid);
		int fd = open(p, O_RDONLY | O_CLOEXEC);
		if (fd < 0)
			continue;
		char s[4096];
		ssize_t k = read(fd, s, sizeof(s) - 1);
		close(fd);
		if (k <= 0)
			continue;
		s[k] = 0;
		for (char *l = s; l && *l;) {
			char *e = strchr(l, '\n');
			if (e)
				*e = 0;
			if (!strncmp(l, "State:", 6) || !strncmp(l, "SigPnd:", 7) || !strncmp(l, "ShdPnd:", 7) ||
			    !strncmp(l, "SigBlk:", 7) || !strncmp(l, "SigQ:", 5)) {
				n = snprintf(b, sizeof(b), "irqstate vCPU %u   %s\n", i, l);
				if (n > 0)
					write(2, b, (size_t)n < sizeof(b) ? (size_t)n : sizeof(b) - 1);
			}
			l = e ? e + 1 : NULL;
		}
	}
	int n = snprintf(b, sizeof(b), "irqstate: UM_SIG_IRQ is signal %d (bit %d of the masks above, from 1); timer next %lld us\n",
			 g_sig_irq, g_sig_irq,
			 atomic_load(&g_tnext) == UINT64_MAX ? -1ll : (long long)(atomic_load(&g_tnext) - now) / 1000);
	if (n > 0)
		write(2, b, (size_t)n);
}

void um_cpu_stats(void)
{
	for (uint32_t i = 0; i < g_ncpus; i++)
		if (atomic_load(&g_vcpu[i].started))
			um_log("vCPU %u: %llu irq batches, %llu deferred kicks, %llu preemptions, %llu kfaults; "
			       "kick signals %llu sent, %llu coalesced; P-PVL: %llu signals taken, %llu with the soft mask on; "
			       "cpu_wake %llu (%llu in cpu_idle)", i,
			       (unsigned long long)g_vcpu[i].irqs, (unsigned long long)g_vcpu[i].deferred,
			       (unsigned long long)g_vcpu[i].preempts, (unsigned long long)g_vcpu[i].kfaults,
			       (unsigned long long)atomic_load(&g_vcpu[i].kicks),
			       (unsigned long long)atomic_load(&g_vcpu[i].coalesced),
			       (unsigned long long)g_vcpu[i].sigs, (unsigned long long)g_vcpu[i].masked,
			       (unsigned long long)atomic_load(&g_vcpu[i].wakes),
			       (unsigned long long)atomic_load(&g_vcpu[i].wakes_idle));
	for (uint32_t i = 0; g_hp_max && i < g_ncpus; i++)
		if (atomic_load(&g_vcpu[i].started))
			um_log("vCPU %u: P-PERF24 R2 halt-poll: %llu idles, %llu woken while spinning, %llu ms spun, window %llu ns "
			       "(%llu grows, %llu shrinks)", i, (unsigned long long)g_vcpu[i].hp_idles,
			       (unsigned long long)g_vcpu[i].hp_hits, (unsigned long long)(g_vcpu[i].hp_spin_ns / 1000000),
			       (unsigned long long)g_vcpu[i].hp_ns, (unsigned long long)g_vcpu[i].hp_grow,
			       (unsigned long long)g_vcpu[i].hp_shrink);
	um_log("P-IDLE1: %llu timer_arm calls, %llu timer-thread wakes for an earlier time",
	       (unsigned long long)atomic_load(&g_tarms), (unsigned long long)atomic_load(&g_tpokes));
	um_kmem_lazy_log();
	um_gpu_window_log();
	um_slideshare_log();
}
