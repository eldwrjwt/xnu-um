/*
 * um_hosted_bsd.c - the memory limits of a process, for um_hosted.c; the end of one, for um_hosted_room.c.
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * UM-COMPONENT: bsd
 */
#include <sys/param.h>
#include <sys/proc_internal.h>
#include <sys/kern_memorystatus.h>
#include <sys/kauth.h>
#include <sys/ucred.h>
#include <sys/signalvar.h>
#include <sys/reason.h>
#include <sys/systm.h>
#include <sys/wait.h>
#include <kern/task.h>
#include <kern/thread.h>
#include <mach/thread_act.h>

int64_t um_hosted_low_limit(void *proc);

/* the lowest of the limits in force when it is active or inactive, in bytes; 0: none. XNU switches between them at any time */
int64_t
um_hosted_low_limit(void *proc)
{
	const struct proc *p = proc;
	const int32_t v[3] = { p->p_memstat_memlimit, p->p_memstat_memlimit_active, p->p_memstat_memlimit_inactive };
	int64_t lo = 0;

	for (int i = 0; i < 3; i++) {
		if (v[i] > 0 && (lo == 0 || v[i] < lo)) {
			lo = v[i];
		}
	}
	return lo << 20;
}

bool um_hosted_fatal_limit(void *proc);

/* has it a limit that kills, when it is active or when it is inactive? No lock: a change that matters calls the setter (um_limit_was_set) */
bool
um_hosted_fatal_limit(void *proc)
{
	const struct proc *p = proc;
	const uint32_t s = p->p_memstat_state;

	return (p->p_memstat_memlimit > 0 && (s & P_MEMSTAT_FATAL_MEMLIMIT) != 0) ||
	       (p->p_memstat_memlimit_active > 0 && (s & P_MEMSTAT_MEMLIMIT_ACTIVE_FATAL) != 0) ||
	       (p->p_memstat_memlimit_inactive > 0 && (s & P_MEMSTAT_MEMLIMIT_INACTIVE_FATAL) != 0);
}

void *um_hosted_find(int pid, uint64_t uid);
void um_hosted_end_proc(void *proc, uint64_t size, uint64_t room);
void um_hosted_end_pieces(void *proc, uint32_t n);
extern kern_return_t kernel_thread_start_priority(thread_continue_t, void *, integer_t, thread_t *);

/* Ends p as XNU's memory killer does: this thread stops all of p's threads and ends the task, and waits until each has
   left user code. A SIGKILL is taken by one thread of p, and until Linux runs that one the others go on. */
__attribute__((noreturn))
static void
um_hosted_end_thread(void *arg, __unused wait_result_t wr)
{
	const proc_t p = arg;

	if (exit_with_reason(p, W_EXITCODE(0, SIGKILL), NULL, FALSE, FALSE, P_LTERM_JETSAM | P_JETSAM_VMPAGESHORTAGE,
	    os_reason_create(OS_REASON_JETSAM, JETSAM_REASON_MEMORY_VMPAGESHORTAGE)) != 0) {
		/* in the middle of an exec or an exit */
		psignal_with_reason(p, SIGKILL, os_reason_create(OS_REASON_JETSAM,
		    JETSAM_REASON_MEMORY_VMPAGESHORTAGE));
	}
	proc_rele(p);
	thread_terminate(current_thread());
	__builtin_unreachable();
}

/* The process with a reference for um_hosted_end_proc, or NULL: it has gone. uid: its unique id, so that a new process with
   the pid is safe */
void *
um_hosted_find(int pid, uint64_t uid)
{
	const proc_t p = proc_find(pid);

	if (p != PROC_NULL && proc_uniqueid(p) != uid) {
		proc_rele(p);
		return NULL;
	}
	return p;
}

/* the task of process pid now, with a reference; TASK_NULL: none. A lookup by pid, no walk over all tasks
   (um_ho_due_look, um_ho_task_of); the caller checks that its map is the one it means */
extern task_t proc_task(proc_t);
task_t um_hosted_task_of_pid(int pid);
task_t
um_hosted_task_of_pid(int pid)
{
	if (pid <= 0) {
		return TASK_NULL;
	}
	const proc_t p = proc_find(pid);
	if (p == PROC_NULL) {
		return TASK_NULL;
	}
	task_t t = proc_task(p);
	if (t != TASK_NULL) {
		task_reference(t);
	}
	proc_rele(p);
	return t;
}

/* Ends the process and gives the reference back. The caller goes on at once and can watch the memory: a thread of its
   own waits for the threads of the process, and holds the lock of the task meanwhile. */
static void
um_hosted_end_start(proc_t p)
{
	thread_t th;

	if (kernel_thread_start_priority(um_hosted_end_thread, p, 95 /* MAXPRI_KERNEL */, &th) == KERN_SUCCESS) {
		thread_deallocate(th);          /* it gives p back */
	} else {
		psignal_with_reason(p, SIGKILL, os_reason_create(OS_REASON_JETSAM,
		    JETSAM_REASON_MEMORY_VMPAGESHORTAGE));
		proc_rele(p);
	}
}

void
um_hosted_end_proc(void *proc, uint64_t size, uint64_t room)
{
	const int pid = proc_getpid(proc);
	char name[2 * MAXCOMLEN + 1];

	strlcpy(name, proc_best_name(proc), sizeof(name));
	um_hosted_end_start(proc);
	printf("xnu-um hosted: %llu MiB left at the host: ending %s (pid %d), which holds %llu MiB\n", room >> 20, name,
	    pid, size >> 20);
}

void
um_hosted_end_pieces(void *proc, uint32_t n)
{
	const int pid = proc_getpid(proc);
	char name[2 * MAXCOMLEN + 1];

	strlcpy(name, proc_best_name(proc), sizeof(name));
	um_hosted_end_start(proc);
	printf("xnu-um hosted: ending %s (pid %d): its memory is in %u pieces, and Linux allows a process only a few more "
	    "mappings (vm.max_map_count)\n", name, pid, n);
}

bool um_ip_cred_changed(void *proc);
uint64_t um_ip_fresh_n[2];              /* execs with credentials as their parent has them, and with others */

/* true: this exec changed credentials (set-id file, persona, spawn attributes), or its process has others than its parent */
bool
um_ip_cred_changed(void *proc)
{
	struct proc *p = proc;
	bool diff = (os_atomic_load(&p->p_flag, relaxed) & P_SUGID) != 0;
	proc_t pp;

	if (diff || (pp = proc_parent(p)) == PROC_NULL) {
		return true;
	}
	const kauth_cred_t a = kauth_cred_proc_ref(p), b = kauth_cred_proc_ref(pp);
	const posix_cred_t x = posix_cred_get(a), y = posix_cred_get(b);
	diff = x->cr_uid != y->cr_uid || x->cr_ruid != y->cr_ruid || x->cr_svuid != y->cr_svuid || x->cr_rgid != y->cr_rgid ||
	    x->cr_svgid != y->cr_svgid || x->cr_ngroups != y->cr_ngroups;
	for (int i = 0; i < x->cr_ngroups && !diff; i++) {
		diff = x->cr_groups[i] != y->cr_groups[i];
	}
	kauth_cred_unref(&(kauth_cred_t){ a });
	kauth_cred_unref(&(kauth_cred_t){ b });
	proc_rele(pp);
	return diff;
}
