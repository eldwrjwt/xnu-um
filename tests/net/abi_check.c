/*
 * tests/net: host/backends/net/slirp_abi.h against the real <slirp/libslirp.h> (xnu-um-net image, libslirp-dev):
 * every field offset of SlirpConfig (up to version 4) and SlirpCb, and the function signatures.
 * Compile-time only; the binary prints one line.
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#include <slirp/libslirp.h>
#include <stdio.h>
#include "slirp_abi.h"

#define SAME(f) _Static_assert(offsetof(SlirpConfig, f) == offsetof(struct umsl_config, f) && \
                               sizeof(((SlirpConfig *)0)->f) == sizeof(((struct umsl_config *)0)->f), "SlirpConfig." #f)
SAME(version); SAME(restricted); SAME(in_enabled); SAME(vnetwork); SAME(vnetmask); SAME(vhost); SAME(in6_enabled);
SAME(vprefix_addr6); SAME(vprefix_len); SAME(vhost6); SAME(vhostname); SAME(tftp_server_name); SAME(tftp_path);
SAME(bootfile); SAME(vdhcp_start); SAME(vnameserver); SAME(vnameserver6); SAME(vdnssearch); SAME(vdomainname);
SAME(if_mtu); SAME(if_mru); SAME(disable_host_loopback); SAME(enable_emu); SAME(outbound_addr); SAME(outbound_addr6);
SAME(disable_dns); SAME(disable_dhcp);
#undef SAME
#define SAMECB(f) _Static_assert(offsetof(SlirpCb, f) == offsetof(struct umsl_cb, f), "SlirpCb." #f)
SAMECB(send_packet); SAMECB(guest_error); SAMECB(clock_get_ns); SAMECB(timer_new); SAMECB(timer_free); SAMECB(timer_mod);
SAMECB(register_poll_fd); SAMECB(unregister_poll_fd); SAMECB(notify); SAMECB(init_completed); SAMECB(timer_new_opaque);
_Static_assert(sizeof(SlirpCb) == sizeof(struct umsl_cb), "SlirpCb size");
_Static_assert(sizeof(SlirpTimerId) == sizeof(umsl_timer_id), "SlirpTimerId size");
_Static_assert((int)SLIRP_POLL_IN == (int)UMSL_POLL_IN && (int)SLIRP_POLL_OUT == (int)UMSL_POLL_OUT && (int)SLIRP_POLL_PRI == (int)UMSL_POLL_PRI &&
               (int)SLIRP_POLL_ERR == (int)UMSL_POLL_ERR && (int)SLIRP_POLL_HUP == (int)UMSL_POLL_HUP, "poll flags");
_Static_assert(UMSL_CONFIG_VERSION <= SLIRP_CONFIG_VERSION_MAX, "config version");

int main(void)
{
	/* signatures: these assignments fail to compile on any mismatch */
	struct umsl_api a;
	a.slirp_new = (Slirp * (*)(const struct umsl_config *, const struct umsl_cb *, void *))0;
	Slirp *(*n)(const SlirpConfig *, const SlirpCb *, void *) = slirp_new;
	void (*fill)(Slirp *, uint32_t *, SlirpAddPollCb, void *) = slirp_pollfds_fill;
	a.slirp_pollfds_fill = fill;
	void (*poll)(Slirp *, int, SlirpGetREventsCb, void *) = slirp_pollfds_poll;
	a.slirp_pollfds_poll = poll;
	a.slirp_input = slirp_input;
	a.slirp_cleanup = slirp_cleanup;
	a.slirp_version_string = slirp_version_string;
	(void)n;
	(void)a;
	printf("PASS abi: slirp_abi.h matches <slirp/libslirp.h> %s (SlirpConfig v%u fields, SlirpCb, signatures)\n",
	       SLIRP_VERSION_STRING, UMSL_CONFIG_VERSION);
	return 0;
}
