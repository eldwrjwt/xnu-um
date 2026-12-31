/*
 * xnu-um x86_64: machdep.um.pcislot, the PCI slot's counters (um_pcislot.c).
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * UM-COMPONENT: bsd
 *
 *   machdep.um.pcislot  (read) "on W windows N hits N reads N writes N decode_refused N check_refused N dead N
 *                       hostop_failed N user_refused N copyio_refused N max_wait_ns N irq_polls N" (max_wait_ns: the
 *                       longest pci_mmio, turn and answer together; the host's limit is not repeated here)
 */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/sysctl.h>
#include <stdbool.h>

int um_pcislot_snapshot(char *buf, int len);

SYSCTL_DECL(_machdep_um);

static int
um_sysctl_pcislot SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	char buf[512];
	int n = um_pcislot_snapshot(buf, (int)sizeof(buf));

	return SYSCTL_OUT(req, buf, (n > 0 && n < (int)sizeof(buf) ? (size_t)n : sizeof(buf) - 1) + 1);
}
SYSCTL_PROC(_machdep_um, OID_AUTO, pcislot, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
    0, 0, um_sysctl_pcislot, "A", "the PCI slot's register-window counters");
