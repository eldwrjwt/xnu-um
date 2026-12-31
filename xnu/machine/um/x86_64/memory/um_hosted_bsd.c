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

bool um_hosted_kill(int pid, uint64_t uid, uint64_t size, uint64_t room);

/* SIGKILL as XNU's memory killer gives it; false: the process has gone. uid: its unique id, so that a new process with
   the pid is safe */
bool
um_hosted_kill(int pid, uint64_t uid, uint64_t size, uint64_t room)
{
	const proc_t p = proc_find(pid);

	if (p == PROC_NULL) {
		return false;
	}
	const bool same = proc_uniqueid(p) == uid;
	if (same) {
		printf("xnu-um hosted: %llu MiB left at the host: ending %s (pid %d), which holds %llu MiB\n", room >> 20,
		    proc_best_name(p), pid, size >> 20);
		psignal_with_reason(p, SIGKILL, os_reason_create(OS_REASON_JETSAM,
		    JETSAM_REASON_MEMORY_VMPAGESHORTAGE));
	}
	proc_rele(p);
	return same;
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
