/*
 * xnu-um wrapper TU: unmodified osfmk/kern/timer_call.c, with the functions that queue a timer (and
 * timer_queue_shutdown, which moves one) releasing the timer's own lock before the queue's lock.
 *
 * Expiry holds the queue lock and only tries the timer's lock. When that fails it takes the timer off the queue and
 * leaves the rest to the lock's holder ("async dequeue"). The stock functions release the queue lock first, so a holder
 * that has just queued the timer and is about to return can be found there too: the timer is then dropped for good. A
 * CPU passes the gap between the two releases in nanoseconds, long before the timer is due; a host thread can be
 * descheduled in it for longer than the timer takes. Seen once (dk6): the delayed-call timer of the "high" thread-call
 * group was lost, and with it every later delayed call of that group. With the timer's lock released first, a failed
 * try always means that the holder still has to take the queue lock and will see tc_async_dequeue.
 *
 * A test tree has um_timer_test.h: boot-args um_timer_gap=N (us, default 0): one queueing in 64 of a timer due within
 * N us waits between the two releases until the timer is due, one in 16 of a long-term timer waits N us;
 * um_timer_old=1: the stock order. machdep.um.timer_gap: pauses, timers lost, the same for long-term timers.
 * Replaces timer_call.o (auto-exclusion: same symbols).
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * UM-COMPONENT: osfmk
 */
/* osfmk/conf/Makefile.template: timer_call.o_CWARNFLAGS_ADD += -Wno-sign-conversion */
#pragma clang diagnostic ignored "-Wsign-conversion"
#include <kern/timer_call.h>
#include <kern/timer_queue.h>
#include <kern/startup.h>
#include "um_kb.h"

#define UM_KB_PROBE_timer_call_t ~, 1,
#define timer_call_enqueue_deadline_unlocked(a, ...) UM_KB_PICK(um_tq_enq_, UM_KB_PROBE_ ## a)(a, __VA_ARGS__)
#define timer_longterm_enqueue_unlocked(a, ...)      UM_KB_PICK(um_tq_lt_, UM_KB_PROBE_ ## a)(a, __VA_ARGS__)
#define um_tq_enq_1 um_tq_enq_stock
#define um_tq_lt_1  um_tq_lt_stock
static mpqueue_head_t *um_tq_enq_0(struct timer_call *call, mpqueue_head_t *queue, uint64_t deadline,
    uint64_t soft_deadline, uint64_t ttd, timer_call_param_t param1, uint32_t callout_flags);
static mpqueue_head_t *um_tq_lt_0(struct timer_call *call, uint64_t now, uint64_t deadline, mpqueue_head_t **old_queue,
    uint64_t soft_deadline, uint64_t ttd, timer_call_param_t param1, uint32_t callout_flags);
#define timer_queue_shutdown um_tq_shutdown_stock
void um_tq_shutdown_stock(int target_cpu, mpqueue_head_t *queue, mpqueue_head_t *new_queue);
#pragma clang diagnostic ignored "-Wunused-function"
#include <kern/timer_call.c>
#undef timer_queue_shutdown
#undef timer_call_enqueue_deadline_unlocked
#undef timer_longterm_enqueue_unlocked

#if __has_include("um_timer_test.h")
static TUNABLE(uint32_t, um_timer_gap, "um_timer_gap", 0);
static TUNABLE(bool, um_timer_old, "um_timer_old", false);
static uint32_t um_timer_n[2];
uint64_t um_timer_st[4];

/* interrupts masked, both locks held, call queued on queue: release them */
static void
um_tq_release(timer_call_t call, mpqueue_head_t *queue, uint64_t soft_deadline)
{
	const bool lt = queue == timer_longterm_queue;
	bool test = false;
	uint64_t gap = 0, now = mach_absolute_time(), end;

	if (um_timer_gap != 0) {
		nanoseconds_to_absolutetime((uint64_t)um_timer_gap * NSEC_PER_USEC, &gap);
		test = lt || (soft_deadline > now && soft_deadline - now < gap);
		test = test && (os_atomic_inc_orig(&um_timer_n[lt], relaxed) & (lt ? 15 : 63)) == 0;
	}
	if (um_timer_old) {
		timer_queue_unlock(queue);
	} else {
		simple_unlock(&call->tc_lock);
	}
	if (test) {
		nanoseconds_to_absolutetime(300 * NSEC_PER_USEC, &end);
		end = lt ? now + gap : soft_deadline + end;
		while (mach_absolute_time() < end) {
			__builtin_ia32_pause();
		}
		os_atomic_inc(&um_timer_st[2 * lt], relaxed);
		if (um_timer_old && call->tc_async_dequeue) {   /* its lock is still held here */
			os_atomic_inc(&um_timer_st[2 * lt + 1], relaxed);
		}
	}
	if (um_timer_old) {
		simple_unlock(&call->tc_lock);
	} else {
		timer_queue_unlock(queue);
	}
}
#else
/* interrupts masked, both locks held, call queued on queue: release them */
static void
um_tq_release(timer_call_t call, mpqueue_head_t *queue, __unused uint64_t soft_deadline)
{
	simple_unlock(&call->tc_lock);
	timer_queue_unlock(queue);
}
#endif

