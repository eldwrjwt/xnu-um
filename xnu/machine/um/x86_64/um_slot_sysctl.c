/*
 * xnu-um: machdep.um.slot, the shape B B0 slot census (um_slot.c; scratch nthreads PROTOTYPE, DESIGN-B.md §11).
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * UM-COMPONENT: bsd
 */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/sysctl.h>
#include <sys/kauth.h>

int um_slot_snapshot(char *buf, int len);
void um_slot_selftest(void);

SYSCTL_DECL(_machdep_um);

static int
um_sysctl_slot SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	static char buf[4096];
	static int busy;
	if (__atomic_exchange_n(&busy, 1, __ATOMIC_ACQUIRE)) {
		return EBUSY;
	}
	int n = um_slot_snapshot(buf, (int)sizeof(buf));
	int e = SYSCTL_OUT(req, buf, (n > 0 && n < (int)sizeof(buf) ? (size_t)n : sizeof(buf) - 1) + 1);
	__atomic_store_n(&busy, 0, __ATOMIC_RELEASE);
	return e;
}
SYSCTL_PROC(_machdep_um, OID_AUTO, slot, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_ANYBODY,
    0, 0, um_sysctl_slot, "A", "shape B B0: claim-on-entry slot census");

/* P-SYSRO: a read of machdep.um.slot used to run this on every "sysctl -a", for any user */
static int
um_sysctl_slot_test SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	static int busy;

	if (req->newptr != USER_ADDR_NULL) {
		if (!kauth_cred_issuser(kauth_cred_get())) {
			return EPERM;
		}
		if (__atomic_exchange_n(&busy, 1, __ATOMIC_ACQUIRE) != 0) {
			return EBUSY;
		}
		um_slot_selftest();
		__atomic_store_n(&busy, 0, __ATOMIC_RELEASE);
	}
	return SYSCTL_OUT(req, "see machdep.um.slot", sizeof("see machdep.um.slot"));
}
SYSCTL_PROC(_machdep_um, OID_AUTO, slot_test, CTLTYPE_STRING | CTLFLAG_RW | CTLFLAG_LOCKED,
    0, 0, um_sysctl_slot_test, "A", "root write runs the slot lock and SMR test; result in machdep.um.slot");
