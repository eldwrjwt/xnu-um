/*
 * xnu-um x86_64 wrapper TU: unmodified osfmk/kern/task.c, with the steps that host-owned private memory (x86_64/memory/um_hosted.c)
 * needs from a task. task_info reads the resident size with the map's spin lock held, where the host cannot be asked: it is asked
 * just before. The footprint callback asks um_hosted.c first, and a footprint limit set for another task is checked by that task,
 * see um_hosted_limit_set. With um_hosted off each wrapper is the stock function and one compare.
 * Replaces task.o (auto-exclusion: same symbols).
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * UM-COMPONENT: osfmk
 */
/* osfmk/conf/Makefile.template: task.o_CWARNFLAGS_ADD += -Wno-cast-align -Wno-sign-conversion */
#pragma clang diagnostic ignored "-Wcast-align"
#pragma clang diagnostic ignored "-Wsign-conversion"
#define task_info um_real_task_info
#define task_set_phys_footprint_limit_internal um_real_task_set_phys_footprint_limit_internal
#define task_set_phys_footprint_limit um_real_task_set_phys_footprint_limit
/* the callback of the footprint limit, in the ledger template by its bare name: ours, around the stock one */
#include <kern/ledger.h>
static void task_footprint_exceeded(ledger_warning_t warning, const void *param0);
#define task_footprint_exceeded(...) um_real_footprint_exceeded(__VA_ARGS__)
#include "src/osfmk/kern/task.c"
#undef task_footprint_exceeded
#undef task_info
#undef task_set_phys_footprint_limit_internal
#undef task_set_phys_footprint_limit
#include "um_hosted.h"

kern_return_t task_info(task_t task, task_flavor_t flavor, task_info_t out, mach_msg_type_number_t *count);
kern_return_t
task_info(task_t task, task_flavor_t flavor, task_info_t out, mach_msg_type_number_t *count)
{
	if (__improbable(um_hosted_on) && task != TASK_NULL && task->ledger != LEDGER_NULL && (flavor == TASK_VM_INFO ||
	    flavor == TASK_VM_INFO_PURGEABLE)) {
		um_hosted_peak(task->ledger, false);
	}
	return um_real_task_info(task, flavor, out, count);
}

#if XNU_UM_TESTS
uint64_t um_fp_cb[4];           /* footprint callbacks passed on: over the limit, any warning; process of the last of each */

struct um_fp_ev um_fp_ev[UM_FP_EV];
uint32_t um_fp_ev_n;

/* what: 'c' critical callback, 'w' warning, 's' a limit was set (a new episode), 'f' the same, fatal */
static void
um_fp_note(task_t task, char what)
{
	struct um_fp_ev *e = &um_fp_ev[os_atomic_inc_orig(&um_fp_ev_n, relaxed) % UM_FP_EV];
	ledger_amount_t bal = 0, lim = 0;

	(void)um_ledger_balance_raw(task->ledger, task_ledgers.phys_footprint, false, &bal);
	(void)ledger_get_limit(task->ledger, task_ledgers.phys_footprint, &lim);
	e->pid = task_pid(task);
	e->what = what;
	e->bytes = bal;
	e->limit = lim;
	absolutetime_to_nanoseconds(mach_absolute_time(), &e->ns);
}
#endif

static void
task_footprint_exceeded(ledger_warning_t warning, const void *param0)
{
	if (__improbable(um_hosted_on) && !um_hosted_exceeded(warning == LEDGER_WARNING_LEVEL_CRITICAL || warning == 0)) {
		return;                         /* only because of pages it shares: um_hosted.c looks again later */
	}
#if XNU_UM_TESTS
	const int k = warning == LEDGER_WARNING_LEVEL_CRITICAL ? 0 : 1;
	os_atomic_store(&um_fp_cb[2 + k], (uint64_t)task_pid(current_task()), relaxed);
	os_atomic_inc(&um_fp_cb[k], relaxed);
	um_fp_note(current_task(), k == 0 ? 'c' : 'w');
#endif
	um_real_footprint_exceeded(warning, param0);
}

/* every thread of task runs ledger_ast on its way to user mode */
void
um_task_check_ledger(task_t task)
{
	thread_t th;

	task_lock(task);
	if (task->active) {
		queue_iterate(&task->threads, th, thread_t, task_threads) {
			act_set_astledger(th);
		}
	}
	task_unlock(task);
}

/* a limit was set or lowered, or became fatal: the task looks at its bound before its next instruction in user mode */
static void
um_limit_was_set(task_t task)
{
	thread_t th;

#if XNU_UM_TESTS
	um_fp_note(task, task_get_memlimit_is_fatal(task) ? 'f' : 's');
#endif
	if (__probable(!um_hosted_on)) {
		return;
	}
	task_lock(task);
	if (task->active && um_hosted_limit_set(task)) {
		queue_iterate(&task->threads, th, thread_t, task_threads) {
			act_set_astledger(th);
		}
	}
	task_unlock(task);
}

kern_return_t task_set_phys_footprint_limit(task_t task, int new_mb, int *old_mb);
kern_return_t
task_set_phys_footprint_limit(task_t task, int new_mb, int *old_mb)
{
	const kern_return_t kr = um_real_task_set_phys_footprint_limit(task, new_mb, old_mb);

	if (kr == KERN_SUCCESS) {
		um_limit_was_set(task);
	}
	return kr;
}

kern_return_t task_set_phys_footprint_limit_internal(task_t task, int new_mb, int *old_mb, boolean_t active, boolean_t fatal);
kern_return_t
task_set_phys_footprint_limit_internal(task_t task, int new_mb, int *old_mb, boolean_t active, boolean_t fatal)
{
	const kern_return_t kr = um_real_task_set_phys_footprint_limit_internal(task, new_mb, old_mb, active, fatal);

	if (kr == KERN_SUCCESS) {
		um_limit_was_set(task);
	}
	return kr;
}