/* timer_call_enqueue_deadline_unlocked */
static mpqueue_head_t *
um_tq_enq_0(timer_call_t call, mpqueue_head_t *queue, uint64_t deadline, uint64_t soft_deadline, uint64_t ttd,
    timer_call_param_t param1, uint32_t callout_flags)
{
	simple_lock(&call->tc_lock, LCK_GRP_NULL);
	mpqueue_head_t *old_queue = mpqueue_for_timer_call(call);

	if (old_queue != NULL) {
		timer_queue_lock_spin(old_queue);
		if (call->tc_async_dequeue) {
			call->tc_async_dequeue = false;         /* expiry has already taken it off */
			call->tc_queue = NULL;
		} else if (old_queue != queue) {
			timer_call_entry_dequeue(call);
		}
		if (old_queue == timer_longterm_queue) {
			timer_longterm_dequeued_locked(call);
		}
		if (old_queue != queue) {
			timer_queue_unlock(old_queue);
			timer_queue_lock_spin(queue);
		}
	} else {
		timer_queue_lock_spin(queue);
	}
	call->tc_soft_deadline = soft_deadline;
	call->tc_flags = callout_flags;
	call->tc_param1 = param1;
	call->tc_ttd = ttd;
	timer_call_entry_enqueue_deadline(call, queue, deadline);
	um_tq_release(call, queue, soft_deadline);
	return old_queue;
}

/* timer_longterm_enqueue_unlocked: NULL = not a long-term timer, nothing done */
static mpqueue_head_t *
um_tq_lt_0(timer_call_t call, uint64_t now, uint64_t deadline, mpqueue_head_t **old_queue, uint64_t soft_deadline,
    uint64_t ttd, timer_call_param_t param1, uint32_t callout_flags)
{
	timer_longterm_t *tlp = &timer_longterm;
	bool update = false;

	if ((callout_flags & TIMER_CALL_LOCAL) != 0 || tlp->threshold.interval == TIMER_LONGTERM_NONE ||
	    deadline <= now + tlp->threshold.interval) {
		return NULL;
	}
	*old_queue = timer_call_dequeue_unlocked(call);
	assert(!ml_get_interrupts_enabled());
	simple_lock(&call->tc_lock, LCK_GRP_NULL);
	timer_queue_lock_spin(timer_longterm_queue);
	call->tc_pqlink.deadline = deadline;
	call->tc_param1 = param1;
	call->tc_ttd = ttd;
	call->tc_soft_deadline = soft_deadline;
	call->tc_flags = callout_flags;
	timer_call_entry_enqueue_tail(call, timer_longterm_queue);
	tlp->enqueues++;
	if (deadline < tlp->threshold.deadline && deadline < tlp->threshold.preempted) {
		tlp->threshold.preempted = deadline;
		tlp->threshold.call = call;
		update = true;
	}
	um_tq_release(call, timer_longterm_queue, soft_deadline);
	if (update) {
		timer_call_nosync_cpu(boot_cpu_id, (void (*)(void *))timer_longterm_update, (void *)tlp);
	}
	return timer_longterm_queue;
}

/* a CPU goes offline: its timers move to new_queue, local ones are discarded */
void
timer_queue_shutdown(__kdebug_only int target_cpu, mpqueue_head_t *queue, mpqueue_head_t *new_queue)
{
	__kdebug_only int moved = 0, skips = 0, discarded = 0;
	spl_t s = splclock();
	timer_call_t call;

	KERNEL_DEBUG_CONSTANT_IST(KDEBUG_TRACE, DECR_TIMER_SHUTDOWN | DBG_FUNC_START, target_cpu,
	    queue->earliest_soft_deadline, 0, 0, 0);
	while (true) {
		timer_queue_lock_spin(queue);
		call = qe_queue_first(&queue->head, struct timer_call, tc_qlink);
		if (call == NULL) {
			break;
		}
		if (!simple_lock_try(&call->tc_lock, LCK_GRP_NULL)) {
			skips++;                                /* case (2b): its holder still takes the queue lock */
			timer_queue_shutdown_lock_skips++;
			timer_call_entry_dequeue_async(call);
			timer_queue_unlock(queue);
			continue;
		}
		const bool local = (call->tc_flags & TIMER_CALL_LOCAL) != 0;
		timer_call_entry_dequeue(call);
		timer_queue_unlock(queue);
		if (!local) {
			timer_queue_lock_spin(new_queue);
			timer_call_entry_enqueue_deadline(call, new_queue, call->tc_pqlink.deadline);
			simple_unlock(&call->tc_lock);
			timer_queue_unlock(new_queue);
			moved++;
		} else {
			discarded++;
			timer_queue_shutdown_discarded++;
			simple_unlock(&call->tc_lock);
		}
		assert(!local);
	}
	timer_queue_unlock(queue);
	KERNEL_DEBUG_CONSTANT_IST(KDEBUG_TRACE, DECR_TIMER_SHUTDOWN | DBG_FUNC_END, target_cpu, moved, skips, discarded, 0);
	splx(s);
}
