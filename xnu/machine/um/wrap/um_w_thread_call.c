/*
 * xnu-um wrapper TU (scratch nthreads, shape B stage B1 kernel halves PROTOTYPE): unmodified osfmk/kern/thread_call.c
 * plus
 *   - um_kb_tc_fn: the address of the static worker continuation thread_call_thread, so that um_w_sched_prim.c can
 *     recognize a thread_call worker at the top of its loop (thread->continuation == um_kb_tc_fn);
 *   - thread_call_invoke calls go through a hook that, after each callout run on a kernel half (a slot, not a vCPU),
 *     makes cpu 0 rescan its timer queue when the callout armed a timer earlier than cpu 0's deadline (um_slot.c
 *     B1 criterion 3; a half runs callouts back to back, so the slot-release check alone could be late).
 * Without um_kb (default): the stock functions plus one load and a branch per callout.
 * Replaces thread_call.o (auto-exclusion: same symbols).
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * UM-COMPONENT: osfmk
 */
/* osfmk/conf/Makefile.template: thread_call.o_CWARNFLAGS_ADD += -Wno-sign-conversion */
#pragma clang diagnostic ignored "-Wsign-conversion"
#include <kern/thread_call.h>
#include "um_kb.h"
extern uint32_t um_ncpus;

/* calls -> um_tc_invoke_0 (hook); the definition (first parameter type thread_call_func_t) -> um_tc_invoke_1 */
#define thread_call_invoke(a, b, c, d) UM_KB_PICK(um_tc_invoke_, UM_KB_PROBE_ ## a)(a, b, c, d)
#define um_tc_invoke_1 um_tc_invoke_stock
#define um_tc_invoke_0 um_tc_invoke_hook
struct thread_call;
static void um_tc_invoke_hook(thread_call_func_t func, thread_call_param_t param0, thread_call_param_t param1,
    struct thread_call *call);
#include <kern/thread_call.c>
#undef thread_call_invoke

const thread_continue_t um_kb_tc_fn = (thread_continue_t)thread_call_thread;

/* callout latency (made pending -> started; the same two timestamps thread_call_thread keeps in thc_state), log2 ns
   buckets, [0] run on a vCPU, [1] on a kernel half. On at shape B level >= 2 (um_slot.c), with or without um_kb. */
bool um_tc_lat_on;
static uint64_t um_tc_lat[2][28];

__attribute__((noinline))
static void
um_tc_lat_note(void)
{
	struct thread_call_thread_state *st = current_thread()->thc_state;
	uint64_t d = 0;

	if (st == NULL || st->thc_call_pending_timestamp == 0 || st->thc_call_start < st->thc_call_pending_timestamp) {
		return;
	}
	absolutetime_to_nanoseconds(st->thc_call_start - st->thc_call_pending_timestamp, &d);
	uint32_t b = d ? 64u - (uint32_t)__builtin_clzll(d) : 0;
	os_atomic_inc(&um_tc_lat[(uint32_t)cpu_number() >= um_ncpus][b < 27 ? b : 27], relaxed);
}

static void
um_tc_invoke_hook(thread_call_func_t func, thread_call_param_t param0, thread_call_param_t param1,
    struct thread_call *call)
{
	if (__improbable(um_tc_lat_on)) {
		um_tc_lat_note();
	}
	um_tc_invoke_stock(func, param0, param1, call);
	if (__improbable(um_kb_on)) {
		um_slot_kb_tnote();
	}
}

/* machdep.um.slot: per group "name:idle/active/blocked/pending". After an idle period active and blocked are back to
   their um_kb=0 values (the halves' SCHED_CALL_BLOCK in the block hook balances the stock UNBLOCK in thread_unblock) */
int
um_tc_snapshot(char *buf, int len)
{
	int n = snprintf(buf, len, "tcg");

	for (uint32_t i = THREAD_CALL_INDEX_INVALID + 1; i < THREAD_CALL_INDEX_MAX && n > 0 && n < len; i++) {
		thread_call_group_t g = &thread_call_groups[i];
		n += snprintf(buf + n, len - n, " %s:%u/%u/%u/%u", g->tcg_name, os_atomic_load(&g->idle_count, relaxed),
		    os_atomic_load(&g->active_count, relaxed), os_atomic_load(&g->blocked_count, relaxed),
		    os_atomic_load(&g->pending_count, relaxed));
	}
	for (uint32_t w = 0; w < 2 && um_tc_lat_on; w++) {
		if (n > 0 && n < len) {
			n += snprintf(buf + n, len - n, " tcl_%s", w ? "half" : "vcpu");
		}
		for (uint32_t b = 0; b < 28 && n > 0 && n < len; b++) {
			if (um_tc_lat[w][b] != 0) {
				n += snprintf(buf + n, len - n, " %u:%llu", b, um_tc_lat[w][b]);
			}
		}
	}
	if (n > 0 && n < len) {
		n += snprintf(buf + n, len - n, " ");
	}
	return n;
}
