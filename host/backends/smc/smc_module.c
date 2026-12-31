/*
 * Glue between the virtual Apple SMC (smc.c) and host/runtime (UM_HOST_MODULE): fills the hostops slot
 * smc_read_key (include/um/PROPOSALS.md P-SMC1).
 *
 *   XNU_UM_OSK_FILE=FILE   an SMC with the user's own OSK0/OSK1 (FILE: 64 printable bytes, OSK0 then OSK1)
 *   --smc osk=FILE         the same (wins over the environment)
 *   --smc on               an SMC without OSK keys (OSK0/OSK1 answer key-not-found)
 *   --smc off              no SMC even if XNU_UM_OSK_FILE is set
 * Without any of them the slot stays NULL: the guest has no SMC (drivers/UMSMC publishes nothing), as before.
 * A key file that cannot be used (missing, wrong size, not printable) is fatal: booting Apple's DSMOS kext against
 * an SMC without the keys it expects panics the guest, so the host refuses to start instead.
 * The file is read once here; its bytes are never printed (only the path and the length are).
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "runtime/runtime.h"
#include "smc.h"

static void smc_log(const char *msg) { um_log("%s", msg); }

static void smc_exit_report(void)
{
	if (um_verbose) {
		char b[512];
		umsmc_stats(b, sizeof(b));
		um_log("smc: key reads (names only): %s", b[0] ? b : "none");
	}
	umsmc_fini();   /* wipe the key page */
}

#ifdef UM_HOSTOPS_SMC
static int64_t op_smc_read_key(uint32_t key, void *buf, uint32_t len)
{
	int64_t r = umsmc_read_key(key, buf, len);
	return r < 0 ? um_err((int)-r) : r;
}
#endif

static void smc_install(struct um_hostops *ops)
{
	const char *o = um_opt_get("smc", 0);
	const char *env = getenv("XNU_UM_OSK_FILE");
	char path[4096] = "";
	int on = 0;
	if (o && (!strcmp(o, "off") || !strcmp(o, "0")))
		return;
	if (o && um_opt_kv(o, "osk", path, sizeof(path)))
		on = 1;
	else if (o && (!strcmp(o, "on") || !strcmp(o, "1")))
		on = 1;
	else if (o) {
		um_log("smc: --smc %s: want on, off or osk=FILE", o);
		exit(2);
	}
	if (!path[0] && env && *env && !(o && (!strcmp(o, "on") || !strcmp(o, "1")))) {
		snprintf(path, sizeof(path), "%s", env);
		on = 1;
	}
	if (!on)
		return;
#ifdef UM_HOSTOPS_SMC
	char err[768];
	if (umsmc_init(path, smc_log, err, sizeof(err)) < 0) {
		um_log("%s; not starting (the DSMOS kext would panic the guest without its keys)", err);
		exit(2);
	}
	ops->smc_read_key = op_smc_read_key;
	atexit(smc_exit_report);
	um_log("smc: Apple SMC present (%s)", umsmc_has_osk() ? "OSK0/OSK1 from the key file" : "no OSK keys");
#else
	(void)ops;
	(void)smc_exit_report;
	(void)smc_log;
	um_log("smc: this host was built without the hostops smc_read_key slot (P-SMC1); the guest gets no SMC");
#endif
}

UM_HOST_MODULE(smc, 150, smc_install);
