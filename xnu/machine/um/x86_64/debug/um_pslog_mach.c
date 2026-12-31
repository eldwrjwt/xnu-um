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
#include <kern/kalloc.h>
#include <kern/locks.h>

void um_pslog_task(task_t t, char *buf, size_t len);
void um_pslog_threads(const char *names);
extern int um_debug_task_report(task_t task, char *buf, size_t len);      /* um_debug.c */
extern char *proc_name_address(void *p);
extern int task_pid(task_t task);

/* is name in the comma-separated names? */
static bool
um_pslog_wanted(const char *names, const char *name)
{
	size_t n = strlen(name);

	for (const char *s = names; *s != 0;) {
		size_t k = 0;

		while (s[k] != 0 && s[k] != ',') {
			k++;
		}
		if (k == n && strncmp(s, name, n) == 0) {
			return true;
		}
		s += s[k] == ',' ? k + 1 : k;
	}
	return false;
}

/* prints um_debug_task_report of at most 4 programs with these names */
void
um_pslog_threads(const char *names)
{
	const size_t len = 32 * 1024;
	char *buf = kalloc_data(len, Z_WAITOK);
	task_t t, found[4];
	int n = 0;

	if (buf == NULL) {
		return;
	}
	lck_mtx_lock(&tasks_threads_lock);
	queue_iterate(&tasks, t, task_t, tasks) {
		void *p = get_bsdtask_info(t);

		if (n < 4 && p != NULL && um_pslog_wanted(names, proc_name_address(p))) {
			task_reference(t);
			found[n++] = t;
		}
	}
	lck_mtx_unlock(&tasks_threads_lock);
	for (int i = 0; i < n; i++) {
		char *l = buf;

		printf("xnu-um pslog: threads of process %d:\n", task_pid(found[i]));
		buf[0] = 0;
		(void)um_debug_task_report(found[i], buf, len);
		buf[len - 1] = 0;
		while (*l != 0) {               /* one line at a time: printf's own buffer is short */
			char *e = l;

			while (*e != 0 && *e != '\n') {
				e++;
			}
			printf("xnu-um pslog:   %.*s\n", (int)(e - l), l);
			l = *e == '\n' ? e + 1 : e;
		}
		task_deallocate(found[i]);
	}
	kfree_data(buf, len);
}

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
