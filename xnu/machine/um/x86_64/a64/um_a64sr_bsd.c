/*
 * xnu-um x86_64: machdep.um.a64sr, the translator's call for the shared arm64 cache (um_a64sr.h, um_a64sr.c), and machdep.um.a64sr_st, its counters.
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * UM-COMPONENT: bsd
 */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/proc_internal.h>
#include <sys/sysctl.h>
#include <sys/sysproto.h>
#include <kern/kalloc.h>
#include <sys/kauth.h>
#include <vm/vm_map_xnu.h>
#include "um_a64sr_k.h"
#include "um_a64exec_k.h"

SYSCTL_DECL(_machdep_um);

static int
um_sysctl_a64sr SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	struct proc *const p = current_proc();
	struct um_a64sr_req q;
	struct um_a64sr_rep *rep;
	int error;

	if (um_a64sr_on == 0) {
		return ENOTSUP;
	}
	if (req->newptr == USER_ADDR_NULL || req->newlen != sizeof(q)) {
		return EINVAL;
	}
	if (req->oldptr != USER_ADDR_NULL && req->oldlen < sizeof(*rep)) {
		return ENOMEM;                  /* before anything is done */
	}
	error = SYSCTL_IN(req, &q, sizeof(q));
	if (error != 0) {
		return error;
	}
	if (q.version != UM_A64SR_VERSION || q.zero != 0) {
		return EINVAL;
	}
	rep = kalloc_type(struct um_a64sr_rep, Z_WAITOK | Z_ZERO | Z_NOFAIL);
	rep->version = UM_A64SR_VERSION;
	switch (q.action) {
	case UM_A64SR_ENTER:
		error = um_a64sr_enter((void *)p->p_fd.fd_rdir);        /* the root as exec gives it for the native region; NULL without chroot */
		break;
	case UM_A64SR_CHECK:
		error = um_a64sr_check(rep);
		break;
	case UM_A64SR_MAP: {
		struct um_a64_ctx *c = NULL;
		struct shared_region_map_and_slide_2_np_args a = { };
		int ret = 0;

		error = kauth_cred_issuser(kauth_cred_get()) ? um_a64sr_map_begin(&c) : EPERM;
		if (error == 0) {
			a.files_count = q.files_count;
			a.files = q.files;
			a.mappings_count = q.mappings_count;
			a.mappings_u = q.mappings;
			error = shared_region_map_and_slide_2_np(p, &a, &ret);
			um_a64sr_map_end(c, error);
		}
		break;
	}
	case UM_A64SR_LEAVE:
		error = um_a64sr_leave();
		break;
	case UM_A64SR_WHO:
		if (um_a64exec_on != 0 && um_a64_map_marked(current_map())) {
			rep->start = UM_A64_WHO;
		} else {
			error = EINVAL;
		}
		break;
	default:
		error = EINVAL;
		break;
	}
	if (error == 0) {
		error = SYSCTL_OUT(req, rep, sizeof(*rep));
	}
	kfree_type(struct um_a64sr_rep, rep);
	return error;
}
/* anyone may call: it changes only the calling process. Filling the common region is root's, once, under the checks of call 536 */
SYSCTL_PROC(_machdep_um, OID_AUTO, a64sr, CTLTYPE_OPAQUE | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_ANYBODY | CTLFLAG_MASKED,
    0, 0, um_sysctl_a64sr, "S,um_a64sr_rep", "um_a64sr: the shared arm64 cache of translated programs");

static int
um_sysctl_a64sr_st SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	const size_t len = 1024;
	char *buf = kalloc_data(len, Z_WAITOK | Z_NOFAIL | Z_ZERO);
	const int n = um_a64sr_report(buf, len), error = SYSCTL_OUT(req, buf, (size_t)n + 1);

	kfree_data(buf, len);
	return error;
}
SYSCTL_PROC(_machdep_um, OID_AUTO, a64sr_st, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_ANYBODY,
    0, 0, um_sysctl_a64sr_st, "A", "um_a64sr: counters");
