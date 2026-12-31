/*
 * xnu-um: per-thread detail for um_pslog.c (the thread structure is private to osfmk).
 * For each thread of a task (at most 4): " [<state> w=<wait_event> rip=<user rip> rax=<user rax>]".
 * state bits are TH_* (osfmk/kern/thread.h): 1 WAIT, 2 SUSP, 4 RUN, 8 UNINT, 0x80 TERMINATE. A thread blocked in
 * a syscall has the syscall class|number in its saved user rax (0x2000000|n BSD, 0x1000000|n Mach trap).
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * UM-COMPONENT: osfmk
 */
#include <mach/mach_types.h>
#include <kern/task.h>
#include <kern/thread.h>
#include <i386/thread.h>

void um_pslog_task(task_t t, char *buf, size_t len);

void
um_pslog_task(task_t t, char *buf, size_t len)
{
	size_t used = 0;
	unsigned n = 0;
	buf[0] = 0;
	task_lock(t);
	thread_t th;
	queue_iterate(&t->threads, th, thread_t, task_threads) {
		if (n++ >= 4 || used + 2 >= len) {
			break;
		}
		x86_saved_state64_t *r = (th->machine.iss != NULL) ? USER_REGS64(th) : NULL;
		int k = snprintf(buf + used, len - used, " [%x w=%llx rip=%llx rax=%llx]", th->state,
		    (unsigned long long)th->wait_event, r ? (unsigned long long)r->isf.rip : 0ull,
		    r ? (unsigned long long)r->rax : 0ull);
		if (k < 0) {
			break;
		}
		used += (size_t)k < len - used ? (size_t)k : len - used - 1;
	}
	task_unlock(t);
}
