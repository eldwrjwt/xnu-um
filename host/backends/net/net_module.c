/*
 * Glue between the net0 backend (umnet.c) and host/runtime (UM_HOST_MODULE, um_dev_register).
 *
 *   --net slirp[,mac=02:00:00:00:00:01][,pcap=FILE][,deny=CIDR[:CIDR...]][,nodefaultdeny=1][,slots=N][,ipv6=auto|on|off]
 *              [,mtu=1280..65520 (default 16384: large-MTU link, ring v2.1)][,csum=0 (no checksum offload)][,prof=1]
 *   (deny= takes IPv4 networks; IPv6: fd00:ec2::254 is always denied unless nodefaultdeny=1)
 *
 * Networking is OFF unless --net is given (and its value is not "off" or "0"): without it no "net0" device is
 * registered, libslirp is never loaded, and the guest's dev_open("net0") fails with ENXIO. tools/run-macos.sh passes
 * --net only with NET=1. Outbound-only NAT; see umnet.h for the policy. CIDRs in deny= are ':'-separated because
 * ',' separates options.
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "runtime/runtime.h"
#include "umnet.h"
#include <um/dev_net.h>

static struct umnet_cfg g_cfg;
static struct umsl_api g_api;
static char g_pcap[1024];
static struct umnet_dev *g_dev;

static void raise_irq(void *ctx) { um_dev_irq((uint32_t)(uintptr_t)ctx); }
static void net_log(void *ctx, const char *msg) { (void)ctx; um_log("net0: %s", msg); }

static int64_t net_open(void *ctx, struct um_dev_info *info)
{
	(void)ctx;
	if (__atomic_load_n(&g_dev, __ATOMIC_ACQUIRE))
		return -16; /* EBUSY: single open */
	struct umnet_env env = { .shm = um_phys_to_host(info->shm_pa), .shm_size = info->shm_size,
	                         .ram = um_physmem_map(), .ram_pa = um_physmem_base(), .ram_size = um_physmem_size(),
	                         .raise_irq = raise_irq, .log = net_log, .ctx = (void *)(uintptr_t)info->dev_id };
	struct umnet_dev *d = NULL;
	int r = umnet_create(&env, &g_cfg, &g_api, &d);
	if (r < 0) {
		um_log("net0: cannot start the backend: %s", strerror(-r));
		return um_err(-r);
	}
	__atomic_store_n(&g_dev, d, __ATOMIC_RELEASE);
	um_log("net0: open: shm %#llx+%#llx, irq %u (outbound-only NAT 10.0.2.0/24)", (unsigned long long)info->shm_pa,
	       (unsigned long long)info->shm_size, info->irq_line);
	return 0;
}

static void net_notify(void *ctx, uint32_t q)
{
	(void)ctx;
	umnet_notify(__atomic_load_n(&g_dev, __ATOMIC_ACQUIRE), q);
}

static int64_t net_close(void *ctx)
{
	(void)ctx;
	struct umnet_dev *d = __atomic_exchange_n(&g_dev, NULL, __ATOMIC_ACQ_REL);
	if (d) {
		struct umnet_stats st;
		umnet_get_stats(d, &st);
		um_log("net0: close: tx %llu (%llu dropped, %llu denied), rx %llu (%llu dropped)",
		       (unsigned long long)st.tx_frames, (unsigned long long)st.tx_dropped, (unsigned long long)st.tx_denied,
		       (unsigned long long)st.rx_frames, (unsigned long long)st.rx_dropped);
		umnet_destroy(d);
	}
	return 0;
}

static int parse_mac(const char *s, uint8_t m[6])
{
	unsigned v[6];
	if (sscanf(s, "%x:%x:%x:%x:%x:%x", &v[0], &v[1], &v[2], &v[3], &v[4], &v[5]) != 6)
		return -1;
	for (int i = 0; i < 6; i++) {
		if (v[i] > 255) return -1;
		m[i] = (uint8_t)v[i];
	}
	return (m[0] & 1) ? -1 : 0;   /* no multicast source address */
}

static void net_install(struct um_hostops *ops)
{
	(void)ops;
	const char *o = um_opt_get("net", 0);
	if (!o || !strcmp(o, "off") || !strcmp(o, "0"))
		return;   /* off by default */
	char v[512], err[512];
	umnet_cfg_default(&g_cfg);
	g_cfg.verbose = um_verbose;
	if (um_opt_kv(o, "mac", v, sizeof(v)) && parse_mac(v, g_cfg.mac)) {
		um_log("--net: bad mac=%s; networking stays off", v);
		return;
	}
	if (um_opt_kv(o, "pcap", g_pcap, sizeof(g_pcap)))
		g_cfg.pcap_path = g_pcap;
	if (um_opt_kv(o, "nodefaultdeny", v, sizeof(v)) && atoi(v))
		g_cfg.no_default_deny = 1;
	if (um_opt_kv(o, "ipv6", v, sizeof(v))) {
		if (!strcmp(v, "on") || !strcmp(v, "1"))
			g_cfg.ipv6 = UMNET_IPV6_ON;
		else if (!strcmp(v, "off") || !strcmp(v, "0"))
			g_cfg.ipv6 = UMNET_IPV6_OFF;
		else if (strcmp(v, "auto")) {
			um_log("--net: bad ipv6=%s (on, off, auto); networking stays off", v);
			return;
		}
	}
	if (um_opt_kv(o, "prof", v, sizeof(v)) && atoi(v))
		g_cfg.prof = 1;
	if (um_opt_kv(o, "mtu", v, sizeof(v))) {
		unsigned long m = strtoul(v, NULL, 0);
		if (m < 1280 || m > UMNET_MTU_MAX) {
			um_log("--net: bad mtu=%s (1280..%u); networking stays off", v, UMNET_MTU_MAX);
			return;
		}
		g_cfg.mtu = (uint32_t)m;
	}
	if (um_opt_kv(o, "csum", v, sizeof(v)) && !atoi(v))
		g_cfg.no_csum = 1;
	if (um_opt_kv(o, "slots", v, sizeof(v)))
		g_cfg.tx_slots = g_cfg.rx_slots = (uint32_t)strtoul(v, NULL, 0);
	if (um_opt_kv(o, "deny", v, sizeof(v))) {
		char *save = NULL;
		for (char *t = strtok_r(v, ":", &save); t; t = strtok_r(NULL, ":", &save))
			if (umnet_cfg_add_deny(&g_cfg, t)) {
				um_log("--net: bad deny network %s; networking stays off", t);
				return;
			}
	}
	if (umsl_load(&g_api, err, sizeof(err))) {
		um_log("--net: %s; networking stays off", err);
		return;
	}
	struct um_dev_backend be = { .name = "net0", .type = UMNET_DEV_TYPE, .nqueues = UMNET_NQUEUES,
	                             .shm_size = umnet_shm_size(&g_cfg), .open = net_open, .notify = net_notify,
	                             .close = net_close };
	if (um_dev_register(&be)) {
		um_log("--net: device registry full; networking stays off");
		return;
	}
	um_log("net0: registered (libslirp %s, outbound-only NAT, guest 10.0.2.15, gateway 10.0.2.2, dns 10.0.2.3)",
	       g_api.slirp_version_string());
}
UM_HOST_MODULE(net, 310, net_install);
