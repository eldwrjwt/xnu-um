/*
 * xnu-um-net: the user-mode NAT as its own process (the back end of net0's link, umnet.h), for both host modes.
 *
 * libslirp (libslirp.so.0, loaded at run time, slirp_dl.c) runs here and nowhere else: the fast host is one static
 * program whose memory its guest processes share, and cannot load a shared library. The host spawns this program
 * through core/helper.c (name "xnu-um-net", next to the host binary or $XNU_UM_NET_PATH):
 *   fd 3  the helper control socket (its end means the host is gone: exit);
 *   fd 4  the link: AF_UNIX SOCK_SEQPACKET, one Ethernet frame per packet each way (its end: exit);
 *   argv  mtu=N ipv6=on|off|auto verbose=0|1 pol=<netpol.h table, umnp_to_arg>.
 * It keeps the host's network namespace (cfg keep_net), gets its own user, IPC and mount namespaces where the host
 * allows them, opens what it needs (libslirp, resolv.conf, the audit's /proc files, its DNS sockets), creates the
 * NAT, and then locks itself down (um_sandbox_lock, net profile: no files, no exec, no PROT_EXEC, IPv4/IPv6 sockets
 * only, no bind or listen) before it reads the first guest frame.
 *
 * One thread: poll on the link, the control socket, the DNS back end's sockets and libslirp's sockets; guest frames
 * go into libslirp (queries to the DNS address to natdns.c instead), what libslirp sends goes onto the link in
 * batches (sendmmsg). Frames wait in a bounded queue (4 MiB) while the link is full; when it is nearly full,
 * libslirp is not serviced until the host side reads again (back pressure onto the host's sockets); what still does
 * not fit is dropped, as on a congested link.
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#define _GNU_SOURCE
#include "um_helper.h"
#include "nataudit.h"
#include "natdns.h"
#include "natguard.h"
#include "netpol.h"
#include "slirp_abi.h"
#include <arpa/inet.h>
#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#define LINK_FD    UM_HELPER_FD_FIRST
#define NB         16u                  /* frames per recvmmsg / sendmmsg */
#define MAX_TIMERS 8u
#define OUTQ_BYTES (4u << 20)           /* frames waiting for room on the link, at most */
#define MAX_PEERS  64u                  /* DNS queries in flight */
#define AUDIT_MS   30000

struct timer {
	int used, armed, opaque_kind;
	umsl_timer_cb cb;
	void *cb_opaque;
	umsl_timer_id id;
	int64_t expire_ms;
};

static struct {
	struct umsl_api api;
	Slirp *slirp;
	struct umnp pol;
	uint32_t mtu, max_frame;
	int verbose;
	struct pollfd *pfd;
	unsigned npfd, pfdcap;
	struct timer timers[MAX_TIMERS];
	/* RX from the link */
	uint8_t *rxb[NB];
	/* to the link: a ring of copies */
	uint8_t **oq;
	uint32_t *oq_len;
	unsigned oq_cap, oq_head, oq_n;
	/* DNS */
	const struct natdns_backend *dns;
	void *dns_b;
	struct { uint32_t tag; int used; struct natdns_peer p; } peers[MAX_PEERS];
	uint32_t peer_gen;
	struct nataudit audit;
	uint64_t in_frames, out_frames, out_dropped, dns_q, dns_a, dns_unanswered, dns_dropped;
	int dead;
} g;

