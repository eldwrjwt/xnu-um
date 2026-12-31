/*
 * xnu-um: shape D, released user threads (scratch nthreads PROTOTYPE; DESIGN-D.md, docs/NATIVE-VM.md T0).
 *
 * Boot-arg um_user_release=1 (default 0 = off, today's behaviour) with a host that has the P-D1 ops
 * (XNU_UM_SKAS_ASYNC=1): when a thread returns to user mode the vCPU calls uthread_run2 with a short linger; if the
 * user run outlasts it, the host releases the stub thread (it keeps running on a Linux CPU) and this module blocks the
 * kernel thread on its slot, so the vCPU runs other threads (or idles). The stub's next trap posts to the host queue;
 * the host raises the uevq line; um_urel_intr pops the cookies (slot addresses) and wakes the threads, which collect
 * their event on whatever vCPU they run on and dispatch it as usual.
 *
 * Waits are THREAD_ABORTSAFE (psignal / thread_abort wake them: the thread then interrupts its stub and takes the AST
 * at the next return to user) and THREAD_WAIT_NOREPORT (a released thread is running, not blocked: the workqueue and
 * other wait observers must not see it as blocked). A periodic timeout (um_user_rel_tick_ms, 10) catches ASTs that do
 * not abort a wait (thread_suspend's AST_APC, task suspension).
 *
 * v0 limit (see DESIGN-D.md §6): the kernel thread keeps its kernel stack while released (no continuation yet).
 * The user time while released (host-measured, collect's user_ns) is credited by um_urel_credit.
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#include <mach/mach_types.h>
#include <kern/kern_types.h>
#include <kern/thread.h>
#include <kern/task.h>
#include <kern/ast.h>
#include <kern/sched_prim.h>
#include <kern/simple_lock.h>
#include <kern/startup.h>
#include <kern/clock.h>
#include <kern/misc_protos.h>
#include <kern/ledger.h>
#include <pexpert/pexpert.h>
#include "um_private.h"
#include "um_hostops_d.h"
#include "um_urel.h"

static TUNABLE(uint32_t, um_user_release, "um_user_release", 0);
static TUNABLE(uint32_t, um_user_linger_us, "um_user_linger_us", 30);
static TUNABLE(uint32_t, um_user_rt_sync, "um_user_rt_sync", 1);
static TUNABLE(uint32_t, um_user_rel_tick_ms, "um_user_rel_tick_ms", 10);
static TUNABLE(uint32_t, um_user_nice, "um_user_nice", 1);
static TUNABLE(uint32_t, um_user_nice_base, "um_user_nice_base", 0);
/* background bucket: 0 = SCHED_OTHER nice 19 (default: Linux still gives it ~1.5% of a busy CPU, as Darwin's
   throttled bands make progress), 1 = SCHED_IDLE (weight 3: a background thread starved for seconds under load) */
static TUNABLE(uint32_t, um_user_bg_idle, "um_user_bg_idle", 0);
static TUNABLE(uint32_t, um_user_rel_max, "um_user_rel_max", 0);   /* 0: no cap; UINT32_MAX: the vCPU count */
/* a recall waits for its target to be scheduled on a vCPU (to collect from its stub): run it at a floor of 31 meanwhile
   (TH_SFLAG_WAITQ_PROMOTED, MINPRI_WAITQ) so a background target does not keep a foreground recaller waiting (bit 0).
   Bit 1: a stop puts the target's stub at nice 0 before the collect kick (a SCHED_IDLE stub under host load waited
   ~100 ms for a host CPU to take the kick); the next run sets its QoS nice again.
   Bit 2: the recaller hands its vCPU to the target when the target is runnable (thread_handoff_deallocate), so it
   does not wait behind equal-priority threads (held runs under run tokens: kill9_reap 34.8 vs 1.4 ms). */
static TUNABLE(uint32_t, um_user_recall_boost, "um_user_recall_boost", 7);
static uint32_t um_urel_max;
static _Atomic int32_t um_urel_nrun;

void
um_urel_running(int delta)
{
	__c11_atomic_fetch_add(&um_urel_nrun, delta, __ATOMIC_RELAXED);
}

bool um_urel_on;
static uint32_t um_urel_line;
static _Atomic uint32_t um_urel_init_state;   /* 0 = not yet, 1 = in progress, 2 = done */
SIMPLE_LOCK_DECLARE(um_urel_lock, 0);

