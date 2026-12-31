/*
 * xnu-um x86_64 wrapper TU: unmodified osfmk/kern/task.c, with the steps that host-owned private memory (x86_64/memory/um_hosted.c)
 * needs from a task. Replaces task.o (auto-exclusion: same symbols).
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * UM-COMPONENT: osfmk
 */
/* osfmk/conf/Makefile.template: task.o_CWARNFLAGS_ADD += -Wno-cast-align -Wno-sign-conversion */
#pragma clang diagnostic ignored "-Wcast-align"
#pragma clang diagnostic ignored "-Wsign-conversion"
#include "src/osfmk/kern/task.c"

/* every thread of task runs ledger_ast on its way to user mode (um_hosted.c) */
void um_task_check_ledger(task_t task);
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
