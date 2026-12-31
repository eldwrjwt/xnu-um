/*
 * xnu-um wrapper TU (scratch nthreads, shape D PROTOTYPE): unmodified osfmk/kern/recount.c plus
 * recount_add_user_time(), the CPU-time feed for released user threads (um_urel.c, DESIGN-D.md §2.3).
 * Replaces recount.o (auto-exclusion: same symbols).
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * UM-COMPONENT: osfmk
 */
#include <kern/recount.c>

void recount_add_user_time(thread_t thread, uint64_t time_mach);

/*
 * Shape D: `time_mach` of user time that `thread` (the current thread) ran on a host CPU while released, outside any
 * XNU processor. Added at RCT_LVL_USER to the thread, its task and its work interval; not to the processor track (no
 * XNU processor ran it). sched_tick_delta reads the thread track (recount_thread_time_mach), so sched_usage and
 * clutch see it at the next tick. Interrupts disabled.
 */
void
recount_add_user_time(thread_t thread, uint64_t time_mach)
{
	if (__improbable(!_recount_started) || time_mach == 0 || (thread->options & TH_OPT_IDLE_THREAD) != 0) {
		return;
	}
	processor_t processor = current_processor();
	task_t task = get_threadtask(thread);
	struct recount_track *wi_tracks_array = work_interval_get_recount_tracks(thread->th_work_interval);
	struct recount_snap snap = { 0 };

	snap.rsn_time_mach = time_mach;
	struct recount_track *th_track = recount_update_start(thread->th_recount.rth_lifetime,
	    recount_thread_plan.rpl_topo, processor);
	struct recount_track *wi_track = wi_tracks_array == NULL ? NULL :
	    recount_update_start(wi_tracks_array, recount_work_interval_plan.rpl_topo, processor);
	struct recount_track *tk_track = recount_update_start(task->tk_recount.rtk_lifetime,
	    recount_task_plan.rpl_topo, processor);
	recount_update_commit();
	recount_usage_add_snap(&th_track->rt_usage, RCT_LVL_USER, &snap);
	if (wi_track != NULL) {
		recount_usage_add_snap(&wi_track->rt_usage, RCT_LVL_USER, &snap);
	}
	recount_usage_add_snap(&tk_track->rt_usage, RCT_LVL_USER, &snap);
	recount_update_commit();
	recount_update_end(th_track);
	if (wi_track != NULL) {
		recount_update_end(wi_track);
	}
	recount_update_end(tk_track);
}

/*
 * Shape B stage B1 kernel halves (scratch nthreads PROTOTYPE, um_kb.h): a half runs on a slot without
 * thread_invoke, so it does the two recount steps of a switch itself. On: the slot's last snapshot becomes now (the
 * slot ran nobody's code before; the time is nobody's). Off: the time since goes to the thread and its task at the
 * thread's current level and to the slot's processor track, as recount_switch_thread does in thread_invoke.
 * Interrupts disabled, on the slot.
 */
#include "um_kb.h"

void
um_recount_slot_on(void)
{
	struct recount_snap snap = { 0 };

	recount_snapshot(&snap);
	memcpy(recount_get_snap(current_processor()), &snap, sizeof(snap));
}

void
um_recount_slot_off(thread_t th)
{
	struct recount_snap snap = { 0 };

	recount_snapshot(&snap);
	recount_switch_thread(&snap, th, get_threadtask(th));
}