uint64_t um_urel_stat[UM_UREL_NSTAT];

static inline void
um_urel_count(uint32_t i)
{
	__c11_atomic_fetch_add((_Atomic uint64_t *)&um_urel_stat[i], 1, __ATOMIC_RELAXED);
}

void
um_urel_note(uint32_t i)
{
	if (i < UM_UREL_NSTAT) {
		um_urel_count(i);
	}
}

/* uevq line (interrupt context): wake the threads whose released stub posted an event */
static void
um_urel_intr(void *refcon __unused, uint32_t line __unused)
{
	uint64_t ck[32];
	uint32_t n;

	um_urel_count(UM_UREL_INTRS);
	do {
		n = UM_OPS_D->uevq_pop(ck, 32);
		for (uint32_t i = 0; i < n; i++) {
			struct um_urel_slot *s = (struct um_urel_slot *)(uintptr_t)ck[i];

			if (s == NULL) {
				continue;
			}
			simple_lock(&um_urel_lock, LCK_GRP_NULL);
			s->ready = 1;
			if (s->waiting) {
				s->waiting = 0;
				(void)thread_wakeup_one((event_t)s);
			}
			simple_unlock(&um_urel_lock);
			um_urel_count(UM_UREL_POPS);
		}
	} while (n == 32);
}

