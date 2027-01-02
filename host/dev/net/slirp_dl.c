/*
 * dlopen of libslirp.so.0 for the NAT helper xnu-um-net (natmain.c, see slirp_abi.h). Only the helper loads it, and
 * only when --net is given, so a host without libslirp runs fine with networking off.
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#define _GNU_SOURCE
#include "slirp_abi.h"
#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int umsl_load(struct umsl_api *api, char *err, size_t errlen)
{
	static void *h;
	const char *lib = getenv("XNU_UM_LIBSLIRP");
	if (!lib || !*lib)
		lib = "libslirp.so.0";
	if (!h)
		h = dlopen(lib, RTLD_NOW | RTLD_LOCAL);
	if (!h) {
		snprintf(err, errlen, "dlopen %s: %s (install libslirp0)", lib, dlerror());
		return -1;
	}
	memset(api, 0, sizeof(*api));
#define SYM(n) do { *(void **)&api->n = dlsym(h, #n); if (!api->n) { snprintf(err, errlen, "%s: no symbol %s", lib, #n); return -1; } } while (0)
	SYM(slirp_new);
	SYM(slirp_cleanup);
	SYM(slirp_pollfds_fill);
	SYM(slirp_pollfds_poll);
	SYM(slirp_input);
	SYM(slirp_handle_timer);
	SYM(slirp_version_string);
#undef SYM
	/* SlirpConfig version 4 needs libslirp >= 4.5 (disable_dhcp, timer_new_opaque) */
	const char *v = api->slirp_version_string();
	unsigned maj = 0, min = 0;
	if (sscanf(v, "%u.%u", &maj, &min) != 2 || maj != 4 || min < 5) {
		snprintf(err, errlen, "%s: version %s, need 4.5 or newer 4.x", lib, v);
		return -1;
	}
	return 0;
}
