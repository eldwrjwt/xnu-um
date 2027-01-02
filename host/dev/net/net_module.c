/*
 * Glue between the net0 device (umnet.c), its NAT helper (xnu-um-net, natmain.c) and host/core (UM_HOST_MODULE,
 * um_dev_register, um_helper_spawn). The same in both host modes.
 *
 *   --net slirp[,mac=02:00:00:00:00:01][,pcap=FILE][,deny=CIDR[:CIDR...]][,slots=N][,ipv6=auto|on|off]
 *              [,mtu=1280..65520 (default 16384: large-MTU link, ring v2.1)][,csum=0 (no checksum offload)][,prof=1]
 *   (deny= takes IPv4 networks, ':'-separated because ',' separates options; the fixed denies of netpol.h always
 *   hold)
 *
 * Networking is OFF unless --net is given (and its value is not "off" or "0"): without it no "net0" device is
 * registered, no helper runs, and the guest's dev_open("net0") fails with ENXIO. tools/run-macos.sh passes --net only
 * with NET=1. With it, the helper starts here (at start, so a missing libslirp shows at once), on one end of a
 * SOCK_SEQPACKET socketpair; the device gets the other end when the guest opens net0. If the helper ends, the link
 * goes down (one log line) and the guest goes on without network; it is not restarted.
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <net/if.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>
#include "runtime.h"
#include "um_helper.h"
#include "umnet.h"
#include <um/dev_net.h>
#if defined(UM_FAST)
#include "inproc.h"   /* um_ip_on, um_ip_hf_pa: the heap file (read_pa) */
#endif

#define LINK_BUF (4 << 20)   /* asked socket buffer per direction (the kernel caps it at net.core.wmem_max) */

static struct umnet_cfg g_cfg;
static char g_pcap[1024];
static struct umnet_dev *g_dev;
static struct um_helper *g_helper;
static int g_link = -1;
static int g_helper_gone;
static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;   /* g_dev against the helper's on_exit */

static void raise_irq(void *ctx) { um_dev_irq((uint32_t)(uintptr_t)ctx); }

/* TX segments outside guest RAM. In the fast mode the kernel's zones, and with them most mbufs, live in the heap
   file (um_heapf): their guest-physical addresses are in its window (IP_HFPA), which is no RAM. Those bytes are read
   from the file, page by page; anything else is refused */
static int read_pa(void *ctx, uint64_t pa, void *dst, uint32_t len)
{
	(void)ctx;
#if defined(UM_FAST)
	uint8_t *o = dst;
	while (len) {
		const uint32_t n = len < 4096 - (uint32_t)(pa & 4095) ? len : 4096 - (uint32_t)(pa & 4095);
		int fd;
		uint64_t off;
		if (!um_ip_on || !um_ip_hf_pa(pa, n, &fd, &off) || pread(fd, o, n, (off_t)off) != (ssize_t)n)
			return -1;
		pa += n;
		o += n;
		len -= n;
	}
	return 0;
#else
	(void)pa; (void)dst; (void)len;
	return -1;
#endif
}
static void net_log(void *ctx, const char *msg) { (void)ctx; um_log("net0: %s", msg); }

static void helper_exit(void *ctx, int ws)
{
	(void)ctx;
	char why[96];
	if (WIFEXITED(ws))
		snprintf(why, sizeof(why), "the NAT helper exited (status %d)", WEXITSTATUS(ws));
	else
		snprintf(why, sizeof(why), "the NAT helper was ended by signal %d", WIFSIGNALED(ws) ? WTERMSIG(ws) : 0);
	pthread_mutex_lock(&g_mu);
	g_helper_gone = 1;
	if (g_dev)
		umnet_link_down(g_dev, why);   /* the one line (or none: the device saw the link end first) */
	else
		um_log("net0: %s; the guest has no network", why);
	pthread_mutex_unlock(&g_mu);
}