/* once, at boot (thread context, interrupts on) */
void
um_urel_init(void)
{
	uint32_t z = 0;

	if (__c11_atomic_load(&um_urel_init_state, __ATOMIC_ACQUIRE) == 2 ||
	    !__c11_atomic_compare_exchange_strong(&um_urel_init_state, &z, 1, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
		return;
	}
	if (um_user_release != 0) {
		uint32_t line = 0;
		int64_t r = -1;

		if (!um_hostop_d_present() || UM_OPS_D->uevq_open == NULL || UM_OPS_D->uthread_run2 == NULL ||
		    UM_OPS_D->uthread_collect == NULL || UM_OPS_D->uevq_pop == NULL) {
			printf("xnu-um: um_user_release=%u: the host has no shape D ops (XNU_UM_SKAS_ASYNC=1, ring mode): off\n",
			    um_user_release);
		} else if ((r = UM_OPS_D->uevq_open(&line)) != 0) {
			printf("xnu-um: um_user_release: uevq_open failed (%lld): off\n", r);
		} else if (um_irq_register(line, um_urel_intr, NULL) != 0) {
			printf("xnu-um: um_user_release: irq line %u busy: off\n", line);
		} else {
			um_urel_line = line;
			um_urel_max = um_user_rel_max == UINT32_MAX ? (uint32_t)machine_info.max_cpus : um_user_rel_max;
			__c11_atomic_thread_fence(__ATOMIC_SEQ_CST);
			um_urel_on = true;
			printf("xnu-um: shape D on: released user threads (linger %u us, rt %s, tick %u ms, irq line %u, "
			    "at most %u at once)\n", um_user_linger_us, um_user_rt_sync ? "synchronous" : "released",
			    um_user_rel_tick_ms, line, um_urel_max);
		}
	}
	__c11_atomic_store(&um_urel_init_state, 2, __ATOMIC_RELEASE);
}
/* kernel_bootstrap_thread, before the first user thread (printf needs interrupts on: not from um_user_loop) */
STARTUP(EARLY_BOOT, STARTUP_RANK_LAST, um_urel_init);

extern void recount_add_user_time(thread_t thread, uint64_t time_mach);   /* um_w_recount.c */

/* the user time a released thread ran on a host CPU: recount (so sched_usage decays it) and the cpu_time ledgers */
void
um_urel_credit(thread_t th, uint64_t user_ns)
{
	uint64_t abs;

	if (user_ns == 0) {
		return;
	}
	nanoseconds_to_absolutetime(user_ns, &abs);
	recount_add_user_time(th, abs);
	ledger_credit(th->t_ledger, task_ledgers.cpu_time, (ledger_amount_t)abs);
	ledger_credit(th->t_threadledger, thread_ledgers.cpu_time, (ledger_amount_t)abs);
	__c11_atomic_fetch_add((_Atomic uint64_t *)&um_urel_stat[UM_UREL_USER_NS], user_ns, __ATOMIC_RELAXED);
}

/* UINT64_MAX = run synchronously (uthread_run); else the linger for uthread_run2 */
uint64_t
um_urel_linger(thread_t th)
{
	if (!um_urel_on) {
		return UINT64_MAX;
	}
	if (__improbable((th->state & TH_SUSP) != 0)) {
		return UINT64_MAX;      /* thread_stop in progress: run on the vCPU, where it can see us */
	}
	if (um_user_rt_sync && th->sched_mode == TH_MODE_REALTIME) {
		um_urel_count(UM_UREL_RTSYNC);
		return UINT64_MAX;
	}
	if (um_urel_max != 0 && __c11_atomic_load(&um_urel_nrun, __ATOMIC_RELAXED) >= (int32_t)um_urel_max) {
		um_urel_count(UM_UREL_CAPPED);
		return UINT64_MAX;      /* enough user code on host CPUs already: this one runs on its vCPU */
	}
	return (uint64_t)um_user_linger_us * 1000ull;
}

/*
 * The host nice for th's user code under D. XNU picks threads by priority only for vCPUs; a released thread's user
 * code is scheduled by Linux, so its QoS goes with it as a nice (coordinator 2026-12-24: a background spinner must not
 * starve a user-interactive one). Buckets on max(base_pri, sched_pri) (sched_pri: turnstile and kernel promotions):
 * default (31) and above 0, utility / suppressed (20..30) 5, 5..19 10, background / maintenance / throttled (<= 4) 19
 * (um_user_bg_idle=1: 20 = SCHED_IDLE; coordinator: SCHED_IDLE starves, Darwin only throttles). A throttled thread that holds a user lock someone pushes on
 * is promoted (sched_pri): its next kernel entry or the tick (um_urel_block, nice_tick) moves it out of SCHED_IDLE.
 * Boot-arg um_user_nice=0: every stub stays at nice 0; um_user_nice_base=N adds N to the nice buckets (cap 19).
 */
static int
um_urel_nice_bucket(thread_t th)
{
	int p;

	p = th->sched_pri > th->base_pri ? th->sched_pri : th->base_pri;
	if (p >= BASEPRI_DEFAULT) {
		return 0;
	}
	if (p >= BASEPRI_UTILITY) {
		return 5;
	}
	if (p > MAXPRI_THROTTLE) {
		return 10;
	}
	return 20;
}

int
um_urel_stop_nice(void)
{
	return um_urel_on && (um_user_recall_boost & 2) != 0;
}

int
um_urel_nice(thread_t th)
{
	int n;

	if (!um_urel_on || !um_user_nice || UM_OPS_D->uthread_set_nice == NULL) {
		return -1;
	}
	n = um_urel_nice_bucket(th);
	if (n == 20) {
		return um_user_bg_idle ? 20 : 19;   /* 20: SCHED_IDLE */
	}
	n += (int)um_user_nice_base;
	return n > 19 ? 19 : n;
}

/*
 * Block the released thread until its slot is popped, the wait is aborted, or the tick passes.
 * Returns UM_UREL_W_EVENT (popped: collect without waiting), UM_UREL_W_STOP (aborted, or an AST/suspension is
 * pending: interrupt the stub and collect), or UM_UREL_W_AGAIN (tick, nothing to do: block again).
 * Interrupts must be enabled.
 */
int
um_urel_block(thread_t th, struct um_urel_slot *s)
{
	spl_t x;
	wait_result_t wr;
	uint32_t ready, stop;

	x = splsched();
	simple_lock(&um_urel_lock, LCK_GRP_NULL);
	if (s->ready) {
		s->ready = 0;
		simple_unlock(&um_urel_lock);
		splx(x);
		um_urel_count(UM_UREL_NOBLOCK);
		return UM_UREL_W_EVENT;
	}
	/* a recall (thread_wait / thread_stop, um_urel_recall) or a per-thread AST posted before we got here */
	if (s->stop || (thread_ast_get(th) & AST_PER_THREAD) != 0) {
		s->stop = 0;
		um_urel_recall_seen(s, 0);
		simple_unlock(&um_urel_lock);
		splx(x);
		um_urel_count(UM_UREL_PRESTOP);
		return UM_UREL_W_STOP;
	}
	s->waiting = 1;
	(void)assert_wait_timeout((event_t)s, THREAD_ABORTSAFE | THREAD_WAIT_NOREPORT,
	    um_user_rel_tick_ms ? um_user_rel_tick_ms : 10, NSEC_PER_MSEC);
	simple_unlock(&um_urel_lock);
	splx(x);
	um_urel_count(UM_UREL_BLOCKS);
	wr = thread_block(THREAD_CONTINUE_NULL);
	x = splsched();
	simple_lock(&um_urel_lock, LCK_GRP_NULL);
	ready = s->ready;
	stop = s->stop;
	s->ready = 0;
	s->stop = 0;
	s->waiting = 0;
	if (stop) {
		um_urel_recall_seen(s, 0);
	}
	simple_unlock(&um_urel_lock);
	splx(x);
	if (stop) {
		um_urel_count(UM_UREL_RECALLED);
		return UM_UREL_W_STOP;  /* collect with WAIT: an event that is already there is taken as is */
	}
	if (ready) {
		return UM_UREL_W_EVENT;
	}
	if (wr == THREAD_TIMED_OUT) {
		um_urel_count(UM_UREL_TICKS);
		if ((thread_ast_get(th) & AST_PER_THREAD) != 0 || th->suspend_count != 0 ||
		    get_threadtask(th)->suspend_count != 0) {
			um_urel_count(UM_UREL_TICKSTOP);
			return UM_UREL_W_STOP;
		}
		/* promoted while released (its stub runs at a higher nice than it now should): bring it back to fix that */
		int nice = um_urel_nice(th);
		if (nice >= 0 && (uint32_t)nice < s->nice) {
			um_urel_count(UM_UREL_NICE_TICK);
			return UM_UREL_W_STOP;
		}
		return UM_UREL_W_AGAIN;
	}
	if (wr == THREAD_AWAKENED) {
		/* a wakeup on our event without ready: a stale pop for an earlier release (it was collected) */
		um_urel_count(UM_UREL_SPURIOUS);
		return UM_UREL_W_AGAIN;
	}
	um_urel_count(UM_UREL_ABORTS);
	return UM_UREL_W_STOP;
}

/*
 * Recall (coordinator 2026-12-24: thread_suspend + thread_get_state must not wait for the tick). `released` is 1
 * from just before uthread_run2 until the event is collected (um_urel_set_released). thread_wait / thread_stop
 * (um_w_sched_prim.c) call um_urel_recall for their target first: if it may be running user code with no vCPU, mark
 * it stopped, wake it if it is blocked (it then interrupts its stub: collect UM_COLLECT_WAIT), and wait until its user
 * state is back in its saved state. Stock thread_wait / thread_stop then see an ordinary kernel thread: it is on a CPU
 * or runnable in the kernel with AST_APC pending (suspend), so it cannot run user code before the caller is done.
 * Dekker on released / recallers: the thread stores released = 0 then reads recallers; the recaller stores
 * recallers + 1 then reads released (both seq_cst; the wakeup itself is under um_urel_lock).
 */
static void
um_urel_unboost(thread_t th, struct um_urel_slot *s)
{
	if (__c11_atomic_exchange((_Atomic uint32_t *)&s->boosted, 0, __ATOMIC_SEQ_CST) != 0) {
		spl_t x = splsched();

		thread_lock(th);
		if ((th->sched_flags & TH_SFLAG_WAITQ_PROMOTED) != 0) {
			sched_thread_unpromote_reason(th, TH_SFLAG_WAITQ_PROMOTED, 0);
		}
		thread_unlock(th);
		splx(x);
	}
}

/* the target of a pending recall: it saw it (collected = 0) or its collect returned (1); stamps for the phases */
void
um_urel_recall_seen(struct um_urel_slot *s, int collected)
{
	if (__c11_atomic_load((_Atomic uint32_t *)&s->recallers, __ATOMIC_RELAXED) == 0) {
		return;
	}
	if (collected) {
		s->t_coll = mach_absolute_time();
	} else if (s->t_wake == 0) {
		s->t_wake = mach_absolute_time();
	}
}

void
um_urel_set_released(struct um_urel_slot *s, uint32_t on)
{
	if (on) {
		__c11_atomic_store((_Atomic uint32_t *)&s->released, 1, __ATOMIC_SEQ_CST);
		return;
	}
	__c11_atomic_store((_Atomic uint32_t *)&s->released, 0, __ATOMIC_SEQ_CST);
	um_urel_unboost(current_thread(), s);   /* the boost ends before the thread returns to user mode */
	if (__c11_atomic_load((_Atomic uint32_t *)&s->recallers, __ATOMIC_SEQ_CST) != 0) {
		spl_t x = splsched();

		simple_lock(&um_urel_lock, LCK_GRP_NULL);
		s->stop = 0;
		(void)thread_wakeup((event_t)&s->released);
		simple_unlock(&um_urel_lock);
		splx(x);
	}
}

void
um_urel_recall(thread_t th, struct um_urel_slot *s)
{
	uint64_t t0 = mach_absolute_time(), ns;
	spl_t x;

	if (__c11_atomic_load((_Atomic uint32_t *)&s->released, __ATOMIC_SEQ_CST) == 0) {
		return;
	}
	if (um_user_recall_boost & 1) {
		x = splsched();
		thread_lock(th);
		if ((th->sched_flags & TH_SFLAG_WAITQ_PROMOTED) == 0 && th->sched_pri < MINPRI_WAITQ &&
		    __c11_atomic_load((_Atomic uint32_t *)&s->released, __ATOMIC_SEQ_CST) != 0 &&
		    __c11_atomic_exchange((_Atomic uint32_t *)&s->boosted, 1, __ATOMIC_SEQ_CST) == 0) {
			sched_thread_promote_reason(th, TH_SFLAG_WAITQ_PROMOTED, 0);
			um_urel_count(UM_UREL_BOOSTS);
		}
		thread_unlock(th);
		splx(x);
	}
	x = splsched();
	simple_lock(&um_urel_lock, LCK_GRP_NULL);
	if (s->t_rec == 0) {
		s->t_rec = t0;
		s->t_wake = s->t_coll = 0;
	}
	__c11_atomic_fetch_add((_Atomic uint32_t *)&s->recallers, 1, __ATOMIC_SEQ_CST);
	while (__c11_atomic_load((_Atomic uint32_t *)&s->released, __ATOMIC_SEQ_CST) != 0) {
		s->stop = 1;
		if (s->waiting) {
			s->waiting = 0;
			(void)thread_wakeup_one((event_t)s);
		}
		(void)assert_wait((event_t)&s->released, THREAD_UNINT);
		simple_unlock(&um_urel_lock);
		splx(x);
		if (um_user_recall_boost & 4) {
			thread_reference(th);   /* consumed by the handoff; th is runnable: run it here, else just block */
			(void)thread_handoff_deallocate(th, THREAD_HANDOFF_NONE);
		} else {
			(void)thread_block(THREAD_CONTINUE_NULL);
		}
		x = splsched();
		simple_lock(&um_urel_lock, LCK_GRP_NULL);
	}
	__c11_atomic_fetch_sub((_Atomic uint32_t *)&s->recallers, 1, __ATOMIC_SEQ_CST);
	uint64_t tr = s->t_rec, tw = s->t_wake, tc = s->t_coll;
	if (s->recallers == 0) {
		s->t_rec = s->t_wake = s->t_coll = 0;
	}
	simple_unlock(&um_urel_lock);
	splx(x);
	um_urel_unboost(th, s);   /* the target finished before it saw the boost, or never ran: undo it here */
	um_urel_count(UM_UREL_RECALLS);
	absolutetime_to_nanoseconds(mach_absolute_time() - t0, &ns);
	__c11_atomic_fetch_add((_Atomic uint64_t *)&um_urel_stat[UM_UREL_RECALL_NS], ns, __ATOMIC_RELAXED);
	um_urel_count(ns < 50000 ? UM_UREL_RH50US : ns < 200000 ? UM_UREL_RH200US : ns < 1000000 ? UM_UREL_RH1MS :
	    ns < 5000000 ? UM_UREL_RH5MS : ns < 20000000 ? UM_UREL_RH20MS : UM_UREL_RHMORE);
	if (tr != 0 && tw >= tr) {
		absolutetime_to_nanoseconds(tw - tr, &ns);
		__c11_atomic_fetch_add((_Atomic uint64_t *)&um_urel_stat[UM_UREL_RECALL_WAKE_NS], ns, __ATOMIC_RELAXED);
		if (tc >= tw) {
			absolutetime_to_nanoseconds(tc - tw, &ns);
			__c11_atomic_fetch_add((_Atomic uint64_t *)&um_urel_stat[UM_UREL_RECALL_COLL_NS], ns, __ATOMIC_RELAXED);
		}
	}
}
