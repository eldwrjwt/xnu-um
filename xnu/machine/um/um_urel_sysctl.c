/*
 * xnu-um: machdep.um.urel, shape D counters (um_urel.c; scratch nthreads PROTOTYPE).
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * UM-COMPONENT: bsd
 */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/sysctl.h>

#define UM_UREL_NSTAT_S 34      /* um_urel.h UM_UREL_NSTAT (the last 4, *_ns, are printed in ms) */
extern uint64_t um_urel_stat[];
extern bool um_urel_on;

SYSCTL_DECL(_machdep_um);

static int
um_sysctl_urel SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	static const char *const nm[UM_UREL_NSTAT_S] = {
		"releases", "lingered", "rt_sync", "blocks", "noblock", "ticks", "tick_stops", "aborts", "spurious",
		"again", "stale", "collects", "intrs", "pops", "prestop", "recalled", "recalls", "nice_set", "nice_recreate",
		"nice_tick", "ast_kicks", "capped", "recall_lt50us", "recall_lt200us", "recall_lt1ms", "recall_lt5ms",
		"recall_lt20ms", "recall_ge20ms", "recall_boosts", "stop_nice", "recall_wake_ms", "recall_coll_ms", "recall_ms", "user_ms"
	};
	char buf[1024];
	int n = snprintf(buf, sizeof(buf), "on %d", um_urel_on ? 1 : 0);

	for (int i = 0; i < UM_UREL_NSTAT_S && n > 0 && n < (int)sizeof(buf); i++) {
		uint64_t v = um_urel_stat[i];
		if (i >= UM_UREL_NSTAT_S - 4) {
			v /= 1000000;
		}
		n += snprintf(buf + n, sizeof(buf) - (size_t)n, " %s %llu", nm[i], (unsigned long long)v);
	}
	return SYSCTL_OUT(req, buf, strlen(buf) + 1);
}
SYSCTL_PROC(_machdep_um, OID_AUTO, urel, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_ANYBODY,
    0, 0, um_sysctl_urel, "A", "shape D (um_user_release): released user runs and their wakeups");
