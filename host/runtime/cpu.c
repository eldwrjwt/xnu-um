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
#include "inproc.h"
#include "iplk.h"
#include "skas/um_skas.h"
#include "../loader/loader.h"
#include <um/hostops_b.h>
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
	_Atomic uint64_t kick_t, taken_t;           /* when the last kick signal was sent / taken (exit summary) */
	uint64_t sigs, masked;     /* P-PVL M2: kick signals taken / taken with pending set but the soft mask on */
	_Atomic uint32_t park;     /* P-PVL H2: 0 = running, 1 = wake not consumed yet, 2 = asleep in lock_park */
	_Atomic int wake_tok;      /* P-PVL H1: a cpu_wake not consumed by cpu_idle yet */
	_Atomic uint64_t wakes, wakes_idle;         /* cpu_wake calls / those that found the vCPU in cpu_idle */
	uint64_t hp_ns;                             /* P-PERF24 R2: this vCPU's current halt-poll window */
	uint64_t hp_idles, hp_hits, hp_grow, hp_shrink, hp_spin_ns;   /* P-PERF24 R2 statistics (owner thread only) */
	_Atomic int in_handler;                     /* dump: irq_signal running on this vCPU */
	_Atomic uint64_t tl_raise, tl_dl;           /* XNU_UM_TMRLAT: the timer raise not drained yet (time, deadline) */
	_Atomic uint64_t tl_arm;                    /* time of the last timer_arm */
	_Atomic uint32_t tl_cls;                    /* its class at the raise: 0 idle, 1 kernel, 2 user (SKAS run) */
	uint64_t tl_kicks, tl_coal, tl_def, tl_sigs; /* last dumped kicks / coalesced / deferred / sigs */
};
/* XNU_UM_TMRLAT=S (off by default): timer-delivery latency, one "xnu-um: tmrlat" line every S s on stderr with the
   interval's histograms (us). late = deadline -> the timer thread raises it; twait = the timer thread's run-queue
   wait per wake-up (schedstat); rd = raise -> the vCPU drains the timer line; tot.C = deadline -> drain by class of
   the target vCPU at the raise (idle, kernel, user). The SKAS backend appends its part (um_skas_tmrlat_fmt). */
#include "tlhist.h"
static int g_tl;
/* armpast = a timer_arm whose deadline had already passed (by how much); fire = the timer thread's own delay,
   from max(deadline, arm time) to the raise */
static struct tlhist g_tl_late, g_tl_twait, g_tl_rd, g_tl_tot[3], g_tl_armpast, g_tl_fire;
static uint64_t g_tl_every = 1000000000ull;   /* XNU_UM_TMRLAT=S: every S seconds */
static void thread_tl_tune(const char *who);
extern int um_skas_cpu_in_user(uint32_t cpu) __attribute__((weak));
extern void um_skas_tmrlat_fmt(char *buf, size_t cap, size_t *off) __attribute__((weak));

static struct vcpu g_vcpu[UM_MAX_CPUS];
static struct um_cpu_shared *g_shared;
static uint32_t g_ncpus;
/* shape B B0 (P-SB0, XNU_UM_SHAPE_B=1; scratch nthreads PROTOTYPE): g_nslots XNU CPU slots, [0, g_ncpus) the vCPUs,
   [g_ncpus, g_nslots) borrowed by non-vCPU host threads (slot_claim). Off: g_nslots == g_ncpus, nothing else runs. */
static uint32_t g_nslots;
static uint32_t g_allow;
static _Atomic uint64_t g_slot_free;   /* bit per free slot */
/* B1 (DESIGN-B 4.2 rule 4): the last UM_SLOT_RESERVE slots are for UM_SLOT_LOCKED claims only; waiters in two
   classes, [0] ordinary and [1] locked. gen[c] is bumped by every release of a slot class c may take, and a release
   wakes one waiter of each class that may take it. */
static uint64_t g_slot_resmask;
static _Atomic uint32_t g_slot_gen[2];
static _Atomic uint32_t g_slot_waiters[2];
static void (*_Atomic g_slot_entry)(uint32_t, uint32_t);
static _Atomic uint64_t g_slot_claims, g_slot_none, g_slot_calls;
static _Atomic uint64_t g_slot_waits[2], g_slot_sleeps[2], g_slot_maxwait[2], g_slot_sumwait[2];
#define UM_WHIST 26
static _Atomic uint64_t g_slot_whist[2][UM_WHIST]; /* nthreads: log2 us buckets */
static uint32_t g_stress_threads, g_stress_iters;   /* XNU_UM_SLOT_STRESS=T, XNU_UM_SLOT_STRESS_N=N */
static _Atomic uint32_t g_stress_started, g_stress_done;
static _Atomic uint64_t g_stress_calls;
static _Atomic uint64_t g_stress_cpu_ns, g_stress_t0_ns, g_stress_t1_ns;   /* stress threads: CPU sum, first start, last end */
#define SLOT_PROBE_NS 10000000ull      /* B0: the timer thread's slot callout period */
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
static __thread uint32_t t_slot_prev = UINT32_MAX;
/* native step 1: kept slots. g_slot_user[s] = the keeper's token while s is USER (0 otherwise; s is then not in
   g_slot_free). Tokens are never reused. */
static _Atomic uint64_t g_slot_user[64];
static _Atomic uint64_t g_slot_tok, g_slot_keeps, g_slot_reclaims, g_slot_steals;
static __thread uint64_t t_slot_tok;
static __thread uint32_t t_kept = UINT32_MAX;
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

/* Callers pass FUTEX_WAIT / FUTEX_WAKE. One rule for every waiter and waker here: shared futexes in fast mode
   (the words live in memory shared between processes), private ones otherwise (as live: no page lookup). */
static long futex(_Atomic uint32_t *a, int op, uint32_t v, const struct timespec *ts)
{
	if (!um_ip_on)
		op |= FUTEX_PRIVATE_FLAG;
	return UM_SY(SY_FUTEX2, syscall(SYS_futex, (uint32_t *)a, op, v, ts, NULL, 0));
}

static void futex_wake_all(_Atomic uint32_t *a)
{
	atomic_fetch_add(a, 1);
	futex(a, FUTEX_WAKE, INT32_MAX, NULL);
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
	futex(a, FUTEX_WAIT, v, tp);
}

/* the process id, cached (glibc has not cached getpid since 2.25: one syscall per kick, perf 26 Dec). Set in
   um_cpu_init and refreshed in a fork child (pthread_atfork). Raw clone() children (SKAS stubs, the zygote) skip
   atfork handlers, but they never run this code. */
static _Atomic int g_pid;
static void pid_refresh(void) { atomic_store_explicit(&g_pid, (int)getpid(), memory_order_relaxed); }
static int tgkill_(int tid, int sig)
{
	int p = atomic_load_explicit(&g_pid, memory_order_relaxed);
	if (!p)
		p = (int)getpid();
	return (int)syscall(SYS_tgkill, p, tid, sig);
}

/* P-IRQ1: UM_SIG_IRQ is a realtime signal, so every tgkill queues one more instance. A vCPU thread that the host
   does not schedule for a while (busy host) then gets all of them at once, each frame (3.3 KiB with xsave) nested on
   the last; 39-40 of them filled the 128 KiB altstack and the kernel killed the process with a silent SIGSEGV
   (sa-p8 core: two vCPU threads at irq_signal entry, rsp 0x578 above the altstack base). So at most one signal is
   on its way per vCPU: the raise sets pending first, then sends only if kicked was 0; the handler clears kicked
   before it reads pending (all seq_cst), so a raise either finds the handler's clear and sends, or its pending bit
   is seen by that handler. The handler also runs without SA_NODEFER (vcpu_init). */
/* P-TL1 F2, XNU_UM_TMR_NOSIG=1 (off by default): no UM_SIG_IRQ for a vCPU inside a SKAS uthread_run. The kernel
   runs uthread_run with the soft mask on and unmasks through irq_poll on every way out (machine/um/x86_64/um_trap.c),
   so the handler would only find irq_enabled == 0 and return (lane 0 base boot: sigs = kicks, deferred about 0): a
   wasted wake-up of the vCPU thread and a 5 us remote tgkill on this VM host. The kick hook makes the run return
   UM_UEV_INTERRUPT, and the unmask after any return drains the line. um_irq_raise re-checks after the kick, so a
   vCPU that left the run before then (and may run kernel code with interrupts on) gets the signal as before.
   (The first F2 build armed the 1 ms retry here and poked the timer thread: a futex wake plus a timer wake-up per
   skipped IPI, which cost throughput. Dropped: nothing needs it.) */