static void hlog(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void hlog(const char *fmt, ...)
{
	char b[1024];
	int n = snprintf(b, sizeof(b), "xnu-um-net: ");
	va_list ap;
	va_start(ap, fmt);
	int m = vsnprintf(b + n, sizeof(b) - (size_t)n - 1, fmt, ap);
	va_end(ap);
	n += m < 0 ? 0 : m < (int)(sizeof(b) - (size_t)n - 1) ? m : (int)(sizeof(b) - (size_t)n - 2);
	b[n++] = '\n';
	(void)!write(2, b, (size_t)n);
}

static int64_t mono_ns(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return (int64_t)t.tv_sec * 1000000000 + t.tv_nsec;
}
static int64_t mono_ms(void) { return mono_ns() / 1000000; }

/* ---------------- to the link ---------------- */

/* 0 all sent, 1 the link is full (frames stay queued), -1 the link failed */
static int oq_flush(void)
{
	while (g.oq_n) {
		struct mmsghdr m[NB];
		struct iovec v[NB];
		unsigned k = g.oq_n < NB ? g.oq_n : NB;
		memset(m, 0, sizeof(m));
		for (unsigned i = 0; i < k; i++) {
			const unsigned q = (g.oq_head + i) % g.oq_cap;
			v[i] = (struct iovec){ g.oq[q], g.oq_len[q] };
			m[i].msg_hdr.msg_iov = &v[i];
			m[i].msg_hdr.msg_iovlen = 1;
		}
		const int n = sendmmsg(LINK_FD, m, k, MSG_DONTWAIT | MSG_NOSIGNAL);
		if (n < 0)
			return errno == EAGAIN || errno == ENOBUFS || errno == EINTR ? 1 : -1;
		g.oq_head = (g.oq_head + (unsigned)n) % g.oq_cap;
		g.oq_n -= (unsigned)n;
		g.out_frames += (uint64_t)n;
		if ((unsigned)n < k)
			return 1;
	}
	return 0;
}

static void oq_put(const void *buf, size_t len)
{
	if (len < 14 || len > g.max_frame) {
		g.out_dropped++;
		return;
	}
	if (g.oq_n == g.oq_cap && oq_flush() < 0)
		g.dead = 1;
	if (g.oq_n == g.oq_cap) {
		g.out_dropped++;
		return;
	}
	const unsigned q = (g.oq_head + g.oq_n) % g.oq_cap;
	memcpy(g.oq[q], buf, len);
	g.oq_len[q] = (uint32_t)len;
	if (++g.oq_n >= NB && oq_flush() < 0)
		g.dead = 1;
}

/* ---------------- DNS ---------------- */

static void dns_reply(void *ctx, uint32_t tag, const uint8_t *msg, size_t len)
{
	(void)ctx;
	const unsigned i = tag % MAX_PEERS;
	if (!g.peers[i].used || g.peers[i].tag != tag)
		return;
	g.peers[i].used = 0;
	if (!len) {   /* the back end gave up: the slot is free, the guest's resolver times out */
		g.dns_unanswered++;
		return;
	}
	static uint8_t f[14 + 40 + 8 + NATDNS_MSG_MAX];
	const size_t n = natdns_reply_frame(&g.peers[i].p, msg, len, f, g.max_frame < sizeof(f) ? g.max_frame : sizeof(f));
	if (n) {
		g.dns_a++;
		oq_put(f, n);
	}
}

/* 1 if the frame was a query to the DNS address (taken), 0 if it goes to libslirp */
static int dns_take(const uint8_t *f, uint32_t len)
{
	struct natdns_peer p;
	const uint8_t *msg;
	size_t mlen;
	if (!natdns_match(f, len, &p, &msg, &mlen))
		return 0;
	g.dns_q++;
	unsigned i = 0;
	while (i < MAX_PEERS && g.peers[(g.peer_gen + i) % MAX_PEERS].used)
		i++;
	if (i == MAX_PEERS || !g.dns_b) {
		g.dns_dropped++;
		return 1;
	}
	const unsigned slot = (g.peer_gen + i) % MAX_PEERS;
	g.peer_gen += i + 1;
	const uint32_t tag = (g.peer_gen * MAX_PEERS) + slot;   /* tag % MAX_PEERS == slot, differs per use */
	g.peers[slot].used = 1;
	g.peers[slot].tag = tag;
	g.peers[slot].p = p;
	if (g.dns->query(g.dns_b, tag, msg, mlen)) {
		g.peers[slot].used = 0;
		g.dns_dropped++;
	}
	return 1;
}

/* ---------------- libslirp callbacks ---------------- */

static slirp_ssize_t cb_send_packet(const void *buf, size_t len, void *opaque)
{
	(void)opaque;
	oq_put(buf, len);
	return (slirp_ssize_t)len;
}

static void cb_guest_error(const char *msg, void *opaque)
{
	(void)opaque;
	if (g.verbose)
		hlog("slirp guest error: %s", msg);
}

static int64_t cb_clock_get_ns(void *opaque) { (void)opaque; return mono_ns(); }

static struct timer *timer_alloc(void)
{
	for (unsigned i = 0; i < MAX_TIMERS; i++)
		if (!g.timers[i].used) {
			memset(&g.timers[i], 0, sizeof(g.timers[i]));
			g.timers[i].used = 1;
			return &g.timers[i];
		}
	hlog("out of timers");
	return NULL;
}

static void *cb_timer_new(umsl_timer_cb cb, void *cb_opaque, void *opaque)
{
	(void)opaque;
	struct timer *t = timer_alloc();
	if (t) { t->cb = cb; t->cb_opaque = cb_opaque; }
	return t;
}

static void *cb_timer_new_opaque(umsl_timer_id id, void *cb_opaque, void *opaque)
{
	(void)opaque;
	struct timer *t = timer_alloc();
	if (t) { t->opaque_kind = 1; t->id = id; t->cb_opaque = cb_opaque; }
	return t;
}

static void cb_timer_free(void *timer, void *opaque)
{
	(void)opaque;
	struct timer *t = timer;
	if (t) { t->used = 0; t->armed = 0; }
}

static void cb_timer_mod(void *timer, int64_t expire_ms, void *opaque)
{
	(void)opaque;
	struct timer *t = timer;
	if (t) { t->expire_ms = expire_ms; t->armed = 1; }
}

static void cb_register_poll_fd(int fd, void *opaque) { (void)fd; (void)opaque; }
static void cb_unregister_poll_fd(int fd, void *opaque) { (void)fd; (void)opaque; }
static void cb_notify(void *opaque) { (void)opaque; }   /* one thread: the loop polls again anyway */

static int add_poll(int fd, short ev)
{
	if (g.npfd == g.pfdcap) {
		unsigned cap = g.pfdcap ? g.pfdcap * 2 : 64;
		struct pollfd *n = realloc(g.pfd, cap * sizeof(*n));
		if (!n)
			return -1;
		g.pfd = n;
		g.pfdcap = cap;
	}
	g.pfd[g.npfd] = (struct pollfd){ .fd = fd, .events = ev };
	return (int)g.npfd++;
}

static int cb_add_poll(int fd, int events, void *opaque)
{
	(void)opaque;
	short ev = 0;
	if (events & UMSL_POLL_IN) ev |= POLLIN;
	if (events & UMSL_POLL_OUT) ev |= POLLOUT;
	if (events & UMSL_POLL_PRI) ev |= POLLPRI;
	if (events & UMSL_POLL_ERR) ev |= POLLERR;
	if (events & UMSL_POLL_HUP) ev |= POLLHUP;
	return add_poll(fd, ev);
}

static int cb_get_revents(int idx, void *opaque)
{
	(void)opaque;
	if (idx < 0 || (unsigned)idx >= g.npfd)
		return 0;
	short r = g.pfd[idx].revents;
	int ev = 0;
	if (r & POLLIN) ev |= UMSL_POLL_IN;
	if (r & POLLOUT) ev |= UMSL_POLL_OUT;
	if (r & POLLPRI) ev |= UMSL_POLL_PRI;
	if (r & POLLERR) ev |= UMSL_POLL_ERR;
	if (r & (POLLHUP | POLLNVAL)) ev |= UMSL_POLL_HUP;
	return ev;
}

static void run_timers(void)
{
	const int64_t now = mono_ms();
	for (unsigned i = 0; i < MAX_TIMERS; i++) {
		struct timer *t = &g.timers[i];
		if (!t->used || !t->armed || t->expire_ms > now)
			continue;
		t->armed = 0;
		if (t->opaque_kind)
			g.api.slirp_handle_timer(g.slirp, t->id, t->cb_opaque);
		else if (t->cb)
			t->cb(t->cb_opaque);
	}
}

/* ---------------- from the link ---------------- */

/* frames into libslirp; the number read, or -1 when the link ended */
static int link_read(void)
{
	struct mmsghdr m[NB];
	struct iovec v[NB];
	memset(m, 0, sizeof(m));
	for (unsigned i = 0; i < NB; i++) {
		v[i] = (struct iovec){ g.rxb[i], g.max_frame + 1 };
		m[i].msg_hdr.msg_iov = &v[i];
		m[i].msg_hdr.msg_iovlen = 1;
	}
	const int n = recvmmsg(LINK_FD, m, NB, MSG_DONTWAIT, NULL);
	if (n < 0)
		return errno == EAGAIN || errno == EINTR ? 0 : -1;
	if (n == 0)
		return -1;
	for (int i = 0; i < n; i++) {
		const uint32_t len = m[i].msg_len;
		if (!len)
			return -1;   /* a zero-length packet is the end of the link */
		if (len < 14 || len > g.max_frame || (m[i].msg_hdr.msg_flags & MSG_TRUNC))
			continue;
		g.in_frames++;
		if (!dns_take(g.rxb[i], len))
			g.api.slirp_input(g.slirp, g.rxb[i], (int)len);
	}
	return n;
}

/* ---------------- start ---------------- */

/* a default route over IPv6 on a real interface (/proc/net/ipv6_route: destination ::/0, not lo) */
static int host_has_ipv6_route(void)
{
	FILE *f = fopen("/proc/net/ipv6_route", "re");
	if (!f)
		return 0;
	char line[512], dst[40], dev[64];
	unsigned plen;
	int found = 0;
	while (!found && fgets(line, sizeof(line), f))
		if (sscanf(line, "%39s %x %*s %*s %*s %*s %*s %*s %*s %63s", dst, &plen, dev) == 3 && plen == 0 &&
		    !strcmp(dst, "00000000000000000000000000000000") && strcmp(dev, "lo"))
			found = 1;
	fclose(f);
	return found;
}

static void audit(const char *when)
{
	struct nataudit_result r;
	char rep[2048];
	if (nataudit_run(&g.audit, &r, rep, sizeof(rep))) {
		hlog("POLICY VIOLATION (%s): %u socket(s) listening or explicitly bound:", when, r.violations);
		char *save = NULL;
		for (char *l = strtok_r(rep, "\n", &save); l; l = strtok_r(NULL, "\n", &save))
			hlog("  %s", l);
	} else if (g.verbose) {
		hlog("socket audit (%s): %u sockets, %u TCP (0 listening), %u UDP (ephemeral only)", when, r.sockets, r.tcp,
		     r.udp);
	}
}

static int arg_val(const char *a, const char *key, const char **v)
{
	const size_t k = strlen(key);
	if (strncmp(a, key, k) || a[k] != '=')
		return 0;
	*v = a + k + 1;
	return 1;
}

int main(int argc, char **argv)
{
	int r = um_sandbox_early();
	if (r) {
		hlog("not started by the host's helper spawn (%s)", strerror(-r));
		return 2;
	}
	int type = 0;
	socklen_t tl = sizeof(type);
	if (getsockopt(LINK_FD, SOL_SOCKET, SO_TYPE, &type, &tl) || type != SOCK_SEQPACKET) {
		hlog("fd %d is not the SOCK_SEQPACKET link", LINK_FD);
		return 2;
	}
	g.mtu = 1500;
	int ipv6 = -1;
	umnp_default(&g.pol);
	for (int i = 1; i < argc; i++) {
		const char *v;
		if (arg_val(argv[i], "mtu", &v))
			g.mtu = (uint32_t)strtoul(v, NULL, 10);
		else if (arg_val(argv[i], "ipv6", &v))
			ipv6 = !strcmp(v, "on") ? 1 : !strcmp(v, "off") ? 0 : -1;
		else if (arg_val(argv[i], "verbose", &v))
			g.verbose = atoi(v);
		else if (arg_val(argv[i], "pol", &v)) {
			if (umnp_from_arg(&g.pol, v)) {
				hlog("bad policy argument");
				return 2;
			}
		} else {
			hlog("unknown argument '%s'", argv[i]);
			return 2;
		}
	}
	if (g.mtu < 1280 || g.mtu > 65520) {
		hlog("mtu %u out of range", g.mtu);
		return 2;
	}
	g.max_frame = g.mtu + 14;
	natguard_set(&g.pol);
	signal(SIGPIPE, SIG_IGN);

	char err[256];
	if (umsl_load(&g.api, err, sizeof(err))) {
		hlog("%s", err);
		return 3;
	}
	if (ipv6 < 0)
		ipv6 = host_has_ipv6_route();
	g.dns = &natdns_resolvconf;
	g.dns_b = g.dns->open(err, sizeof(err));
	if (!g.dns_b)
		hlog("DNS back end %s: %s (guest DNS queries go unanswered)", g.dns->name, err);
	if (nataudit_open(&g.audit))
		hlog("socket audit: cannot open /proc/self (the audit reports nothing)");
	g.oq_cap = OUTQ_BYTES / g.max_frame < 4 * NB ? 4 * NB : OUTQ_BYTES / g.max_frame;
	g.oq = calloc(g.oq_cap, sizeof(*g.oq));
	g.oq_len = calloc(g.oq_cap, sizeof(*g.oq_len));
	int nomem = !g.oq || !g.oq_len;
	for (unsigned i = 0; i < NB && !nomem; i++)
		nomem = !(g.rxb[i] = malloc(g.max_frame + 1));
	for (unsigned i = 0; i < g.oq_cap && !nomem; i++)
		nomem = !(g.oq[i] = malloc(g.max_frame));   /* touched only when used */
	if (nomem) {
		hlog("out of memory");
		return 3;
	}

	static const struct umsl_cb cbs = {
		.send_packet = cb_send_packet,
		.guest_error = cb_guest_error,
		.clock_get_ns = cb_clock_get_ns,
		.timer_new = cb_timer_new,
		.timer_free = cb_timer_free,
		.timer_mod = cb_timer_mod,
		.register_poll_fd = cb_register_poll_fd,
		.unregister_poll_fd = cb_unregister_poll_fd,
		.notify = cb_notify,
		.timer_new_opaque = cb_timer_new_opaque,
	};
	struct umsl_config sc;
	memset(&sc, 0, sizeof(sc));
	sc.version = UMSL_CONFIG_VERSION;
	sc.restricted = 0;              /* outbound access is the point; the guard below libslirp limits it */
	sc.in_enabled = true;
	inet_pton(AF_INET, "10.0.2.0", &sc.vnetwork);
	inet_pton(AF_INET, "255.255.255.0", &sc.vnetmask);
	inet_pton(AF_INET, "10.0.2.2", &sc.vhost);
	inet_pton(AF_INET, "10.0.2.15", &sc.vdhcp_start);
	inet_pton(AF_INET, "10.0.2.3", &sc.vnameserver);
	sc.in6_enabled = ipv6 == 1;
	inet_pton(AF_INET6, "fd00:10:0:2::", &sc.vprefix_addr6);
	sc.vprefix_len = 64;
	inet_pton(AF_INET6, "fd00:10:0:2::2", &sc.vhost6);
	inet_pton(AF_INET6, "fd00:10:0:2::3", &sc.vnameserver6);
	sc.if_mtu = g.mtu;              /* libslirp's MSS towards the guest follows it (and the guest's SYN) */
	sc.if_mru = g.mtu;
	sc.disable_host_loopback = true; /* 10.0.2.2 is not the host's 127.0.0.1 */
	sc.enable_emu = false;           /* the emulation code (FTP/IRC...) would open listening sockets */
	sc.outbound_addr = NULL;         /* no explicit bind() of outbound sockets */
	sc.outbound_addr6 = NULL;
	sc.disable_dns = false;          /* DHCP and router advertisements still name 10.0.2.3; natdns.c answers it */
	sc.disable_dhcp = false;
	g.slirp = g.api.slirp_new(&sc, &cbs, NULL);
	if (!g.slirp) {
		hlog("slirp_new failed");
		return 3;
	}

	const struct um_sandbox_cfg sb = { .drm_fd = -1, .allow_exec = 0, .net = 1 };
	const char *what = NULL;
	if ((r = um_sandbox_lock(&sb, &what))) {
		hlog("sandbox: %s: %s", what ? what : "?", strerror(-r));
		return 4;
	}
	char dd[256] = "";
	if (g.dns_b)
		g.dns->describe(g.dns_b, dd, sizeof(dd));
	hlog("slirp %s, mtu %u, IPv6 %s, local networks %s, DNS via %s: %s; sandbox locked (Landlock ABI %d)",
	     g.api.slirp_version_string(), g.mtu, ipv6 == 1 ? "on" : "off", g.pol.lan ? "allowed" : "refused", g.dns->name,
	     g.dns_b ? dd : "none", um_sandbox_landlock_abi());
	audit("start");

	int64_t next_audit = mono_ms() + AUDIT_MS;
	int injected = 0;
	const char *why = NULL;
	while (!g.dead) {
		/* after guest frames went into libslirp, poll again at once: slirp_pollfds_poll() is where libslirp sends
		   what it queued meanwhile (e.g. a reply that waited for the guest's ARP / NDP answer) */
		uint32_t timeout = injected ? 0 : AUDIT_MS;
		int64_t now = mono_ms();
		for (unsigned i = 0; i < MAX_TIMERS; i++) {
			struct timer *t = &g.timers[i];
			if (t->used && t->armed) {
				int64_t dt = t->expire_ms - now;
				if (dt < 0) dt = 0;
				if ((uint64_t)dt < timeout) timeout = (uint32_t)dt;
			}
		}
		const int64_t dn = g.dns_b ? g.dns->next_ms(g.dns_b) : -1;
		if (dn >= 0)
			timeout = dn <= now ? 0 : (uint64_t)(dn - now) < timeout ? (uint32_t)(dn - now) : timeout;
		if (next_audit - now < (int64_t)timeout)
			timeout = next_audit <= now ? 0 : (uint32_t)(next_audit - now);
		/* the queue to the link nearly full: hold libslirp (its sockets, and the guest's frames, whose answers
		   would go there too) until the host side reads, so that the host's TCP slows the far end down instead of
		   frames being dropped */
		const int held = g.oq_n + 2 * NB > g.oq_cap;
		g.npfd = 0;
		add_poll(LINK_FD, (short)((held ? 0 : POLLIN) | (g.oq_n ? POLLOUT : 0)));
		add_poll(UM_HELPER_FD_CTL, POLLIN);
		struct pollfd dp[4];
		const int nd = g.dns_b ? g.dns->pollfds(g.dns_b, dp, 4) : 0;
		for (int i = 0; i < nd; i++)
			add_poll(dp[i].fd, dp[i].events);
		if (!held)
			g.api.slirp_pollfds_fill(g.slirp, &timeout, cb_add_poll, NULL);
		if (g.npfd < 2 + (unsigned)nd) {
			why = "out of memory";
			break;
		}
		const int pr = poll(g.pfd, g.npfd, (int)timeout);
		const int perr = pr < 0 && errno != EINTR;
		if (pr > 0 && g.pfd[1].revents) {
			char b[256];
			const ssize_t n = recv(UM_HELPER_FD_CTL, b, sizeof(b), MSG_DONTWAIT);
			if (n == 0 || (n < 0 && errno != EAGAIN && errno != EINTR)) {
				why = "the host is gone";
				break;
			}
		}
		injected = 0;
		if (pr > 0 && (g.pfd[0].revents & (POLLIN | POLLHUP | POLLERR))) {
			const int n = link_read();
			if (n < 0) {
				why = "the link ended";
				break;
			}
			injected = n > 0;
		}
		if (!held)
			g.api.slirp_pollfds_poll(g.slirp, perr, cb_get_revents, NULL);
		run_timers();
		now = mono_ms();
		if (g.dns_b)
			g.dns->service(g.dns_b, now, dns_reply, NULL);
		if (oq_flush() < 0) {
			why = "the link failed";
			break;
		}
		if (now >= next_audit) {
			audit("periodic");
			next_audit = now + AUDIT_MS;
		}
	}
	audit("exit");
	hlog("exit: %s; frames in %llu, out %llu, dropped %llu; DNS queries %llu, answers %llu, unanswered %llu, "
	     "dropped %llu; guard refused %lu", why ? why : "the link failed", (unsigned long long)g.in_frames,
	     (unsigned long long)g.out_frames, (unsigned long long)g.out_dropped, (unsigned long long)g.dns_q,
	     (unsigned long long)g.dns_a, (unsigned long long)g.dns_unanswered, (unsigned long long)g.dns_dropped,
	     natguard_refused());
	return 0;
}
