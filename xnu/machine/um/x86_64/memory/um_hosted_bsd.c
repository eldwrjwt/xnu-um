/*
 * um_hosted_bsd.c - the memory limits of a process, for um_hosted.c.
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * UM-COMPONENT: bsd
 */
#include <sys/param.h>
#include <sys/proc_internal.h>
#include <sys/kern_memorystatus.h>
#include <sys/kauth.h>
#include <sys/ucred.h>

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
