/*
 * xnu-um: machdep.um.shm and machdep.um.shm_left (um_shm.c): shared and purgeable memory whose pages Linux owns.
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 * UM-COMPONENT: bsd
 */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/sysctl.h>
#include <sys/kauth.h>

int um_shm_report(char *buf, size_t len);
int um_shm_left_report(char *buf, size_t len);

SYSCTL_DECL(_machdep_um);

/* arg1: the report */
static int
um_sysctl_shm SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg2)
	static char buf[4096];
	static int busy;

	/* it holds a lock of all programs for long */
	if (!kauth_cred_issuser(kauth_cred_get())) {
		return EPERM;
	}
	if (__atomic_exchange_n(&busy, 1, __ATOMIC_ACQUIRE)) {
		return EBUSY;
	}
	const int n = ((int (*)(char *, size_t))arg1)(buf, sizeof(buf));
	const int e = SYSCTL_OUT(req, buf, (size_t)n + 1);
	__atomic_store_n(&busy, 0, __ATOMIC_RELEASE);
	return e;
}
SYSCTL_PROC(_machdep_um, OID_AUTO, shm, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
    (void *)um_shm_report, 0, um_sysctl_shm, "A", "um_shm.c: slots, records, counters, reasons for not taking");
SYSCTL_PROC(_machdep_um, OID_AUTO, shm_left, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
    (void *)um_shm_left_report, 0, um_sysctl_shm, "A", "um_shm.c: pages of taken objects that are XNU's, by reason");

#if XNU_UM_TESTS
uint64_t um_shm_refuse_test(const uint32_t *nth);

/* machdep.um.shm_refuse: how many objects mapped by several tasks were refused on purpose. New value N: all but one of N, 0: none */
static int
um_sysctl_shm_refuse SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	uint32_t nth = 0;

	if (!kauth_cred_issuser(kauth_cred_get())) {
		return EPERM;
	}
	if (req->newptr != USER_ADDR_NULL) {
		const int e = SYSCTL_IN(req, &nth, sizeof(nth));
		if (e != 0) {
			return e;
		}
	}
	const uint64_t n = um_shm_refuse_test(req->newptr != USER_ADDR_NULL ? &nth : NULL);
	return SYSCTL_OUT(req, &n, sizeof(n));
}
SYSCTL_PROC(_machdep_um, OID_AUTO, shm_refuse, CTLTYPE_QUAD | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_MASKED, 0, 0,
    um_sysctl_shm_refuse, "QU", "um_shm.c: refuse objects, for a test");
#endif