static int g_nosig;
static _Atomic uint64_t g_nosig_n;
static int wake_cpu(uint32_t cpu)   /* 1: skipped by F2 */
{
	struct vcpu *v = &g_vcpu[cpu];
	if (g_nosig && !atomic_load(&v->idle) && um_skas_cpu_in_user && um_skas_cpu_in_user(cpu)) {
		atomic_fetch_add_explicit(&g_nosig_n, 1, memory_order_relaxed);
		return 1;
	}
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
			return 0;
		if (atomic_exchange(&v->kicked, 1)) {
			atomic_fetch_add_explicit(&v->coalesced, 1, memory_order_relaxed);
			return 0;
		}
		atomic_fetch_add_explicit(&v->kicks, 1, memory_order_relaxed);
		atomic_store_explicit(&v->kick_t, um_now_ns(), memory_order_relaxed);
		if (tgkill_(tid, g_sig_irq) && errno != EAGAIN)
			atomic_store(&v->kicked, 0);  /* not sent (EAGAIN: the queue is full, so one is on its way) */
	}
	return 0;
}

void um_irq_raise(uint32_t cpu, uint32_t line)
{
	if (cpu >= g_ncpus || line > 63)
		return;
	__atomic_fetch_or(&g_shared[cpu].pending, 1ull << line, __ATOMIC_SEQ_CST);
	const int skipped = wake_cpu(cpu);
	void (*hook)(uint32_t) = atomic_load(&g_kick_hook);
	if (hook)
		hook(cpu); /* async-signal-safe by contract (um_skas_kick_cpu) */
	if (skipped && !um_skas_cpu_in_user(cpu))
		wake_cpu(cpu);   /* F2: it left the run after the first check (seq_cst loads after the pending store) */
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
		if (g_tl && (lines & (1ull << UM_IRQ_TIMER))) {
			const uint64_t r = atomic_exchange(&g_vcpu[cpu].tl_raise, 0);
			if (r) {
				const uint64_t now = um_now_ns(), dl = atomic_load(&g_vcpu[cpu].tl_dl);
				const uint32_t k = atomic_load(&g_vcpu[cpu].tl_cls);
				tlh_add(&g_tl_rd, now - r);
				tlh_add(&g_tl_tot[k < 3 ? k : 1], now > dl ? now - dl : 0);
			}
		}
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
	atomic_store_explicit(&g_vcpu[cpu].taken_t, um_now_ns(), memory_order_relaxed);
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
	if (!atomic_load(&g_kfault) || t_cpu >= g_nslots)   /* B0: slot-bound threads too (off: g_ncpus) */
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
	if (!atomic_load(&g_ktrap) || t_cpu >= g_nslots)   /* B0: slot-bound threads too (off: g_ncpus) */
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
	   register file suffices (above the host stack, hstack.c: untouched pages until a trap comes); a trap inside ktrap
	   itself, or one on a thread without the area, takes the crash path. */
	static __thread int t_kt_busy;
	int (*fn)(uint32_t, uint32_t, void *) = atomic_load(&g_ktrap);
	struct um_uregs *r = um_ktrap_regs;
	if (!fn || t_kt_busy || !r) {
		t_kt_fatal_pc = um_arch_ktrap_pc(save, trapno);
		um_arch_ktrap_refault(save, trapno);
		return;
	}
	t_kt_busy = 1;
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

static uint32_t op_slot_claim(uint32_t flags);
static void op_slot_release(uint32_t slot);

static void slot_stress_start(void);

/* B0: the timer thread is a non-vCPU host thread that enters XNU on a free slot (P-SB0 slot entry) */
static uint64_t slot_probe(uint64_t now, uint64_t at)
{
	/* a test: the kernel's callout arms a 1 ms timer and kicks cpu 0, 3 host wakes every 10 ms. Not in in-process mode */
	static int on = -1;
	if (on < 0) {
		const char *e = getenv("XNU_UM_SLOT_PROBE");
		on = e ? *e != '0' : g_stress_threads || !um_ip_on;
	}
	if (!on)
		return UINT64_MAX;
	void (*fn)(uint32_t, uint32_t) = atomic_load(&g_slot_entry);
	if (!fn)
		return now + SLOT_PROBE_NS;   /* not registered yet: look again next period */
	if (g_stress_threads && !atomic_exchange(&g_stress_started, 1))
		slot_stress_start();
	if (now < at)
		return at;
	uint32_t slot = op_slot_claim(UM_SLOT_NOWAIT);
	if (slot != UM_SLOT_NONE) {
		atomic_fetch_add_explicit(&g_slot_calls, 1, memory_order_relaxed);
		fn(slot, UM_SLOT_KIND_TIMER);
		op_slot_release(slot);
	}
	return um_now_ns() + SLOT_PROBE_NS;
}

/* XNU_UM_TMRLAT: one line for the last interval (timer thread only) */
static void tl_dump(uint64_t now)
{
	char b[1600];
	size_t o = 0;
	uint64_t kicks = 0, coal = 0, def = 0, sigs = 0;
	for (uint32_t i = 0; i < g_ncpus; i++) {
		struct vcpu *v = &g_vcpu[i];
		const uint64_t k = atomic_load(&v->kicks), c = atomic_load(&v->coalesced), d = v->deferred, s = v->sigs;
		kicks += k - v->tl_kicks;
		coal += c - v->tl_coal;
		def += d - v->tl_def;
		sigs += s - v->tl_sigs;
		v->tl_kicks = k;
		v->tl_coal = c;
		v->tl_def = d;
		v->tl_sigs = s;
	}
	static uint64_t nosig_last;
	const uint64_t ns = atomic_load(&g_nosig_n);
	int w = snprintf(b, sizeof(b), "xnu-um: tmrlat t=%.1f s irq-kicks %llu coalesced %llu sigs %llu deferred %llu "
			 "nosig %llu |", (double)now / 1e9, (unsigned long long)kicks, (unsigned long long)coal,
			 (unsigned long long)sigs, (unsigned long long)def, (unsigned long long)(ns - nosig_last));
	nosig_last = ns;
	o = w > 0 ? (size_t)w : 0;
	tlh_fmt(b, sizeof(b), &o, "late", &g_tl_late);
	tlh_fmt(b, sizeof(b), &o, "fire", &g_tl_fire);
	tlh_fmt(b, sizeof(b), &o, "armpast", &g_tl_armpast);
	tlh_fmt(b, sizeof(b), &o, "twait", &g_tl_twait);
	tlh_fmt(b, sizeof(b), &o, "rd", &g_tl_rd);
	tlh_fmt(b, sizeof(b), &o, "tot.idle", &g_tl_tot[0]);
	tlh_fmt(b, sizeof(b), &o, "tot.kern", &g_tl_tot[1]);
	tlh_fmt(b, sizeof(b), &o, "tot.user", &g_tl_tot[2]);
	if (um_skas_tmrlat_fmt && o < sizeof(b))
		um_skas_tmrlat_fmt(b, sizeof(b), &o);
	if (o >= sizeof(b) - 1)
		o = sizeof(b) - 2;
	b[o++] = '\n';
	write(2, b, o);
}

static void *timer_thread(void *a)
{
	(void)a;
	unsigned long ts_done = 0;
	uint64_t probe_at = 0, tl_next = g_tl ? um_now_ns() + g_tl_every : UINT64_MAX;
	const int tl_fd = g_tl ? open("/proc/thread-self/schedstat", O_RDONLY | O_CLOEXEC) : -1;
	thread_tl_tune("um-timer");
	{
		/* P-TL1 XNU_UM_TMR_PIN=1 (off by default): the timer thread on the last CPU this process may use, when there
		   are more of those than vCPUs; with pinned vCPUs (XNU_UM_PIN_VCPUS / COLOC: the first ones) that CPU runs no
		   vCPU and none of their co-located stubs, so the timer thread does not wait behind a guest spinner */
		const char *tp = getenv("XNU_UM_TMR_PIN");
		cpu_set_t all;
		if (tp && atoi(tp) > 0 && sched_getaffinity(0, sizeof(all), &all) == 0 && (uint32_t)CPU_COUNT(&all) > g_ncpus) {
			int last = -1;
			for (int c = 0; c < CPU_SETSIZE; c++)
				if (CPU_ISSET(c, &all))
					last = c;
			cpu_set_t one;
			CPU_ZERO(&one);
			CPU_SET(last, &one);
			const int rc = sched_setaffinity(0, sizeof(one), &one);
			fprintf(stderr, "xnu-um: P-TL1 timer thread pinned to cpu %d: %s\n", last, rc ? strerror(errno) : "ok");
		}
	}
	if (g_nslots > g_ncpus) {
		/* kernel faults / traps in a slot callout are taken on this thread: same altstack as a vCPU */
		stack_t ss;
		ss.ss_sp = mmap(NULL, ALTSTACK_SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
		ss.ss_size = ALTSTACK_SIZE;
		ss.ss_flags = 0;
		if (ss.ss_sp == MAP_FAILED || sigaltstack(&ss, NULL))
			um_host_abort("timer thread: sigaltstack failed");
	}
	for (;;) {
		unsigned long ts = atomic_load(&g_tslack_ns);
		if (ts != ts_done) {
			tslack_apply();
			ts_done = ts;
		}
		uint32_t seq = atomic_load(&g_tseq);
		atomic_store(&g_tnext, UINT64_MAX);  /* P-IDLE1: before the deadlines are read */
		uint64_t now = um_now_ns(), next = UINT64_MAX;
		if (g_nslots > g_ncpus) {
			probe_at = slot_probe(now, probe_at);
			next = probe_at;
			now = um_now_ns();
		}
		for (uint32_t i = 0; i < g_ncpus; i++) {
			struct vcpu *v = &g_vcpu[i];
			uint64_t d = atomic_load(&v->deadline);
			if (d != UINT64_MAX) {
				if (d <= now) {
					if (atomic_compare_exchange_strong(&v->deadline, &d, UINT64_MAX)) {
						if (g_tl) {
							uint64_t z = 0;
							tlh_add(&g_tl_late, now - d);
							const uint64_t ar = atomic_load(&v->tl_arm), base = ar > d ? ar : d;
							tlh_add(&g_tl_fire, now > base ? now - base : 0);
							if (atomic_compare_exchange_strong(&v->tl_raise, &z, now)) {
								atomic_store(&v->tl_dl, d);
								atomic_store(&v->tl_cls, atomic_load(&v->idle) ? 0u :
									     um_skas_cpu_in_user && um_skas_cpu_in_user(i) ? 2u : 1u);
							}
						}
						um_irq_raise(i, UM_IRQ_TIMER);
					}
				} else if (d < next) {
					next = d;
				}
			}
			uint64_t r = atomic_load(&v->retry_at);
			if (r) {
				if (r <= now) {
					/* clear, then look: a plain load could run before the store on arm64 and miss a new bit */
					(void)atomic_exchange(&v->retry_at, 0);
					if (__atomic_load_n(&g_shared[i].pending, __ATOMIC_SEQ_CST))
						wake_cpu(i);
				} else if (r < next) {
					next = r;
				}
			}
		}
		if (g_tl) {
			if (now >= tl_next) {
				tl_dump(now);
				tl_next = now + g_tl_every;
			}
			if (tl_next < next)
				next = tl_next;
		}
		atomic_store(&g_tnext, next);
		const uint64_t w0 = tl_fd >= 0 ? tlh_schedstat_wait(tl_fd) : UINT64_MAX;
		futex_wait_until(&g_tseq, seq, next);
		if (w0 != UINT64_MAX) {
			const uint64_t w1 = tlh_schedstat_wait(tl_fd);
			if (w1 != UINT64_MAX && w1 >= w0)
				tlh_add(&g_tl_twait, w1 - w0);
		}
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
	if (g_tl && deadline != UINT64_MAX) {
		const uint64_t now = um_now_ns();
		atomic_store(&g_vcpu[cpu].tl_arm, now);
		if (deadline < now)
			tlh_add(&g_tl_armpast, now - deadline);
	}
	/* P-IDLE1: a later or equal deadline needs no wake: the timer thread rescans at its planned time anyway */
	if (atomic_exchange(&g_vcpu[cpu].deadline, deadline) != deadline)
		timer_poke(deadline);
}

/* ---------------- vCPU threads ---------------- */

/* Timer-delivery tuning (P-TL1, off by default), no privilege needed, applied to the timer thread and every vCPU
   thread:
   XNU_UM_TMR_SLICE_NS=N  an EEVDF slice request (sched_attr.sched_runtime with SCHED_OTHER, Linux 6.12+, clamped by
                          the kernel to 0.1..100 ms). Shorter than the default (~2.8 ms here) = an earlier virtual
                          deadline at each wake-up, so a woken timer / vCPU thread preempts a long-slice stub spinner
                          instead of waiting for its slice to end. Same mechanism as XNU_UM_SKAS_SLICE_NS (stubs).
   XNU_UM_TMR_SLACK=1     timer slack 1 ns (PR_SET_TIMERSLACK) instead of the 50 us default: futex timeouts fire on time */
static uint32_t g_tslice_ns;
static int g_tslack;
static void thread_tl_tune(const char *who)
{
	if (g_tslack)
		prctl(PR_SET_TIMERSLACK, 1ul, 0ul, 0ul, 0ul);
	if (!g_tslice_ns)
		return;
	struct {
		uint32_t size, policy;
		uint64_t flags;
		int32_t nice;
		uint32_t prio;
		uint64_t runtime, deadline, period;
		uint32_t umin, umax;
	} sa;
	memset(&sa, 0, sizeof sa);
	int rc = syscall(SYS_sched_getattr, 0, &sa, sizeof sa, 0) ? -errno : 0;
	if (!rc && sa.policy == SCHED_OTHER) {
		sa.size = sizeof sa;
		sa.flags = 0;
		sa.runtime = g_tslice_ns;
		rc = syscall(SYS_sched_setattr, 0, &sa, 0) ? -errno : 0;
	}
	static _Atomic int logged;
	if (atomic_fetch_add(&logged, 1) < 2) {
		memset(&sa, 0, sizeof sa);
		syscall(SYS_sched_getattr, 0, &sa, sizeof sa, 0);
		fprintf(stderr, "xnu-um: P-TL1 slice %u ns for %s: %s, now %llu ns\n", g_tslice_ns, who,
			rc ? strerror(-rc) : "ok", (unsigned long long)sa.runtime);
	}
}

static void vcpu_thread_setup(uint32_t cpu)
{
	t_cpu = cpu;
	tslack_apply();
	thread_tl_tune("vCPU");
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
	if (um_ip_on)
		um_ip_guest_op(2);   /* P-DEVC: counts only */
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
	/* shape B stage 1b: a borrowed slot [g_ncpus, g_nslots) parks here too (the PV ticket wait of its claimant);
	   g_vcpu[] / g_shared[] have g_nslots entries, pending stays 0 for a borrowed slot. Off: g_nslots == g_ncpus. */
	if (cpu >= g_nslots || cpu != t_cpu)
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
	if (cpu >= g_nslots)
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
			futex(w, FUTEX_WAKE, 1, NULL);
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

/* B0: CPUs this process may use: |affinity| capped by ceil(cgroup v2 cpu.max); XNU_UM_ALLOW_CPUS=N overrides */
static uint32_t host_allow_cpus(void)
{
	const char *e = getenv("XNU_UM_ALLOW_CPUS");
	if (e && atoi(e) > 0)
		return (uint32_t)atoi(e);
	uint32_t n = 0;
	cpu_set_t set;
	if (!sched_getaffinity(0, sizeof(set), &set))
		n = (uint32_t)CPU_COUNT(&set);
	FILE *f = fopen("/sys/fs/cgroup/cpu.max", "r");
	if (f) {
		char q[32];
		unsigned long long per = 0;
		if (fscanf(f, "%31s %llu", q, &per) == 2 && strcmp(q, "max") && per) {
			unsigned long long c = (strtoull(q, NULL, 10) + per - 1) / per;
			if (c && (n == 0 || c < n))
				n = (uint32_t)c;
		}
		fclose(f);
	}
	return n ? n : 1;
}

static void slot_wait_done(int c, uint64_t t0)
{
	uint64_t w = um_now_ns() - t0, m = atomic_load_explicit(&g_slot_maxwait[c], memory_order_relaxed);
	atomic_fetch_add_explicit(&g_slot_sumwait[c], w, memory_order_relaxed);
	{
		uint64_t us = w / 1000;
		int k = us ? 64 - __builtin_clzll(us) : 0;
		atomic_fetch_add_explicit(&g_slot_whist[c][k < UM_WHIST ? k : UM_WHIST - 1], 1, memory_order_relaxed);
	}
	while (w > m && !atomic_compare_exchange_weak_explicit(&g_slot_maxwait[c], &m, w, memory_order_relaxed,
	                                                       memory_order_relaxed)) {
	}
}

/* Lowest free slot the class may take. A thread holds at most one (nested entries reuse theirs: DESIGN-B 4.2 rule 1).
   No lost wakeup: a waiter reads gen[c] before it scans and sleeps only while gen[c] is unchanged; every release
   of a slot class c may take bumps gen[c] after freeing it and then wakes one class-c sleeper. */
/* One wake at a time (XNU_UM_SLOT_WAKE1=1, default off). A waiter that was woken counts as waiting until it runs, and on
   busy CPUs that takes long; meanwhile every keep and release sent another wake. g_slot_wp[c] is the time of a wake that
   is on its way, 0 = none; a waker that finds one younger than SLOT_WAKE_OLD leaves it at that.
   No lost wake: a waker makes its slot visible, then looks at the mark. The woken waiter clears the mark, THEN reads the
   generation and scans. (Clearing after the scan would lose a slot freed in between.) So a skipped wake's slot is seen by
   that scan, and a later one sends its own. If the scan finds more than the waiter takes, it passes the wake on
   (slot_pass); if somebody else was faster, it finds nothing, sleeps again, and the mark is clear for the next release.
   A woken thread that dies leaves its mark: it ages, and waiters look for themselves every SLOT_LOOK (g_slot_late counts
   those that then found a slot: a lost wake, or a release in that moment). */
#define SLOT_WAKE_OLD 5000000ull
#define SLOT_LOOK 50000000l
static int g_slot_wake1;
static _Atomic uint64_t g_slot_wp[2];
static _Atomic uint64_t g_slot_wk[2], g_slot_wskip[2], g_slot_wold[2], g_slot_looks, g_slot_late;
static int slot_any(uint64_t use)
{
	if (atomic_load(&g_slot_free) & use)
		return 1;
	for (uint32_t s = g_ncpus; s < g_nslots && s < 64; s++)
		if (((use >> s) & 1) && atomic_load(&g_slot_user[s]) != 0)
			return 1;
	return 0;
}
static void slot_wake(int c)
{
	const uint64_t use = c ? ~0ull : ~g_slot_resmask;
	for (;;) {
		if (g_slot_wake1) {
			const uint64_t now = um_now_ns();
			uint64_t o = atomic_load(&g_slot_wp[c]);
			if ((o && now < o + SLOT_WAKE_OLD) || !atomic_compare_exchange_strong(&g_slot_wp[c], &o, now)) {
				atomic_fetch_add_explicit(&g_slot_wskip[c], 1, memory_order_relaxed);
				return;
			}
			if (o)
				atomic_fetch_add_explicit(&g_slot_wold[c], 1, memory_order_relaxed);
		}
		atomic_fetch_add_explicit(&g_slot_wk[c], 1, memory_order_relaxed);
		if (UM_SY(SY_SLOTWAKE, syscall(SYS_futex, (uint32_t *)&g_slot_gen[c], FUTEX_WAKE, 1, NULL, NULL, 0)) != 0 || !g_slot_wake1)
			return;
		/* nobody slept. A waiter may have gone to sleep since, and a release after that may have relied on this wake: its
		   slot is visible now */
		atomic_store(&g_slot_wp[c], 0);
		if (!atomic_load(&g_slot_waiters[c]) || !slot_any(use))
			return;
		atomic_fetch_add(&g_slot_gen[c], 1);
	}
}
/* a waiter has its slot: others wait and there is another one */
static void slot_pass(int c, uint64_t use)
{
	if (g_slot_wake1 && atomic_load(&g_slot_waiters[c]) && slot_any(use)) {
		atomic_fetch_add(&g_slot_gen[c], 1);
		slot_wake(c);
	}
}
static void slot_sleep(int c, uint32_t gen, uint64_t use)
{
	const struct timespec ts = { 0, SLOT_LOOK };
	if (UM_SY(SY_SLOTWAIT, syscall(SYS_futex, (uint32_t *)&g_slot_gen[c], FUTEX_WAIT, gen, g_slot_wake1 ? &ts : NULL, NULL, 0)) && errno == ETIMEDOUT) {
		atomic_fetch_add_explicit(&g_slot_looks, 1, memory_order_relaxed);
		if (atomic_load(&g_slot_gen[c]) == gen && slot_any(use))
			atomic_fetch_add_explicit(&g_slot_late, 1, memory_order_relaxed);
	}
}
static uint32_t op_slot_claim(uint32_t flags)
{
	const int c = (flags & UM_SLOT_LOCKED) ? 1 : 0;
	const uint64_t use = c ? ~0ull : ~g_slot_resmask;
	uint64_t t0 = 0;
	if (t_cpu != UINT32_MAX && t_cpu >= g_ncpus)
		um_host_abort("slot_claim: this thread already holds a slot");
	for (;;) {
		if (t0 && g_slot_wake1)
			atomic_store(&g_slot_wp[c], 0);
		uint32_t gen = atomic_load(&g_slot_gen[c]);
		uint64_t m = atomic_load(&g_slot_free);
		while (m & use) {
			uint32_t s = (uint32_t)__builtin_ctzll(m & use);
			if (atomic_compare_exchange_weak(&g_slot_free, &m, m & ~(1ull << s))) {
				atomic_fetch_add_explicit(&g_slot_claims, 1, memory_order_relaxed);
				if (t0) {
					slot_wait_done(c, t0);
					slot_pass(c, use);
				}
				t_slot_prev = t_cpu;
				t_cpu = s;
				return s;
			}
		}
		for (uint32_t s = g_ncpus; s < g_nslots && s < 64; s++) {
			uint64_t v = atomic_load_explicit(&g_slot_user[s], memory_order_relaxed);
			if (v != 0 && ((use >> s) & 1) &&
			    atomic_compare_exchange_strong(&g_slot_user[s], &v, 0)) {
				atomic_fetch_add_explicit(&g_slot_steals, 1, memory_order_relaxed);
				atomic_fetch_add_explicit(&g_slot_claims, 1, memory_order_relaxed);
				if (t0) {
					slot_wait_done(c, t0);
					slot_pass(c, use);
				}
				t_slot_prev = t_cpu;
				t_cpu = s;
				return s;
			}
		}
		if (flags & UM_SLOT_NOWAIT) {
			atomic_fetch_add_explicit(&g_slot_none, 1, memory_order_relaxed);
			return UM_SLOT_NONE;
		}
		if (!t0) {
			t0 = um_now_ns();
			atomic_fetch_add_explicit(&g_slot_waits[c], 1, memory_order_relaxed);
		}
		atomic_fetch_add(&g_slot_waiters[c], 1);
		int any_user = 0;
		for (uint32_t s = g_ncpus; s < g_nslots && s < 64; s++)
			if (((use >> s) & 1) && atomic_load(&g_slot_user[s]) != 0)
				any_user = 1;
		if (!(atomic_load(&g_slot_free) & use) && !any_user) {
			atomic_fetch_add_explicit(&g_slot_sleeps[c], 1, memory_order_relaxed);
			slot_sleep(c, gen, use);
		}
		atomic_fetch_sub(&g_slot_waiters[c], 1);
	}
}

/* native step 1: see hostops_b.h slot_keep / slot_reclaim */
static void op_slot_keep(uint32_t slot)
{
	if (slot < g_ncpus || slot >= g_nslots || slot >= 64 || t_cpu != slot || t_kept != UINT32_MAX)
		um_host_abort("slot_keep: not this thread's slot");
	if (!t_slot_tok)
		t_slot_tok = atomic_fetch_add(&g_slot_tok, 1) + 1;
	const int ordinary = !((g_slot_resmask >> slot) & 1);
	t_cpu = t_slot_prev;
	t_slot_prev = UINT32_MAX;
	t_kept = slot;
	atomic_fetch_add_explicit(&g_slot_keeps, 1, memory_order_relaxed);
	(void)atomic_exchange(&g_slot_user[slot], t_slot_tok);   /* full barrier before the waiter loads */
	if (atomic_load(&g_slot_waiters[1])) {
		atomic_fetch_add(&g_slot_gen[1], 1);
		slot_wake(1);
	}
	if (ordinary && atomic_load(&g_slot_waiters[0])) {
		atomic_fetch_add(&g_slot_gen[0], 1);
		slot_wake(0);
	}
}

static int op_slot_reclaim(uint32_t slot)
{
	if (t_kept != slot || (t_cpu != UINT32_MAX && t_cpu >= g_ncpus))
		um_host_abort("slot_reclaim: not this thread's kept slot");
	t_kept = UINT32_MAX;
	uint64_t v = t_slot_tok;
	if (!atomic_compare_exchange_strong(&g_slot_user[slot], &v, 0))
		return 0;
	atomic_fetch_add_explicit(&g_slot_reclaims, 1, memory_order_relaxed);
	t_slot_prev = t_cpu;
	t_cpu = slot;
	return 1;
}

static void op_slot_release(uint32_t slot)
{
	if (slot < g_ncpus || slot >= g_nslots || t_cpu != slot)
		um_host_abort("slot_release: not this thread's slot");
	const int ordinary = !((g_slot_resmask >> slot) & 1);
	t_cpu = t_slot_prev;
	t_slot_prev = UINT32_MAX;
	atomic_fetch_or(&g_slot_free, 1ull << slot);
	atomic_fetch_add(&g_slot_gen[1], 1);
	if (ordinary)
		atomic_fetch_add(&g_slot_gen[0], 1);
	if (atomic_load(&g_slot_waiters[1]))
		slot_wake(1);
	if (ordinary && atomic_load(&g_slot_waiters[0]))
		slot_wake(0);
}

/* B1 entry test (DESIGN-B 4.2, coordinator 25 Dec): XNU_UM_SLOT_STRESS=T host threads, each XNU_UM_SLOT_STRESS_N
   times: claim (every 4th UM_SLOT_LOCKED), enter XNU with UM_SLOT_KIND_STRESS, every 2nd time yield while still
   holding the slot (a holder preempted in the kernel), release. Needs a kernel with um_slot_stress=1. */
static void *slot_stress_thread(void *a)
{
	(void)a;
	stack_t ss;
	ss.ss_sp = mmap(NULL, ALTSTACK_SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	ss.ss_size = ALTSTACK_SIZE;
	ss.ss_flags = 0;
	if (ss.ss_sp == MAP_FAILED || sigaltstack(&ss, NULL))
		um_host_abort("slot stress: sigaltstack failed");
	void (*fn)(uint32_t, uint32_t) = atomic_load(&g_slot_entry);
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	uint64_t z = 0, now = (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
	atomic_compare_exchange_strong(&g_stress_t0_ns, &z, now);
	for (uint32_t i = 0; i < g_stress_iters; i++) {
		uint32_t s = op_slot_claim((i & 3) == 0 ? UM_SLOT_LOCKED : 0);
		fn(s, UM_SLOT_KIND_STRESS);
		if (i & 1)
			sched_yield();
		op_slot_release(s);
		atomic_fetch_add_explicit(&g_stress_calls, 1, memory_order_relaxed);
	}
	clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts);
	atomic_fetch_add(&g_stress_cpu_ns, (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec);
	clock_gettime(CLOCK_MONOTONIC, &ts);
	atomic_store(&g_stress_t1_ns, (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec);
	atomic_fetch_add(&g_stress_done, 1);
	return NULL;
}

static void slot_stress_start(void)
{
	for (uint32_t i = 0; i < g_stress_threads; i++) {
		pthread_t t;
		pthread_attr_t at;
		pthread_attr_init(&at);
		pthread_attr_setstacksize(&at, 256 * 1024);
		if (!pthread_create(&t, &at, slot_stress_thread, NULL)) {
			pthread_setname_np(t, "um-slotstress");
			pthread_detach(t);
		}
		pthread_attr_destroy(&at);
	}
	um_log("shape B: slot stress: %u threads x %u entries started", g_stress_threads, g_stress_iters);
}

#ifdef UM_SYCPU
/* hostops_b.h self_cpu, self_slept: test builds */
#include <sys/resource.h>
#include <sys/syscall.h>
__thread uint64_t um_ip_slept[4];
static void op_self_cpu(uint64_t v[3])
{
	struct timespec ts;
	struct rusage ru;
	/* the switch counts are read outside the CPU clock on both sides, so a switch is never missed */
	const uint64_t end = v[0];
	if (!end)
		syscall(SYS_getrusage, 1 /* RUSAGE_THREAD */, &ru);
	syscall(SYS_clock_gettime, CLOCK_THREAD_CPUTIME_ID, &ts);
	if (end)
		syscall(SYS_getrusage, 1, &ru);
	v[0] = (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
	v[1] = (uint64_t)ru.ru_nvcsw;
	v[2] = (uint64_t)ru.ru_nivcsw;
}
extern __thread uint64_t um_ip_lkslept[18];
static void op_self_lk(uint64_t v[18])
{
	memcpy(v, um_ip_lkslept, sizeof(um_ip_lkslept));
}
static void op_self_slept(uint64_t v[4])
{
	memcpy(v, um_ip_slept, sizeof(um_ip_slept));
}
#endif

static _Atomic uint64_t g_host_yields;
static void op_host_yield(void)
{
	atomic_fetch_add_explicit(&g_host_yields, 1, memory_order_relaxed);
	(void)UM_SY(SY_YIELD, sched_yield());
}

/* B1 kernel halves (shape B, DESIGN-B 6.4) */
static _Atomic uint64_t g_kb_threads, g_kb_parks, g_kb_wakes, g_kb_timeouts, g_kb_exits;

/* half memory (memory gate): regions 0 pthread stack, 1 own sigaltstack, 2 interposer's sigaltstack, 3 host stack */
#define KBM_N 256
#define KBM_R 4
struct kbm { _Atomic int live; uint64_t lo[KBM_R], len[KBM_R]; };
static struct kbm g_kbm[KBM_N];
static _Atomic uint64_t g_kbm_ex, g_kbm_ex_res[KBM_R], g_kbm_ex_max, g_kbm_ovf;
static uint64_t kbm_res(uint64_t lo, uint64_t len)
{
	unsigned char v[256];   /* 1 MiB of 4 KiB pages per mincore call */
	long pg = sysconf(_SC_PAGESIZE);
	uint64_t a = lo & ~(uint64_t)(pg - 1), e = lo + len, n = 0;
	while (a < e) {
		uint64_t l = e - a < (uint64_t)pg * sizeof(v) ? e - a : (uint64_t)pg * sizeof(v);
		if (mincore((void *)(uintptr_t)a, l, v))
			break;
		for (uint64_t i = 0; i < (l + pg - 1) / pg; i++)
			n += v[i] & 1;
		a += l;
	}
	return n * (uint64_t)pg;
}
static int kbm_add(const uint64_t lo[KBM_R], const uint64_t len[KBM_R])
{
	for (int i = 0; i < KBM_N; i++) {
		int z = 0;
		if (atomic_load(&g_kbm[i].live) == 0 && atomic_compare_exchange_strong(&g_kbm[i].live, &z, 2)) {
			memcpy(g_kbm[i].lo, lo, sizeof(g_kbm[i].lo));
			memcpy(g_kbm[i].len, len, sizeof(g_kbm[i].len));
			atomic_store(&g_kbm[i].live, 1);
			return i;
		}
	}
	atomic_fetch_add(&g_kbm_ovf, 1);
	return -1;
}
static void kbm_exit(int i)
{
	if (i < 0)
		return;
	uint64_t t = 0;
	for (int r = 0; r < KBM_R; r++) {
		uint64_t x = g_kbm[i].len[r] ? kbm_res(g_kbm[i].lo[r], g_kbm[i].len[r]) : 0;
		atomic_fetch_add(&g_kbm_ex_res[r], x);
		t += x;
	}
	uint64_t m = atomic_load(&g_kbm_ex_max);
	while (t > m && !atomic_compare_exchange_weak(&g_kbm_ex_max, &m, t))
		;
	atomic_fetch_add(&g_kbm_ex, 1);
	atomic_store(&g_kbm[i].live, 0);
}
void um_kb_mem_stats(void)
{
	uint64_t n = 0, res[KBM_R] = { 0 }, vir[KBM_R] = { 0 }, mx = 0;
	for (int i = 0; i < KBM_N; i++) {
		if (atomic_load(&g_kbm[i].live) != 1)
			continue;
		uint64_t t = 0;
		for (int r = 0; r < KBM_R; r++) {
			uint64_t x = g_kbm[i].len[r] ? kbm_res(g_kbm[i].lo[r], g_kbm[i].len[r]) : 0;
			res[r] += x;
			vir[r] += g_kbm[i].len[r];
			t += x;
		}
		mx = t > mx ? t : mx;
		n++;
	}
	uint64_t ex = atomic_load(&g_kbm_ex);
	if (!n && !ex)
		return;
	um_log("shape B: half memory: live %llu halves, resident KiB pthread stack %llu altstack %llu interposer altstack %llu "
	       "host stack %llu (max %llu per half; mapped KiB %llu %llu %llu %llu)", (unsigned long long)n,
	       (unsigned long long)(res[0] >> 10), (unsigned long long)(res[1] >> 10), (unsigned long long)(res[2] >> 10),
	       (unsigned long long)(res[3] >> 10), (unsigned long long)(mx >> 10), (unsigned long long)(vir[0] >> 10),
	       (unsigned long long)(vir[1] >> 10), (unsigned long long)(vir[2] >> 10), (unsigned long long)(vir[3] >> 10));
	um_log("shape B: half memory: exited %llu halves, resident KiB at exit pthread stack %llu altstack %llu interposer "
	       "altstack %llu host stack %llu (max %llu per half), untracked %llu", (unsigned long long)ex,
	       (unsigned long long)(atomic_load(&g_kbm_ex_res[0]) >> 10), (unsigned long long)(atomic_load(&g_kbm_ex_res[1]) >> 10),
	       (unsigned long long)(atomic_load(&g_kbm_ex_res[2]) >> 10), (unsigned long long)(atomic_load(&g_kbm_ex_res[3]) >> 10),
	       (unsigned long long)(atomic_load(&g_kbm_ex_max) >> 10), (unsigned long long)atomic_load(&g_kbm_ovf));
}
struct kb_start { void (*fn)(void *); void *arg; };

static void *kb_thread_main(void *a)
{
	struct kb_start st = *(struct kb_start *)a;
	free(a);
	/* created from a vCPU thread: not an interrupt target (the vCPU IRQ / iret signals stay blocked here) */
	sigset_t s;
	sigemptyset(&s);
	sigaddset(&s, g_sig_irq);
	sigaddset(&s, g_sig_iret);
	pthread_sigmask(SIG_BLOCK, &s, NULL);
	stack_t ss, prev = { .ss_flags = SS_DISABLE };
	sigaltstack(NULL, &prev);
	ss.ss_sp = mmap(NULL, ALTSTACK_SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	ss.ss_size = ALTSTACK_SIZE;
	ss.ss_flags = 0;
	if (ss.ss_sp == MAP_FAILED || sigaltstack(&ss, NULL))
		um_host_abort("kernel half: sigaltstack failed");
	um_hstack_thread_init(); /* the kernel thread calls hostops from its 16 KiB kernel stack, as on a vCPU */
	uint64_t mlo[KBM_R] = { 0 }, mlen[KBM_R] = { 0 }, hlo, htop;
	pthread_attr_t ma;
	void *sa;
	size_t sz;
	if (!pthread_getattr_np(pthread_self(), &ma)) {
		if (!pthread_attr_getstack(&ma, &sa, &sz))
			mlo[0] = (uint64_t)(uintptr_t)sa, mlen[0] = sz;
		pthread_attr_destroy(&ma);
	}
	mlo[1] = (uint64_t)(uintptr_t)ss.ss_sp, mlen[1] = ALTSTACK_SIZE;
	if (!(prev.ss_flags & SS_DISABLE))
		mlo[2] = (uint64_t)(uintptr_t)prev.ss_sp, mlen[2] = prev.ss_size;
	um_hstack_bounds(&hlo, &htop);
	mlo[3] = hlo, mlen[3] = htop - hlo;
	int mi = kbm_add(mlo, mlen);
	st.fn(st.arg);
	kbm_exit(mi);
	/* the kernel thread terminated or moved to a vCPU; this thread holds no slot */
	um_hstack_thread_fini();
	stack_t off = { .ss_flags = SS_DISABLE };
	if (!sigaltstack(&off, NULL))
		munmap(ss.ss_sp, ALTSTACK_SIZE);
	atomic_fetch_add_explicit(&g_kb_exits, 1, memory_order_relaxed);
	return NULL;
}

static int op_kb_thread_create(void (*fn)(void *), void *arg)
{
	struct kb_start *st = malloc(sizeof(*st));
	if (!st)
		return ENOMEM;
	st->fn = (void (*)(void *))(uintptr_t)um_pac_strip((uint64_t)(uintptr_t)fn);
	st->arg = arg;
	pthread_t t;
	pthread_attr_t at;
	pthread_attr_init(&at);
	pthread_attr_setstacksize(&at, 64 * 1024);
	pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
	int rc = pthread_create(&t, &at, kb_thread_main, st);
	pthread_attr_destroy(&at);
	if (rc) {
		free(st);
		return rc;
	}
	pthread_setname_np(t, "um-kb");
	atomic_fetch_add_explicit(&g_kb_threads, 1, memory_order_relaxed);
	return 0;
}

/* inproc: the half of a thread whose address space as is a guest process: its host thread is made there */
static int op_kb_thread_create_as(void (*fn)(void *), void *arg, um_as_t as)
{
	const int rc = um_skas_ip_thread(as, (void (*)(void *))(uintptr_t)um_pac_strip((uint64_t)(uintptr_t)fn), arg);
	if (!rc)
		atomic_fetch_add_explicit(&g_kb_threads, 1, memory_order_relaxed);
	return rc;
}

uint32_t um_ip_lose, um_ip_nocheck;           /* tests, set at startup (inproc.c) */
_Atomic uint64_t um_ip_lost, um_ip_late;      /* wakes dropped on purpose; wakes found by the re-check */
static int op_kb_futex_wait(volatile uint32_t *word, uint32_t val, uint64_t deadline)
{
	if (t_cpu != UINT32_MAX && t_cpu >= g_ncpus)
		um_host_abort("kernel half: kb_futex_wait while holding a slot");
	atomic_fetch_add_explicit(&g_kb_parks, 1, memory_order_relaxed);
	if (__atomic_load_n(word, __ATOMIC_SEQ_CST) != val)
		return 0;
	if (um_ip_on)   /* fast mode only; folded away elsewhere */
		um_ip_out();
	if (um_ip_on && um_ip_self) {
		/* the kernel's 1 s backstop against a lost wake stays here: going back each time would touch kernel code and
		   data, keep the process from counting as idle and fill its page tables again. 1 s ten times, then 10 s */
		int late = 0;
		for (unsigned k = 0; __atomic_load_n(word, __ATOMIC_SEQ_CST) == val; k++) {
			const uint64_t d = um_now_ns() + (k < 10 ? 1000000000ull : 10000000000ull);
			futex_wait_until((_Atomic uint32_t *)(uintptr_t)word, val, um_ip_nocheck ? UINT64_MAX : d);
			late = !um_ip_nocheck && um_now_ns() >= d;
		}
		um_ip_in();   /* um_ip_on here */
		if (late)
			atomic_fetch_add_explicit(&um_ip_late, 1, memory_order_relaxed);
		return late;                          /* the kernel counts it: work found by the deadline, not by a wake */
	}
	futex_wait_until((_Atomic uint32_t *)(uintptr_t)word, val, deadline);
	if (um_ip_on)
		um_ip_in();
	if (__atomic_load_n(word, __ATOMIC_SEQ_CST) == val && deadline != UINT64_MAX && um_now_ns() >= deadline) {
		atomic_fetch_add_explicit(&g_kb_timeouts, 1, memory_order_relaxed);
		return 1;
	}
	return 0;
}

static void op_kb_futex_wake(volatile uint32_t *word, uint32_t n)
{
	const uint64_t k = atomic_fetch_add_explicit(&g_kb_wakes, 1, memory_order_relaxed);
	if (um_ip_lose && k % um_ip_lose == um_ip_lose - 1) {
		atomic_fetch_add_explicit(&um_ip_lost, 1, memory_order_relaxed);
		return;
	}
	/* same flag rule as futex(), which the waiter (op_kb_futex_wait) uses: private unless fast mode */
	const int op = um_ip_on ? FUTEX_WAKE : FUTEX_WAKE | FUTEX_PRIVATE_FLAG;
	(void)UM_SY(SY_KBWAKE, syscall(SYS_futex, (uint32_t *)(uintptr_t)word, op, (int)(n > INT32_MAX ? INT32_MAX : n), NULL, NULL, 0));
}

/* B2 user halves (DESIGN-B 12.3): the backend's no-spin uthread_run (skas: um_skas_uthread_run_nospin) */
static _Atomic(int64_t (*)(um_uthread_t, struct um_uregs *, struct um_uevent *)) g_urun_b;
static _Atomic uint64_t g_urun_b_calls;
void um_slots_set_urun_b(int64_t (*fn)(um_uthread_t, struct um_uregs *, struct um_uevent *)) { atomic_store(&g_urun_b, fn); }
static _Atomic(uint64_t (*)(um_uthread_t)) g_ucpu;
static void (*g_ucpu_stats)(uint64_t out[4]);
void um_slots_set_ucpu(uint64_t (*fn)(um_uthread_t t), void (*stats)(uint64_t out[4]))
{
	g_ucpu_stats = stats;
	atomic_store(&g_ucpu, fn);
}

static int64_t op_uthread_run_b(um_uthread_t t, struct um_uregs *regs, struct um_uevent *ev, uint32_t flags)
{
	(void)flags;
	int64_t (*fn)(um_uthread_t, struct um_uregs *, struct um_uevent *) = atomic_load(&g_urun_b);
	if (t_cpu != UINT32_MAX && t_cpu >= g_ncpus)
		um_host_abort("uthread_run_b while holding a slot");
	if (!fn)
		um_host_abort("uthread_run_b: the user backend registered no no-spin run");
	atomic_fetch_add_explicit(&g_urun_b_calls, 1, memory_order_relaxed);
	return fn(t, regs, ev);
}

/* A2 (hostops_b.h uthread_cpu_ns) */
static uint64_t op_uthread_cpu_ns(um_uthread_t t)
{
	uint64_t (*fn)(um_uthread_t) = atomic_load(&g_ucpu);
	return fn ? fn(t) : UINT64_MAX;
}

static void op_set_slot_entry(void (*fn)(uint32_t, uint32_t))
{
	atomic_store(&g_slot_entry, (void (*)(uint32_t, uint32_t))(uintptr_t)um_pac_strip((uint64_t)(uintptr_t)fn));
}

static struct um_slot_ops_b1 g_slot_ops = {   /* P-SB0 struct um_slot_ops, then the B1 fields (hostops_b.h) */
	.size = sizeof(struct um_slot_ops_b1),
	.slot_claim = op_slot_claim,
	.slot_release = op_slot_release,
	.set_slot_entry = op_set_slot_entry,
	.host_yield = op_host_yield,
	.kb_thread_create = op_kb_thread_create,
	.kb_futex_wait = op_kb_futex_wait,
	.kb_futex_wake = op_kb_futex_wake,
	.uthread_run_b = op_uthread_run_b,
	.slot_keep = op_slot_keep,
	.slot_reclaim = op_slot_reclaim,
	.uthread_cpu_ns = op_uthread_cpu_ns,
};

/* bootext.c: the um_boot_ext slot fields; 0 slots = shape B off */
uint32_t um_slots_n(void) { return g_nslots > g_ncpus ? g_nslots : 0; }
uint32_t um_slots_allow(void) { return g_allow; }
const struct um_slot_ops *um_slots_ops(void)
{
	if (um_ip_on) {
		g_slot_ops.ip_as_create = um_skas_ip_as_create;
		g_slot_ops.ip_as_create2 = um_skas_ip_as_create2;
		g_slot_ops.ip_as_own = um_skas_ip_as_own;
		/* joint tree (coordinator): the test ops self_cpu, self_slept, self_lk, ip_heap_probe and fs_maps stay NULL
		   unless this is a test build (-DUM_IP_TESTOPS; UM_SYCPU still fills the first three) */
#if defined(UM_SYCPU) || defined(UM_IP_TESTOPS)
		g_slot_ops.self_cpu = op_self_cpu;
		g_slot_ops.self_slept = op_self_slept;
		g_slot_ops.self_lk = op_self_lk;
#endif
		g_slot_ops.kb_thread_create_as = op_kb_thread_create_as;
		g_slot_ops.ip_kmem_unmap_lazy = um_kmem_unmap_lazy;
		g_slot_ops.ip_heap_region = um_ip_heap_region;
#ifdef UM_IP_TESTOPS
		g_slot_ops.ip_heap_probe = um_ip_heap_probe;
#endif
		g_slot_ops.ip_kmem_map_wait = um_ip_map_wait;
		g_slot_ops.ip_self = um_skas_ip_self;
		g_slot_ops.ucopy_range = um_ip_ucopy_range;
#ifdef UM_SKAS_HOSTED                   /* else they stay NULL: the kernel then has no host-owned memory */
		g_slot_ops.ip_as_clone = um_skas_ip_as_clone;
		g_slot_ops.hosted_unshared = um_skas_hosted_unshared;
		g_slot_ops.hosted_advise = um_skas_hosted_advise;
		g_slot_ops.hosted_lazy = um_skas_hosted_lazy;
		g_slot_ops.hosted_take = um_skas_hosted_take;
		g_slot_ops.hosted_give = um_skas_hosted_give;
		g_slot_ops.hosted_present = um_skas_hosted_present;
		g_slot_ops.hosted_pages = um_skas_hosted_pages;
		g_slot_ops.mapped_present = um_skas_mapped_present;
		g_slot_ops.hosted_fold = um_skas_hosted_fold;
		g_slot_ops.hand_give = um_skas_hand_give;
		g_slot_ops.hosted_anon = um_skas_hosted_anon;
		g_slot_ops.fs_open = um_skas_fs_open;
		g_slot_ops.fs_close = um_skas_fs_close;
#ifdef UM_IP_TESTOPS
		g_slot_ops.fs_maps = um_skas_fs_maps;
#endif
#endif
	}
	return (const struct um_slot_ops *)(const void *)&g_slot_ops;
}

void um_slots_stats(void)
{
	if (g_nslots <= g_ncpus)
		return;
	um_log("shape B: slots %u (vCPUs %u) allow %u: claims %llu calls %llu none %llu waits %llu", g_nslots, g_ncpus,
	       g_allow, (unsigned long long)atomic_load(&g_slot_claims), (unsigned long long)atomic_load(&g_slot_calls),
	       (unsigned long long)atomic_load(&g_slot_none),
	       (unsigned long long)(atomic_load(&g_slot_waits[0]) + atomic_load(&g_slot_waits[1])));
	um_log("shape B: keep (native step 1): keeps %llu reclaims %llu steals %llu",
	       (unsigned long long)atomic_load(&g_slot_keeps), (unsigned long long)atomic_load(&g_slot_reclaims),
	       (unsigned long long)atomic_load(&g_slot_steals));
	for (int c = 0; c < 2; c++) {
		uint64_t w = atomic_load(&g_slot_waits[c]);
		um_log("shape B: %s waits %llu sleeps %llu avg_us %llu max_us %llu", c ? "locked" : "ordinary",
		       (unsigned long long)w, (unsigned long long)atomic_load(&g_slot_sleeps[c]),
		       (unsigned long long)(w ? atomic_load(&g_slot_sumwait[c]) / w / 1000 : 0),
		       (unsigned long long)(atomic_load(&g_slot_maxwait[c]) / 1000));
	}
	for (int c = 0; c < 2; c++) {
		uint64_t h[UM_WHIST], n = 0, q[3] = {0, 0, 0}, acc = 0;
		static const uint64_t pm[3] = {500, 900, 990};
		int top = 0, qi = 0;
		char buf[512];
		size_t o = 0;
		for (int k = 0; k < UM_WHIST; k++) {
			h[k] = atomic_load(&g_slot_whist[c][k]);
			n += h[k];
			if (h[k])
				top = k;
		}
		if (!n)
			continue;
		for (int k = 0; k < UM_WHIST && qi < 3; k++) {
			acc += h[k];
			while (qi < 3 && acc * 1000 >= n * pm[qi])
				q[qi++] = 1ull << k;
		}
		for (int k = 0; k <= top && o < sizeof buf - 24; k++)
			o += (size_t)snprintf(buf + o, sizeof buf - o, " %llu", (unsigned long long)h[k]);
		um_log("shape B: %s wait hist n %llu p50_us %llu p90_us %llu p99_us %llu (bucket upper bounds; log2 us):%s",
		       c ? "locked" : "ordinary", (unsigned long long)n, (unsigned long long)q[0], (unsigned long long)q[1],
		       (unsigned long long)q[2], buf);
	}
	um_log("shape B: slot wakes %s: ordinary %llu sent %llu saved, locked %llu sent %llu saved; sent again after an old one %llu; waiters that looked by themselves %llu, found one %llu", g_slot_wake1 ? "one at a time" : "each time",
	       (unsigned long long)atomic_load(&g_slot_wk[0]), (unsigned long long)atomic_load(&g_slot_wskip[0]),
	       (unsigned long long)atomic_load(&g_slot_wk[1]), (unsigned long long)atomic_load(&g_slot_wskip[1]),
	       (unsigned long long)(atomic_load(&g_slot_wold[0]) + atomic_load(&g_slot_wold[1])), (unsigned long long)atomic_load(&g_slot_looks), (unsigned long long)atomic_load(&g_slot_late));
	um_log("shape B: host_yield calls %llu", (unsigned long long)atomic_load(&g_host_yields));
	um_log("shape B: kernel halves: %llu host threads (%llu exited), %llu parks, %llu wakes, %llu park deadlines",
	       (unsigned long long)atomic_load(&g_kb_threads), (unsigned long long)(atomic_load(&g_kb_exits) + (um_ip_on ? um_ip_threads_ended() : 0)),
	       (unsigned long long)atomic_load(&g_kb_parks), (unsigned long long)atomic_load(&g_kb_wakes),
	       (unsigned long long)atomic_load(&g_kb_timeouts));
	um_log("shape B: user halves: %llu uthread_run_b calls", (unsigned long long)atomic_load(&g_urun_b_calls));
	um_kb_mem_stats();
	if (g_ucpu_stats) {
		uint64_t u[4];
		g_ucpu_stats(u);
		if (u[0])
			um_log("shape B: uthread_cpu_ns: %llu calls, %llu schedstat fds opened, %llu open failures, %llu open now",
			       (unsigned long long)u[0], (unsigned long long)u[1], (unsigned long long)u[2], (unsigned long long)u[3]);
	}
	if (g_stress_threads)
	{
		uint64_t t0 = atomic_load(&g_stress_t0_ns), t1 = atomic_load(&g_stress_t1_ns);
		um_log("shape B: slot stress: %u of %u threads done, %llu entries, reserved mask 0x%llx, cpu_ms %llu wall_ms %llu",
		       atomic_load(&g_stress_done), g_stress_threads, (unsigned long long)atomic_load(&g_stress_calls),
		       (unsigned long long)g_slot_resmask, (unsigned long long)(atomic_load(&g_stress_cpu_ns) / 1000000),
		       (unsigned long long)(t1 > t0 ? (t1 - t0) / 1000000 : 0));
	}
}

int um_cpus_init(uint32_t ncpus, uint64_t stack)
{
	g_ncpus = ncpus;
	g_nslots = ncpus;
	const char *sb = getenv("XNU_UM_SHAPE_B");
	if (sb && atoi(sb) > 0) {
		/* allowance: read once at boot. K default: min(64, max(16, 4 x allowance)), XNU_UM_SLOTS=N overrides;
		   at least ncpus + 1 */
		const uint32_t allow = host_allow_cpus();
		const char *w1 = getenv("XNU_UM_SLOT_WAKE1");
		g_slot_wake1 = w1 && *w1 == '1';
		const char *k = getenv("XNU_UM_SLOTS");
		uint32_t n = 4 * allow < 16 ? 16 : 4 * allow;
		if (k && atoi(k) > 0)
			n = (uint32_t)atoi(k);
		if (n > UM_MAX_CPUS)
			n = UM_MAX_CPUS;
#if defined(__aarch64__)
		if (n > 32)
			n = 32;                 /* MAX_CPUS of the arm64 kernel; more slots than that and it uses none */
#endif
		if (n > ncpus) {
			g_nslots = n;
			g_allow = allow;
			uint64_t m = (n == 64 ? ~0ull : (1ull << n) - 1) & ~((1ull << ncpus) - 1);
			atomic_store(&g_slot_free, m);
			if (n - ncpus > UM_SLOT_RESERVE)   /* the top R slots; ordinary claims keep at least one */
				g_slot_resmask = m & ~((n - UM_SLOT_RESERVE == 64 ? ~0ull : (1ull << (n - UM_SLOT_RESERVE)) - 1));
			const char *st = getenv("XNU_UM_SLOT_STRESS"), *sn = getenv("XNU_UM_SLOT_STRESS_N");
			if (st && atoi(st) > 0) {
				g_stress_threads = (uint32_t)atoi(st);
				g_stress_iters = sn && atoi(sn) > 0 ? (uint32_t)atoi(sn) : 20000;
			}
			um_log("shape B: %u slots, %u vCPUs, host allowance %u CPUs", n, ncpus, g_allow);
		}
	}
	if (stack)
		g_vcpu_stack = stack;
	size_t sz = sizeof(struct um_cpu_shared) * g_nslots;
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
	pid_refresh();
	static int atf;
	if (!atf++)
		pthread_atfork(NULL, NULL, pid_refresh);
	const char *tsl = getenv("XNU_UM_TMR_SLICE_NS"), *tsk = getenv("XNU_UM_TMR_SLACK");
	g_tslice_ns = tsl ? (uint32_t)strtoul(tsl, NULL, 0) : 0;
	g_tslack = tsk && atoi(tsk) > 0;
	const char *ns = getenv("XNU_UM_TMR_NOSIG");
	g_nosig = ns && atoi(ns) > 0;
	const char *tl = getenv("XNU_UM_TMRLAT");
	if (tl && atoi(tl) > 0) {
		g_tl = 1;
		g_tl_every = (uint64_t)atoi(tl) * 1000000000ull;
		fprintf(stderr, "xnu-um: XNU_UM_TMRLAT: timer-delivery histograms every %llu s\n", g_tl_every / 1000000000ull);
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
	/* one more sent than taken: in flight at the halt if it was sent just before the end, lost if long before */
	const uint64_t end = um_now_ns();
	for (uint32_t i = 0; i < g_ncpus; i++) {
		const uint64_t s = atomic_load(&g_vcpu[i].kick_t), t = atomic_load(&g_vcpu[i].taken_t);
		if (atomic_load(&g_vcpu[i].started) && s)
			um_log("vCPU %u: last kick sent %lld us before the end, last taken %lld us before the end%s", i,
			       (long long)(end - s) / 1000, t ? (long long)(end - t) / 1000 : -1ll,
			       atomic_load(&g_vcpu[i].kicked) ? "; one is still on its way" : "");
	}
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
