/*
 * xnu-um host runtime: exit reports (P-EX1). A module registers a function at install time; um_host_exit (the
 * kernel's host_exit: platform halt, reboot, a requested exit) runs each once, in registration order, before the
 * memory report and _exit. Nothing runs them on a crash, a signal or a kill, so a missing line means "unknown".
 * A report must not block or take a lock another thread may hold (that thread may be stuck): read, print, return.
 * The one bounded exception: the PCI slot's report (dev/pci/pcislot_module.c) tells its device to leave and may
 * wait up to 450 ms in all (250 ms for the BYE send, 200 ms for the device to end); it takes no lock.
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#include "runtime_int.h"

#define UM_EXIT_REPORTS_MAX 8

static void (*g_reports[UM_EXIT_REPORTS_MAX])(void);
static unsigned g_nreports;   /* published with release after the slot is written */
static int g_ran;

int um_exit_report_register(void (*fn)(void))
{
	unsigned n = __atomic_load_n(&g_nreports, __ATOMIC_ACQUIRE);
	if (!fn || n >= UM_EXIT_REPORTS_MAX)
		return -1;
	g_reports[n] = fn;   /* install() runs on the main thread, one module at a time */
	__atomic_store_n(&g_nreports, n + 1, __ATOMIC_RELEASE);
	return 0;
}

void um_exit_reports_run(void)
{
	if (__atomic_exchange_n(&g_ran, 1, __ATOMIC_ACQ_REL))
		return;   /* once per process, also if two threads reach the exit at once */
	unsigned n = __atomic_load_n(&g_nreports, __ATOMIC_ACQUIRE);
	for (unsigned i = 0; i < n; i++)
		g_reports[i]();
}