static int64_t net_open(void *ctx, struct um_dev_info *info)
{
	(void)ctx;
	if (__atomic_load_n(&g_dev, __ATOMIC_ACQUIRE))
		return -16; /* EBUSY: single open */
	struct umnet_env env = { .shm = um_phys_to_host(info->shm_pa), .shm_size = info->shm_size,
	                         .ram = um_physmem_map(), .ram_pa = um_physmem_base(), .ram_size = um_physmem_size(),
	                         .read_pa = read_pa, .raise_irq = raise_irq, .log = net_log,
	                         .ctx = (void *)(uintptr_t)info->dev_id };
	struct umnet_dev *d = NULL;
	pthread_mutex_lock(&g_mu);
	int r = umnet_create(&env, &g_cfg, g_helper_gone ? -1 : g_link, &d);
	if (r >= 0)
		__atomic_store_n(&g_dev, d, __ATOMIC_RELEASE);
	pthread_mutex_unlock(&g_mu);
	if (r < 0) {
		um_log("net0: cannot start the device: %s", strerror(-r));
		return um_err(-r);
	}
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
	pthread_mutex_lock(&g_mu);
	struct umnet_dev *d = __atomic_exchange_n(&g_dev, NULL, __ATOMIC_ACQ_REL);
	pthread_mutex_unlock(&g_mu);
	if (d) {
		struct umnet_stats st;
		umnet_get_stats(d, &st);
		um_log("net0: close: tx %llu (%llu dropped, %llu denied), rx %llu (%llu dropped), link %s",
		       (unsigned long long)st.tx_frames, (unsigned long long)st.tx_dropped, (unsigned long long)st.tx_denied,
		       (unsigned long long)st.rx_frames, (unsigned long long)st.rx_dropped, st.link_up ? "up" : "down");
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

/* the helper and its link; 0, or -1 (logged) */
static int hexval(char c) { return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1; }

/* the network namespace's own interface addresses (the helper's too: it keeps this namespace) into the table: IPv4
   by SIOCGIFCONF, IPv6 from /proc/net/if_inet6. Loopback and link-local are refused anyway and left out */
static void own_addrs(struct umnp *p)
{
	int s = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
	if (s >= 0) {
		static struct ifreq rq[64];
		struct ifconf ic = { .ifc_len = sizeof(rq), .ifc_req = rq };
		if (!ioctl(s, SIOCGIFCONF, &ic))
			for (int i = 0; i < ic.ifc_len / (int)sizeof(rq[0]); i++) {
				const struct sockaddr_in *a = (const struct sockaddr_in *)(const void *)&rq[i].ifr_addr;
				const uint32_t v = ntohl(a->sin_addr.s_addr);
				if (a->sin_family == AF_INET && umnp_check4(p, v) == UMNP_OK && umnp_add_own4(p, v))
					um_log("net0: more than %d own IPv4 addresses; the rest stay reachable", UMNP_MAX_OWN);
			}
		close(s);
	}
	int fd = open("/proc/net/if_inet6", O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return;
	static char b[8192];
	ssize_t n = read(fd, b, sizeof(b) - 1);
	close(fd);
	if (n <= 0)
		return;
	b[n] = 0;
	for (char *l = b; *l; ) {   /* "20010db8000000000000000000000001 02 40 00 80 eth0" */
		uint8_t a[16];
		int ok = 1;
		for (int i = 0; i < 16 && ok; i++) {
			const int h = hexval(l[2 * i]), lo = h < 0 ? -1 : hexval(l[2 * i + 1]);
			ok = h >= 0 && lo >= 0;
			a[i] = (uint8_t)(h << 4 | lo);
		}
		if (ok && umnp_check6(p, a) == UMNP_OK && umnp_add_own6(p, a))
			um_log("net0: more than %d own IPv6 addresses; the rest stay reachable", UMNP_MAX_OWN);
		char *e = strchr(l, '\n');
		if (!e)
			break;
		l = e + 1;
	}
}

static int start_helper(const char *ipv6)
{
	int sp[2];
	if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sp)) {
		um_log("--net: socketpair: %s; networking stays off", strerror(errno));
		return -1;
	}
	const int bs = LINK_BUF;
	for (int i = 0; i < 2; i++) {
		setsockopt(sp[i], SOL_SOCKET, SO_SNDBUF, &bs, sizeof(bs));
		setsockopt(sp[i], SOL_SOCKET, SO_RCVBUF, &bs, sizeof(bs));
	}
	static char a_mtu[32], a_ipv6[32], a_verbose[32], a_pol[4 + UMNP_ARG_MAX];
	static char e_lib[1100], e_resolv[1100];
	const uint32_t mtu = g_cfg.mtu ? g_cfg.mtu : UMNET_MTU_DEFAULT;
	snprintf(a_mtu, sizeof(a_mtu), "mtu=%u", mtu);
	snprintf(a_ipv6, sizeof(a_ipv6), "ipv6=%s", ipv6);
	snprintf(a_verbose, sizeof(a_verbose), "verbose=%d", g_cfg.verbose ? 1 : 0);
	memcpy(a_pol, "pol=", 4);
	if (umnp_to_arg(&g_cfg.pol, a_pol + 4, sizeof(a_pol) - 4)) {
		um_log("--net: policy table too long; networking stays off");
		close(sp[0]);
		close(sp[1]);
		return -1;
	}
	const char *argv[] = { a_mtu, a_ipv6, a_verbose, a_pol, NULL };
	/* the environment: nothing of the host's but these two (a libslirp elsewhere, a resolv.conf for tests) */
	const char *env[3];
	int ne = 0;
	const char *v = getenv("XNU_UM_LIBSLIRP");
	if (v && *v && (size_t)snprintf(e_lib, sizeof(e_lib), "XNU_UM_LIBSLIRP=%s", v) < sizeof(e_lib))
		env[ne++] = e_lib;
	v = getenv("XNU_UM_NET_RESOLV");
	if (v && *v && (size_t)snprintf(e_resolv, sizeof(e_resolv), "XNU_UM_NET_RESOLV=%s", v) < sizeof(e_resolv))
		env[ne++] = e_resolv;
	env[ne] = NULL;
	struct um_helper_cfg c = {
		.name = "xnu-um-net", .argv = argv, .env = env, .pass_host_env = 0, .fds = &sp[1], .nfds = 1,
		.watch_fd = -1, .rlimit_data = 1ull << 30, .rlimit_nofile = 4096, .oom_score_adj = 500,
		.require_ns = 0, .keep_net = 1, .on_exit = helper_exit,
	};
	const char *why = NULL;
	int r = um_helper_spawn(&c, &g_helper, &why);
	close(sp[1]);
	if (r) {
		um_log("--net: cannot start the NAT helper xnu-um-net: %s (%s); networking stays off", strerror(-r),
		       why ? why : "?");
		close(sp[0]);
		return -1;
	}
	g_link = sp[0];
	return 0;
}

static void net_install(struct um_hostops *ops)
{
	(void)ops;
	const char *o = um_opt_get("net", 0);
	if (!o || !strcmp(o, "off") || !strcmp(o, "0"))
		return;   /* off by default */
	char v[512];
	umnet_cfg_default(&g_cfg);
	g_cfg.verbose = um_verbose;
	g_cfg.peer_name = "NAT helper xnu-um-net";
	if (um_opt_kv(o, "mac", v, sizeof(v)) && parse_mac(v, g_cfg.mac)) {
		um_log("--net: bad mac=%s; networking stays off", v);
		return;
	}
	if (um_opt_kv(o, "pcap", g_pcap, sizeof(g_pcap)))
		g_cfg.pcap_path = g_pcap;
	const char *ipv6 = "auto";
	if (um_opt_kv(o, "ipv6", v, sizeof(v))) {
		if (!strcmp(v, "on") || !strcmp(v, "1"))
			ipv6 = "on";
		else if (!strcmp(v, "off") || !strcmp(v, "0"))
			ipv6 = "off";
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
			if (umnp_add_deny(&g_cfg.pol, t)) {
				um_log("--net: bad deny network %s; networking stays off", t);
				return;
			}
	}
	own_addrs(&g_cfg.pol);
	if (start_helper(ipv6))
		return;
	struct um_dev_backend be = { .name = "net0", .type = UMNET_DEV_TYPE, .nqueues = UMNET_NQUEUES,
	                             .shm_size = umnet_shm_size(&g_cfg), .open = net_open, .notify = net_notify,
	                             .close = net_close };
	if (um_dev_register(&be)) {
		um_log("--net: device registry full; networking stays off");
		um_helper_stop(g_helper);
		g_helper = NULL;
		return;
	}
	um_log("net0: registered (NAT helper xnu-um-net pid %d, outbound-only NAT, guest 10.0.2.15, gateway 10.0.2.2, "
	       "dns 10.0.2.3; %u IPv4 and %u IPv6 addresses of this host refused)", (int)um_helper_pid(g_helper),
	       g_cfg.pol.nown4, g_cfg.pol.nown6);
}
UM_HOST_MODULE(net, 310, net_install);
