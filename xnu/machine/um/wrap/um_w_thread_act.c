/*
 * xnu-um wrapper TU (scratch nthreads, shape D PROTOTYPE): unmodified osfmk/kern/thread_act.c with thread_ast_set
 * extended by a kick (coordinator 2026-12-24: an AST posted to a released thread must reach it in microseconds,
 * the 10 ms tick is only the backstop). Every per-thread AST that thread_act.c posts to another thread (act_set_ast:
 * signals, guards, kperf, ...; thread_set_apc_ast_locked: thread_hold / task_hold, act_abort; reset_pcs) is posted
 * with that thread locked at splsched; if the thread is blocked released in um_urel_block, um_urel_ast_kick clears
 * its wait (THREAD_INTERRUPTED), so it interrupts its stub and takes the AST at once. AST_KEVENT is posted without
 * the thread lock (act_set_ast_async: "shouldn't send immediate IPIs"): no kick, the tick or the next trap takes it.
 * Without um_user_release: the stock macro plus one test. Replaces thread_act.o (auto-exclusion: same symbols).
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * UM-COMPONENT: osfmk
 */
#include <kern/ast.h>
#include <kern/thread.h>
#include <kern/restartable.h>   /* declares thread_reset_pcs_in_range before the macro below exists */

extern bool um_urel_on;
extern void um_urel_ast_kick(thread_t t);      /* x86_64/um_trap.c; t locked at splsched, t != current_thread() */
/* shape B B2 user halves (um_w_sched_prim.c, nthreads PROTOTYPE): kick t's stub if t's user code runs on its half */
extern bool um_kb_user_on;
extern void um_kb_user_kick(thread_t t);

static inline void
um_thread_ast_set_kick(thread_t t, ast_t reason)
{
	(void)os_atomic_or(&t->ast, reason, relaxed);
	if (__improbable(um_urel_on) && (reason & AST_PER_THREAD & ~AST_KEVENT) != 0 && t != current_thread()) {
		um_urel_ast_kick(t);
	}
	if (__improbable(um_kb_user_on) && (reason & AST_PER_THREAD & ~AST_KEVENT) != 0 && t != current_thread()) {
		um_kb_user_kick(t);
	}
}

#undef thread_ast_set
#define thread_ast_set(act, reason) um_thread_ast_set_kick((act), (reason))

/*
 * act_set_ast_reset_pcs (shape B, um_kb on): stock treats t as running only if t's last processor is
 * PROCESSOR_RUNNING with t active; a slot's processor never is. A paired thread that runs (or is about to run) on its
 * half, in the kernel on a slot or in its user code on the stub, would then be judged by its saved user pc, which is
 * stale while its user code runs: task_restartable_ranges_synchronize could return while t is inside a range. Such a
 * t gets the running branch: ack pending, needs_wait, the AST (thread_ast_set kicks its stub). The half acks
 * (thread_reset_pcs_ack_IPI) before and after each user run, when T blocks (um_kb_block) and after an unpair.
 * Off (um_kb_on false): the stock call plus one test.
 */
extern bool um_kb_on;
extern bool um_kb_running_locked(thread_t t);   /* um_w_sched_prim.c; t locked at splsched */

static inline bool
um_reset_pcs_in_range(task_t task, thread_t t, bool *needs_wait)
{
	if (__improbable(um_kb_on) && um_kb_running_locked(t)) {
		t->t_rr_state.trr_ipi_ack_pending = true;
		*needs_wait = true;
		thread_ast_set(t, AST_RESET_PCS);
		return false;
	}
	return thread_reset_pcs_in_range(task, t);
}
#define thread_reset_pcs_in_range(task, t) um_reset_pcs_in_range((task), (t), &needs_wait)
#include <kern/thread_act.c>
