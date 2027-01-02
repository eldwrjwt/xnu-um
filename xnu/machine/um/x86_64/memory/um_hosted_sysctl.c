/*
 * xnu-um: machdep.um.hosted* (um_hosted.c, um_native.c) and machdep.um.hand (um_hand.c): host-owned private memory, its reports
 * and its switches. Test builds only
 * (XNU_UM_TESTS=1); a product kernel has none of them.
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 * UM-COMPONENT: bsd
 */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/sysctl.h>

#if XNU_UM_TESTS
int um_hosted_report(char *buf, size_t len);
int um_hosted_cb_report(char *buf, size_t len);
int um_hosted_m1_report(char *buf, size_t len);
int um_hosted_me_report(char *buf, size_t len);
int um_hosted_zero_report(char *buf, size_t len);
int um_hosted_qdiff_report(char *buf, size_t len);
int um_hand_report(char *buf, size_t len);
int um_hosted_room_report(char *buf, size_t len);
int um_ho_rf_str(char *buf, size_t sz);

SYSCTL_DECL(_machdep_um);

/* arg1: the report */
static int
um_sysctl_hosted SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg2)
	static char buf[4096];
	static int busy;

	if (__atomic_exchange_n(&busy, 1, __ATOMIC_ACQUIRE)) {
		return EBUSY;
	}
	const int n = ((int (*)(char *, size_t))arg1)(buf, sizeof(buf));
	const int e = SYSCTL_OUT(req, buf, (size_t)n + 1);
	__atomic_store_n(&busy, 0, __ATOMIC_RELEASE);
	return e;
}
SYSCTL_PROC(_machdep_um, OID_AUTO, hosted, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
    (void *)um_hosted_report, 0, um_sysctl_hosted, "A", "host-owned private memory: objects, bytes charged, conversions by caller");
SYSCTL_PROC(_machdep_um, OID_AUTO, hosted_cb, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
    (void *)um_hosted_cb_report, 0, um_sysctl_hosted, "A", "the last footprint callbacks: process, critical or warning, ledger balance, time");
SYSCTL_PROC(_machdep_um, OID_AUTO, hosted_m1, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
    (void *)um_hosted_m1_report, 0, um_sysctl_hosted, "A", "host-owned malloc zones: bound, present, partial unmaps, refusals, pages taken back");
SYSCTL_PROC(_machdep_um, OID_AUTO, hosted_me, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_MASKED,
    (void *)um_hosted_me_report, 0, um_sysctl_hosted, "A", "the caller: ledger, bound, what Linux holds, memory on its way to XNU");
SYSCTL_PROC(_machdep_um, OID_AUTO, hosted_zero, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_MASKED,
    (void *)um_hosted_zero_report, 0, um_sysctl_hosted, "A", "read-only pieces that hold nothing and are not charged: of the caller, and of all");
SYSCTL_PROC(_machdep_um, OID_AUTO, hosted_qdiff, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_MASKED,
    (void *)um_hosted_qdiff_report, 0, um_sysctl_hosted, "A", "counts every task both ways: how much more, and never less, the host's own count is");
SYSCTL_PROC(_machdep_um, OID_AUTO, hosted_room, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
    (void *)um_hosted_room_report, 0, um_sysctl_hosted, "A",
    "memory that the host can still give: looks, the least seen, programs ended");
SYSCTL_PROC(_machdep_um, OID_AUTO, hosted_rf, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
    (void *)um_ho_rf_str, 0, um_sysctl_hosted, "A",
    "copies in, late settling, grants without a free account, due looks (told, not found yet, dropped), refusals");
SYSCTL_PROC(_machdep_um, OID_AUTO, hand, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
    (void *)um_hand_report, 0, um_sysctl_hosted, "A", "handed-over shared-region copies: counters, and the checker of the caller");

extern uint32_t um_hosted_bytes, um_hosted_quick, um_hosted_gone_kb, um_hosted_split, um_hosted_advice, um_hosted_fork, um_hosted_fork_min_kb;
SYSCTL_UINT(_machdep_um, OID_AUTO, hosted_bytes, CTLFLAG_RW | CTLFLAG_LOCKED, &um_hosted_bytes, 0, "1: host-owned memory stays where stock copies bytes");
SYSCTL_UINT(_machdep_um, OID_AUTO, hosted_quick, CTLFLAG_RW | CTLFLAG_LOCKED, &um_hosted_quick, 0,
    "host-owned memory that is there: 1 the host's own count of anonymous pages, 0 page map scans");
SYSCTL_UINT(_machdep_um, OID_AUTO, hosted_gone_kb, CTLFLAG_RW | CTLFLAG_LOCKED, &um_hosted_gone_kb, 0,
    "a count before an unmap only once this much went since the last one (0: always)");
SYSCTL_UINT(_machdep_um, OID_AUTO, hosted_split, CTLFLAG_RW | CTLFLAG_LOCKED, &um_hosted_split, 0, "measure where the time of free advice goes");
SYSCTL_UINT(_machdep_um, OID_AUTO, hosted_advice, CTLFLAG_RW | CTLFLAG_LOCKED, &um_hosted_advice, 0,
    "free advice on host-owned memory goes to Linux (0: the range is converted)");
SYSCTL_UINT(_machdep_um, OID_AUTO, hosted_fork_min_kb, CTLFLAG_RW | CTLFLAG_LOCKED, &um_hosted_fork_min_kb, 0,
    "with less touched host-owned memory a fork copies it (0: never)");
SYSCTL_UINT(_machdep_um, OID_AUTO, hosted_fork, CTLFLAG_RW | CTLFLAG_LOCKED, &um_hosted_fork, 0,
    "1: a fork leaves host-owned memory to Linux to copy on write (um_hosted.c um_hofk_*)");
#endif /* XNU_UM_TESTS */
