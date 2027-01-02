/*
 * tests/net: unit + loopback test of the xnu-um net0 backend (host/dev/net/umnet.c) with the real libslirp.
 * A fake guest drives the shared-memory rings exactly as drivers/UMNet does (include/um/dev_net.h) and speaks just
 * enough DHCP, ARP, ICMP, DNS and TCP to check the NAT end to end. Every frame goes to a pcap file.
 *
 *   test-net [-p out.pcap] [-n]        -n: offline (skip the DNS/TCP checks that need the Internet)
 *
 * Also checks the security policy from the inside: after the run, none of this process's sockets is a TCP
 * listener, and every UDP socket is bound to an ephemeral port only (/proc/self/fd + /proc/net/{tcp,udp}).
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#define _GNU_SOURCE
#include "umnet.h"
#include <um/dev_net.h>
#include <arpa/inet.h>
#include <dirent.h>
#include <sys/socket.h>
#include <errno.h>
#include <pthread.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

_Static_assert(offsetof(struct umnet_shm, enable) == 128, "enable at 128");
_Static_assert(offsetof(struct umnet_shm, irq_status) == 192, "irq_status at 192");
_Static_assert(offsetof(struct umnet_shm, rx_frames) == 200, "stats at 200");
_Static_assert(offsetof(struct umnet_shm, tx) == 256, "tx ring at 256");
_Static_assert(offsetof(struct umnet_shm, rx) == 448, "rx ring at 448");
_Static_assert(offsetof(struct umnet_shm, fill) == 640, "fill ring at 640");
_Static_assert(sizeof(struct umnet_shm) == 896, "header 896 bytes");
_Static_assert(sizeof(struct umnet_desc) == 16 && sizeof(struct umnet_seg) == 16, "desc / seg 16 bytes");
_Static_assert(offsetof(struct umnet_ring, prod) == 64 && offsetof(struct umnet_ring, cons) == 128, "ring counters");

static int g_fail, g_pass, g_skip;
#define CHECK(c, ...) do { if (c) { g_pass++; printf("PASS "); } else { g_fail++; printf("FAIL "); } printf(__VA_ARGS__); printf("\n"); fflush(stdout); } while (0)

/* ---------------- fake guest ---------------- */

static struct umnet_shm *S;
static uint8_t *SHM;
static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_cv = PTHREAD_COND_INITIALIZER;
static unsigned g_irqs;
static uint8_t MYMAC[6], GWMAC[6];
static uint32_t MYIP;           /* host order, 0 until DHCP */
static struct umnet_dev *D;

static void irq(void *ctx) { (void)ctx; pthread_mutex_lock(&g_mu); g_irqs++; pthread_cond_broadcast(&g_cv); pthread_mutex_unlock(&g_mu); }

static int64_t now_ms(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1000ll + t.tv_nsec / 1000000; }

static int tx_flags(const uint8_t *f, uint32_t len, uint16_t flags);
static int tx(const uint8_t *f, uint32_t len) { return tx_flags(f, len, 0); }
static int tx_flags(const uint8_t *f, uint32_t len, uint16_t flags)
{
	struct umnet_ring *r = &S->tx;
	uint32_t prod = r->prod;
	if (prod - __atomic_load_n(&r->cons, __ATOMIC_ACQUIRE) >= r->nslots)
		return -1;
	uint32_t s = prod & (r->nslots - 1);
	memcpy(SHM + r->buf_offset + (uint64_t)s * r->slot_size, f, len);
	struct umnet_desc *d = (struct umnet_desc *)(SHM + r->desc_offset);
	d[s].len = len;
	d[s].flags = flags;
	__atomic_store_n(&r->prod, prod + 1, __ATOMIC_RELEASE);
	umnet_notify(D, UMNET_QUEUE_TX);
	return 0;
}

/* give RX buffer id back to the host (fill ring) */
static void lend(uint32_t id)
{
	struct umnet_ring *f = &S->fill;
	uint32_t *ids = (uint32_t *)(void *)(SHM + f->desc_offset);
	ids[f->prod & (f->nslots - 1)] = id;
	__atomic_store_n(&f->prod, f->prod + 1, __ATOMIC_RELEASE);
}

/* TX by guest-physical segments: nseg pieces of the frame, placed apart in the fake RAM */
static uint8_t *RAM;
#define RAM_PA   0x800000000ull
#define RAM_SIZE (1u << 20)
static int tx_sg(const uint8_t *f, uint32_t len, uint32_t nseg, uint64_t bad_pa)
{
	struct umnet_ring *r = &S->tx;
	uint32_t prod = r->prod;
	if (prod - __atomic_load_n(&r->cons, __ATOMIC_ACQUIRE) >= r->nslots)
		return -1;
	uint32_t s = prod & (r->nslots - 1);
	struct umnet_seg *sg = (struct umnet_seg *)(void *)(SHM + r->buf_offset + (uint64_t)s * r->slot_size);
	uint32_t off = 0;
	for (uint32_t i = 0; i < nseg; i++) {
		uint32_t n = i + 1 == nseg ? len - off : len / nseg;
		uint64_t at = 4096ull * (7 * i + 3) + 4000;   /* straddles a page boundary, out of order in RAM */
		memcpy(RAM + at, f + off, n);
		sg[i].pa = RAM_PA + at;
		sg[i].len = n;
		sg[i]._reserved = 0;
		off += n;
	}
	if (bad_pa)
		sg[nseg - 1].pa = bad_pa;
	struct umnet_desc *d = (struct umnet_desc *)(SHM + r->desc_offset);
	d[s].len = len;
	d[s].flags = UMNET_DESC_SG;
	d[s].nseg = (uint16_t)nseg;
	__atomic_store_n(&r->prod, prod + 1, __ATOMIC_RELEASE);
	umnet_notify(D, UMNET_QUEUE_TX);
	return 0;
}

/* one frame from the RX ring (all its descs: UMNET_DESC_MORE), waiting up to ms; returns length or 0 */
static uint16_t g_rx_flags;   /* flags of the last frame's first desc */
static uint32_t g_rx_ndesc;   /* descs the last frame took */
static uint32_t rx_raw(uint8_t *out, int ms)
{
	int64_t end = now_ms() + ms;
	for (;;) {
		__atomic_fetch_and(&S->irq_status, ~UMNET_IRQ_RX, __ATOMIC_SEQ_CST);
		struct umnet_ring *r = &S->rx;
		uint32_t cons = r->cons;
		if (cons != __atomic_load_n(&r->prod, __ATOMIC_ACQUIRE)) {
			struct umnet_desc *d = (struct umnet_desc *)(SHM + r->desc_offset);
			uint32_t len = 0, k = 0;
			uint16_t fl;
			do {
				uint32_t s = cons & (r->nslots - 1);
				uint32_t n = d[s].len, id = d[s].buf;
				fl = d[s].flags;
				if (!k)
					g_rx_flags = fl;
				if (id >= S->fill.nslots)
					id = 0;
				if (len + n <= 65536)
					memcpy(out + len, SHM + r->buf_offset + (uint64_t)id * r->slot_size, n);
				len += n;
				k++;
				cons++;
				lend(id);
			} while ((fl & UMNET_DESC_MORE) && k < r->nslots);
			g_rx_ndesc = k;
			__atomic_store_n(&r->cons, cons, __ATOMIC_RELEASE);
			umnet_notify(D, UMNET_QUEUE_RX);
			if (!len)
				continue;   /* an empty desc (a buffer handed back): not a frame */
			return len;
		}
		int64_t left = end - now_ms();
		if (left <= 0)
			return 0;
		pthread_mutex_lock(&g_mu);
		unsigned seen = g_irqs;
		struct timespec ts;
		clock_gettime(CLOCK_REALTIME, &ts);
		int64_t w = left < 50 ? left : 50;
		ts.tv_nsec += w * 1000000;
		ts.tv_sec += ts.tv_nsec / 1000000000;
		ts.tv_nsec %= 1000000000;
		while (g_irqs == seen && pthread_cond_timedwait(&g_cv, &g_mu, &ts) == 0)
			;
		pthread_mutex_unlock(&g_mu);
	}
}

static uint16_t csum(const void *p, size_t n, uint32_t sum)
{
	const uint8_t *b = p;
	for (; n > 1; n -= 2, b += 2) sum += (uint32_t)(b[0] << 8 | b[1]);
	if (n) sum += (uint32_t)(b[0] << 8);
	while (sum >> 16) sum = (sum & 0xffff) + (sum >> 16);
	return (uint16_t)~sum;
}
static void put16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)(v >> 8); p[1] = (uint8_t)v; }
static void put32(uint8_t *p, uint32_t v) { p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v; }
static uint16_t get16(const uint8_t *p) { return (uint16_t)(p[0] << 8 | p[1]); }
static uint32_t get32(const uint8_t *p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }

static uint32_t eth(uint8_t *f, const uint8_t *dst, uint16_t type)
{
	memcpy(f, dst, 6);
	memcpy(f + 6, MYMAC, 6);
	put16(f + 12, type);
	return 14;
}

/* IPv4 + L4 payload (already built at f+34); returns frame length */
static uint32_t ip4(uint8_t *f, const uint8_t *dmac, uint32_t src, uint32_t dst, uint8_t proto, uint32_t l4len)
{
	static uint16_t id = 1;
	eth(f, dmac, 0x0800);
	uint8_t *ip = f + 14;
	memset(ip, 0, 20);
	ip[0] = 0x45;
	put16(ip + 2, (uint16_t)(20 + l4len));
	put16(ip + 4, id++);
	ip[8] = 64;
	ip[9] = proto;
	put32(ip + 12, src);
	put32(ip + 16, dst);
	put16(ip + 10, csum(ip, 20, 0));
	uint8_t *l4 = ip + 20;
	if (proto == 6 || proto == 17) {
		uint32_t ps = (src >> 16) + (src & 0xffff) + (dst >> 16) + (dst & 0xffff) + proto + l4len;
		uint16_t c = csum(l4, l4len, ps);
		if (proto == 17 && !c) c = 0xffff;
		put16(l4 + (proto == 6 ? 16 : 6), c);
	}
	return 14 + 20 + l4len;
}

static uint32_t udp(uint8_t *f, const uint8_t *dmac, uint32_t src, uint32_t dst, uint16_t sp, uint16_t dp,
                    const void *pl, uint32_t n)
{
	uint8_t *u = f + 34;
	put16(u, sp);
	put16(u + 2, dp);
	put16(u + 4, (uint16_t)(8 + n));
	put16(u + 6, 0);
	memcpy(u + 8, pl, n);
	return ip4(f, dmac, src, dst, 17, 8 + n);
}

static void arp_reply_to(const uint8_t *req)
{
	uint8_t f[64] = { 0 };
	eth(f, req + 6, 0x0806);
	uint8_t *a = f + 14;
	put16(a, 1); put16(a + 2, 0x0800); a[4] = 6; a[5] = 4; put16(a + 6, 2);
	memcpy(a + 8, MYMAC, 6); put32(a + 14, MYIP);
	memcpy(a + 18, req + 14 + 8, 6); memcpy(a + 24, req + 14 + 14, 4);
	tx(f, 60);
}

/* next frame matching pred, answering ARP requests for MYIP meanwhile */
typedef int (*pred_fn)(const uint8_t *f, uint32_t len, void *arg);
static int is_ra(const uint8_t *f, uint32_t n, void *arg)
{
	(void)arg;
	return n >= 14 + 40 + 16 && get16(f + 12) == 0x86dd && f[14 + 6] == 58 && f[14 + 40] == 134;
}
static int is_echo6_reply(const uint8_t *f, uint32_t n, void *arg)
{
	return n >= 14 + 40 + 8 && get16(f + 12) == 0x86dd && f[14 + 6] == 58 && f[14 + 40] == 129 &&
	       get16(f + 14 + 40 + 4) == *(uint16_t *)arg;
}

/* ---- IPv6 ---- */
static uint8_t MYLL6[16], MYIP6[16];   /* fe80::/64 and fd00:10:0:2::/64 + EUI-64 of MYMAC */
static void eui64(uint8_t *a, const uint8_t *prefix8)
{
	memcpy(a, prefix8, 8);
	a[8] = MYMAC[0] ^ 2; a[9] = MYMAC[1]; a[10] = MYMAC[2]; a[11] = 0xff; a[12] = 0xfe;
	a[13] = MYMAC[3]; a[14] = MYMAC[4]; a[15] = MYMAC[5];
}
/* Ethernet + IPv6 + ICMPv6 (checksummed); body = ICMPv6 message without the checksum filled in */
static uint32_t icmp6(uint8_t *f, const uint8_t *dmac, const uint8_t *src, const uint8_t *dst, const uint8_t *body,
                      uint32_t blen)
{
	uint32_t o = eth(f, dmac, 0x86dd);
	uint8_t *ip = f + o;
	memset(ip, 0, 40);
	ip[0] = 0x60; put16(ip + 4, (uint16_t)blen); ip[6] = 58; ip[7] = 255;
	memcpy(ip + 8, src, 16); memcpy(ip + 24, dst, 16);
	memcpy(ip + 40, body, blen);
	ip[42] = ip[43] = 0;
	uint8_t ph[40] = { 0 };
	memcpy(ph, src, 16); memcpy(ph + 16, dst, 16); put32(ph + 32, blen); ph[39] = 58;
	uint32_t sum = 0;
	for (int i = 0; i < 40; i += 2) sum += (uint32_t)(ph[i] << 8 | ph[i + 1]);
	put16(ip + 42, csum(ip + 40, blen, sum));
	return o + 40 + blen;
}
static void na_reply_to(const uint8_t *ns)
{
	uint8_t b[32] = { 136, 0, 0, 0, 0x60, 0, 0, 0 }, f[128];
	memcpy(b + 8, ns + 14 + 40 + 8, 16);           /* target */
	b[24] = 2; b[25] = 1; memcpy(b + 26, MYMAC, 6); /* target link-layer address */
	tx(f, icmp6(f, ns + 6, b + 8, ns + 14 + 8, b, 32));
}
static int is_ns_for_me(const uint8_t *f, uint32_t n)
{
	return n >= 14 + 40 + 24 && get16(f + 12) == 0x86dd && f[14 + 6] == 58 && f[14 + 40] == 135 &&
	       (!memcmp(f + 14 + 40 + 8, MYIP6, 16) || !memcmp(f + 14 + 40 + 8, MYLL6, 16));
}
static uint32_t rx_match(uint8_t *out, int ms, pred_fn p, void *arg)
{
	int64_t end = now_ms() + ms;
	for (;;) {
		int64_t left = end - now_ms();
		if (left <= 0) return 0;
		uint32_t n = rx_raw(out, (int)left);
		if (!n) return 0;
		if (n >= 42 && get16(out + 12) == 0x0806 && get16(out + 14 + 6) == 1 && MYIP && get32(out + 14 + 24) == MYIP) {
			arp_reply_to(out);
			continue;
		}
		if (is_ns_for_me(out, n)) {
			na_reply_to(out);
			continue;
		}
		if (p(out, n, arg)) return n;
	}
}

/* ---------------- DHCP ---------------- */
struct dhcp_res { uint8_t type; uint32_t yiaddr, router, dns, server, mask; uint32_t lease; };

static uint32_t dhcp_build(uint8_t *f, uint8_t type, uint32_t xid, uint32_t req_ip, uint32_t server)
{
	uint8_t b[300] = { 0 };
	b[0] = 1; b[1] = 1; b[2] = 6;
	put32(b + 4, xid);
	put16(b + 10, 0x8000);
	memcpy(b + 28, MYMAC, 6);
	put32(b + 236, 0x63825363);
	uint8_t *o = b + 240;
	*o++ = 53; *o++ = 1; *o++ = type;
	if (req_ip) { *o++ = 50; *o++ = 4; put32(o, req_ip); o += 4; }
	if (server) { *o++ = 54; *o++ = 4; put32(o, server); o += 4; }
	*o++ = 55; *o++ = 3; *o++ = 1; *o++ = 3; *o++ = 6;
	*o++ = 255;
	static const uint8_t bc[6] = { 0xff, 0xff, 0xff, 0xff, 0xff, 0xff };
	return udp(f, bc, 0, 0xffffffffu, 68, 67, b, 300);
}

static int is_dhcp_reply(const uint8_t *f, uint32_t n, void *arg)
{
	(void)arg;
	return n > 14 + 20 + 8 + 240 && get16(f + 12) == 0x0800 && f[23] == 17 && get16(f + 36) == 68 &&
	       get16(f + 34) == 67 && f[42] == 2;
}

static void dhcp_parse(const uint8_t *f, uint32_t n, struct dhcp_res *r)
{
	memset(r, 0, sizeof(*r));
	const uint8_t *b = f + 42;
	r->yiaddr = get32(b + 16);
	const uint8_t *o = b + 240, *e = f + n;
	while (o < e && *o != 255) {
		if (*o == 0) { o++; continue; }
		if (o + 2 > e || o + 2 + o[1] > e) break;
		uint8_t c = o[0], l = o[1];
		const uint8_t *v = o + 2;
		if (c == 53 && l >= 1) r->type = v[0];
		if (c == 3 && l >= 4) r->router = get32(v);
		if (c == 6 && l >= 4) r->dns = get32(v);
		if (c == 54 && l >= 4) r->server = get32(v);
		if (c == 1 && l >= 4) r->mask = get32(v);
		if (c == 51 && l >= 4) r->lease = get32(v);
		o += 2 + l;
	}
}

static char *ipstr(uint32_t a, char *b) { struct in_addr x = { htonl(a) }; inet_ntop(AF_INET, &x, b, 16); return b; }

/* ---------------- ARP / ICMP ---------------- */
static int is_arp_reply_gw(const uint8_t *f, uint32_t n, void *arg)
{
	(void)arg;
	return n >= 42 && get16(f + 12) == 0x0806 && get16(f + 20) == 2 && get32(f + 28) == 0x0a000202;
}

struct icmp_arg { uint16_t id, seq; uint32_t from; };
static int is_echo_reply(const uint8_t *f, uint32_t n, void *arg)
{
	struct icmp_arg *a = arg;
	return n >= 42 && get16(f + 12) == 0x0800 && f[23] == 1 && f[34] == 0 && get16(f + 38) == a->id &&
	       get16(f + 40) == a->seq && get32(f + 26) == a->from;
}

static uint32_t echo_req_n(uint8_t *f, uint32_t dst, uint16_t id, uint16_t seq, uint32_t plen)
{
	uint8_t *ic = f + 34;
	memset(ic, 0, 8 + plen);
	ic[0] = 8;
	put16(ic + 4, id);
	put16(ic + 6, seq);
	for (uint32_t i = 0; i < plen; i++) ic[8 + i] = (uint8_t)('a' + (i * 7 + seq) % 26);
	put16(ic + 2, csum(ic, 8 + plen, 0));
	return ip4(f, GWMAC, MYIP, dst, 1, 8 + plen);
}
static uint32_t echo_req(uint8_t *f, uint32_t dst, uint16_t id, uint16_t seq) { return echo_req_n(f, dst, id, seq, 32); }

/* what a BSD stack leaves for checksum offload: the L4 checksum field holds the folded pseudo-header sum */
static uint16_t fold(uint32_t s) { while (s >> 16) s = (s & 0xffff) + (s >> 16); return (uint16_t)s; }
static void make_partial4(uint8_t *f)
{
	uint32_t src = get32(f + 26), dst = get32(f + 30), proto = f[23], l4len = get16(f + 16) - 20u;
	put16(f + 34 + (proto == 6 ? 16 : 6), fold((src >> 16) + (src & 0xffff) + (dst >> 16) + (dst & 0xffff) + proto + l4len));
}

/* ---------------- DNS ---------------- */
struct dns_arg { uint16_t id, port; };
static int is_dns_reply(const uint8_t *f, uint32_t n, void *arg)
{
	struct dns_arg *a = arg;
	return n > 42 + 12 && get16(f + 12) == 0x0800 && f[23] == 17 && get16(f + 34) == 53 && get16(f + 36) == a->port &&
	       get16(f + 42) == a->id;
}

static uint32_t dns_query(uint8_t *f, const char *name, uint16_t id, uint16_t sport)
{
	uint8_t q[300];
	memset(q, 0, 12);
	put16(q, id);
	put16(q + 2, 0x0100);
	put16(q + 4, 1);
	uint32_t o = 12;
	const char *p = name;
	while (*p) {
		const char *dot = strchr(p, '.');
		size_t l = dot ? (size_t)(dot - p) : strlen(p);
		q[o++] = (uint8_t)l;
		memcpy(q + o, p, l);
		o += (uint32_t)l;
		p += l + (dot ? 1 : 0);
	}
	q[o++] = 0;
	put16(q + o, 1); put16(q + o + 2, 1);
	o += 4;
	return udp(f, GWMAC, MYIP, 0x0a000203, sport, 53, q, o);
}

/* first A record of a reply, 0 if none; *ancount out */
static uint32_t dns_first_a(const uint8_t *f, uint32_t n, unsigned *ancount)
{
	const uint8_t *m = f + 42, *e = f + n;
	*ancount = get16(m + 6);
	const uint8_t *p = m + 12;
	for (unsigned q = get16(m + 4); q; q--) {          /* skip questions */
		while (p < e && *p) { if ((*p & 0xc0) == 0xc0) { p++; break; } p += *p + 1; }
		p += 5;
	}
	for (unsigned a = 0; a < *ancount && p < e; a++) {
		while (p < e && *p) { if ((*p & 0xc0) == 0xc0) { p++; break; } p += *p + 1; }
		if (p >= e) break;
		p++;
		if (p + 10 > e) break;
		uint16_t type = get16(p), rdlen = get16(p + 8);
		if (type == 1 && rdlen == 4 && p + 14 <= e) return get32(p + 10);
		p += 10 + rdlen;
	}
	return 0;
}

/* ---------------- TCP (just enough for one HTTP HEAD) ---------------- */
struct tcp_arg { uint32_t rip; uint16_t rport, lport; };
static int is_tcp_from(const uint8_t *f, uint32_t n, void *arg)
{
	struct tcp_arg *a = arg;
	return n >= 54 && get16(f + 12) == 0x0800 && f[23] == 6 && get32(f + 26) == a->rip && get16(f + 34) == a->rport &&
	       get16(f + 36) == a->lport;
}

static uint32_t tcp_seg(uint8_t *f, const struct tcp_arg *a, uint32_t seq, uint32_t ack, uint8_t flags,
                        const void *data, uint32_t dlen, int mss)
{
	uint8_t *t = f + 34;
	uint32_t hl = mss ? 24 : 20;
	memset(t, 0, hl);
	put16(t, a->lport);
	put16(t + 2, a->rport);
	put32(t + 4, seq);
	put32(t + 8, ack);
	t[12] = (uint8_t)((hl / 4) << 4);
	t[13] = flags;
	put16(t + 14, 65535);
	if (mss) { t[20] = 2; t[21] = 4; put16(t + 22, 1460); }
	if (dlen) memcpy(t + hl, data, dlen);
	return ip4(f, GWMAC, MYIP, a->rip, 6, hl + dlen);
}

/* returns bytes of response collected into resp */
static int http_head(uint32_t ip, const char *host, char *resp, size_t cap)
{
	static uint8_t f[2048], r[65536];   /* r: rx_raw may write a whole large-MTU frame */
	struct tcp_arg a = { ip, 80, 40000 + (uint16_t)(getpid() % 20000) };
	uint32_t iss = 0x1000, snd = iss + 1, rcv;
	tx(f, tcp_seg(f, &a, iss, 0, 0x02, NULL, 0, 1));
	uint32_t n = rx_match(r, 8000, is_tcp_from, &a);
	if (!n || (r[47] & 0x12) != 0x12) { printf("     no SYN-ACK\n"); return -1; }
	rcv = get32(r + 38) + 1;
	tx(f, tcp_seg(f, &a, snd, rcv, 0x10, NULL, 0, 0));
	char req[256];
	int rl = snprintf(req, sizeof(req), "HEAD / HTTP/1.0\r\nHost: %s\r\nUser-Agent: xnu-um-net-test\r\n\r\n", host);
	tx(f, tcp_seg(f, &a, snd, rcv, 0x18, req, (uint32_t)rl, 0));
	snd += (uint32_t)rl;
	size_t got = 0;
	int fin = 0;
	int64_t end = now_ms() + 10000;
	while (!fin && now_ms() < end) {
		n = rx_match(r, 2000, is_tcp_from, &a);
		if (!n) continue;
		uint32_t ihl = (r[14] & 15) * 4u, thl = (r[14 + ihl + 12] >> 4) * 4u;
		uint32_t tot = get16(r + 16), dlen = tot - ihl - thl, seq = get32(r + 14 + ihl + 4);
		uint8_t fl = r[14 + ihl + 13];
		if (fl & 0x04) break;
		if (seq == rcv && dlen) {
			size_t c = dlen < cap - 1 - got ? dlen : cap - 1 - got;
			memcpy(resp + got, r + 14 + ihl + thl, c);
			got += c;
			rcv += dlen;
		}
		if ((fl & 0x01) && seq + dlen == rcv) { rcv++; fin = 1; }
		tx(f, tcp_seg(f, &a, snd, rcv, 0x10, NULL, 0, 0));
	}
	tx(f, tcp_seg(f, &a, snd, rcv, fin ? 0x11 : 0x14, NULL, 0, 0));
	resp[got] = 0;
	return (int)got;
}

/* ---------------- socket audit ---------------- */
static int audit_sockets(void)
{
	struct umnet_audit a;
	char rep[4096];
	int v = umnet_socket_audit(&a, rep, sizeof(rep));
	char *save = NULL;
	for (char *l = strtok_r(rep, "\n", &save); l; l = strtok_r(NULL, "\n", &save))
		printf("     socket %s\n", l);
	CHECK(!v && a.tcp_listen == 0, "socket audit: %u sockets in this process, %u TCP (%u listening), %u UDP (ephemeral only)",
	      a.sockets, a.tcp, a.tcp_listen, a.udp);
	return v;
}

/* the audit must catch a real listener: open one on 127.0.0.1 (test only, closed right away) */
static void test_audit_detects_listener(void)
{
	int s = socket(AF_INET, SOCK_STREAM, 0);
	struct sockaddr_in sa = { .sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
	struct umnet_audit a;
	int ok = s >= 0 && !bind(s, (struct sockaddr *)&sa, sizeof(sa)) && !listen(s, 1);
	int v = ok ? umnet_socket_audit(&a, NULL, 0) : -1;
	if (s >= 0)
		close(s);
	int v2 = umnet_socket_audit(&a, NULL, 0);
	CHECK(ok && v == 1 && v2 == 0, "socket audit detects a planted 127.0.0.1 listener (%d violation(s)), and its removal", v);
}

/* ---------------- main ---------------- */

static void test_csum(void)
{
	static uint8_t f[256], g[256], pl[64];
	for (unsigned i = 0; i < sizeof(pl); i++) pl[i] = (uint8_t)(i * 37 + 11);
	int ok = 1;
	for (uint32_t n = 36; n <= 39; n++) {   /* even and odd payload lengths */
		uint32_t len = udp(f, GWMAC, 0x0a00020f, 0x0a000203, 1234, 53, pl, n);
		memcpy(g, f, len);
		make_partial4(f);
		ok &= umnet_tx_csum(f, len) == 1 && !memcmp(f, g, len);
	}
	CHECK(ok, "csum offload: IPv4 UDP checksums completed exactly (payload 36..39 bytes)");
	ok = 1;
	for (uint32_t n = 0; n <= 3; n++) {
		uint8_t *t = f + 34;
		memset(t, 0, 20 + n);
		put16(t, 49152); put16(t + 2, 80); put32(t + 4, 0x01020304); put32(t + 8, 0x0a0b0c0d);
		t[12] = 0x50; t[13] = 0x18; put16(t + 14, 65535);
		memcpy(t + 20, pl, n);
		uint32_t len = ip4(f, GWMAC, 0x0a00020f, 0x11223344, 6, 20 + n);
		memcpy(g, f, len);
		make_partial4(f);
		ok &= umnet_tx_csum(f, len) == 1 && !memcmp(f, g, len);
	}
	CHECK(ok, "csum offload: IPv4 TCP checksums completed exactly (payload 0..3 bytes)");
	/* IPv6 UDP: fd00:10:0:2::f -> fd00:10:0:2::3 */
	memset(f, 0, sizeof(f));
	put16(f + 12, 0x86dd);
	f[14] = 0x60;
	uint32_t ul = 8 + 21;
	put16(f + 18, (uint16_t)ul);
	f[20] = 17; f[21] = 64;
	uint8_t a6[16] = { 0xfd, 0, 0, 0x10, 0, 0, 0, 2 };
	memcpy(f + 22, a6, 16); f[37] = 0x0f;
	memcpy(f + 38, a6, 16); f[53] = 3;
	put16(f + 54, 5353); put16(f + 56, 53); put16(f + 58, (uint16_t)ul);
	memcpy(f + 62, pl, 21);
	uint32_t ps = 17 + ul;
	for (int i = 0; i < 32; i += 2) ps += get16(f + 22 + i);
	uint16_t c = csum(f + 54, ul, ps);
	put16(f + 60, c ? c : 0xffff);
	memcpy(g, f, 54 + ul);
	put16(f + 60, fold(ps));
	CHECK(umnet_tx_csum(f, 54 + ul) == 1 && !memcmp(f, g, 54 + ul), "csum offload: IPv6 UDP checksum completed exactly");
	memset(f, 0, 64);
	put16(f + 12, 0x0806);
	CHECK(umnet_tx_csum(f, 60) == 0, "csum offload: ARP left alone");
}

static void test_pure(void)
{
	struct umnet_cfg c;
	umnet_cfg_default(&c);
	uint8_t f[64] = { 0 };
	put16(f + 12, 0x0800);
	f[14] = 0x45;
	put32(f + 30, 0xa9fea9fe);
	CHECK(umnet_frame_denied(&c, f, 64) == 1, "policy: 169.254.169.254 denied by default");
	put32(f + 30, 0x11223344);
	CHECK(umnet_frame_denied(&c, f, 64) == 0, "policy: 17.34.51.68 allowed");
	CHECK(umnet_cfg_add_deny(&c, "17.0.0.0/8") == 0 && umnet_frame_denied(&c, f, 64) == 1, "policy: deny=17.0.0.0/8");
	CHECK(umnet_cfg_add_deny(&c, "1.2.3.4/33") == -1 && umnet_cfg_add_deny(&c, "x") == -1, "policy: bad CIDRs rejected");
	c.no_default_deny = 1;
	put32(f + 30, 0xa9fea9fe);
	CHECK(umnet_frame_denied(&c, f, 64) == 0, "policy: nodefaultdeny");
	put16(f + 12, 0x0806);
	umnet_cfg_default(&c);
	CHECK(umnet_frame_denied(&c, f, 64) == 0, "policy: ARP never filtered");
	uint8_t g[80] = { 0 };
	static const uint8_t imds6[16] = { 0xfd, 0x00, 0x0e, 0xc2, [15] = 0x54 }, v6[16] = { 0x20, 0x01, 0x0d, 0xb8, [15] = 1 };
	put16(g + 12, 0x86dd);
	g[14] = 0x60;
	memcpy(g + 14 + 24, imds6, 16);
	int d1 = umnet_frame_denied(&c, g, sizeof(g));
	memcpy(g + 14 + 24, v6, 16);
	CHECK(d1 == 1 && umnet_frame_denied(&c, g, sizeof(g)) == 0, "policy: IPv6 fd00:ec2::254 denied, 2001:db8::1 allowed");
	CHECK(umnet_shm_size(&c) % 16384 == 0 && umnet_shm_size(&c) >= 2 * 256 * 2048, "layout: shm %llu bytes",
	      (unsigned long long)umnet_shm_size(&c));
}

#define GUARD (1024u << 20)

/* The guest owns the shared header: after setup it sets the rings' nslots and the features to huge values and moves
   the ring counters far out. The host must keep using its own sizes: a ping through slot 0xfff000 & (256 - 1) must
   come back, and nothing may touch memory past the window (the GUARD after it is unmapped: a fault ends the test). */
static void test_hostile_sizes(void)
{
	static uint8_t f[2048], rf[65536];
	while (rx_raw(rf, 200))
		;
	const uint32_t txn = S->tx.nslots, rxn = S->rx.nslots, nb = S->fill.nslots, feat = S->features;
	const uint32_t far = 0x00fff000u;
	S->tx.nslots = S->rx.nslots = S->fill.nslots = 1u << 24;
	S->features = ~0u;
	S->guest_features = ~0u;
	struct umnet_ring *t = &S->tx, *r = &S->rx;
	__atomic_store_n(&t->cons, far, __ATOMIC_RELEASE);
	__atomic_store_n(&t->prod, far, __ATOMIC_RELEASE);
	__atomic_store_n(&r->cons, far, __ATOMIC_RELEASE);
	__atomic_store_n(&r->prod, far, __ATOMIC_RELEASE);
	struct icmp_arg ia = { 0x4848, 1, 0x0a000202 };
	const uint32_t len = echo_req(f, 0x0a000202, ia.id, ia.seq), s = far & (txn - 1);
	memcpy(SHM + t->buf_offset + (uint64_t)s * t->slot_size, f, len);
	struct umnet_desc *td = (struct umnet_desc *)(SHM + t->desc_offset);
	td[s] = (struct umnet_desc){ .len = len };
	__atomic_store_n(&t->prod, far + 1, __ATOMIC_RELEASE);
	umnet_notify(D, UMNET_QUEUE_TX);
	/* the reply, read with the real sizes */
	uint32_t got = 0;
	const int64_t end = now_ms() + 3000;
	while (!got && now_ms() < end) {
		const uint32_t c = r->cons;
		if (c == __atomic_load_n(&r->prod, __ATOMIC_ACQUIRE)) {
			usleep(5000);
			continue;
		}
		const struct umnet_desc *rd = (const struct umnet_desc *)(SHM + r->desc_offset) + (c & (rxn - 1));
		const uint32_t id = rd->buf < nb ? rd->buf : 0, n = rd->len;
		if (n && n <= UMNET_SLOT_SIZE) {
			memcpy(rf, SHM + r->buf_offset + (uint64_t)id * r->slot_size, n);
			if (is_echo_reply(rf, n, &ia))
				got = n;
		}
		__atomic_store_n(&r->cons, c + 1, __ATOMIC_RELEASE);
		uint32_t *ids = (uint32_t *)(void *)(SHM + S->fill.desc_offset);
		ids[S->fill.prod & (nb - 1)] = id;
		__atomic_store_n(&S->fill.prod, S->fill.prod + 1, __ATOMIC_RELEASE);
		umnet_notify(D, UMNET_QUEUE_RX);
	}
	CHECK(got && __atomic_load_n(&t->cons, __ATOMIC_ACQUIRE) == far + 1,
	      "hostile header: nslots 2^24 and all features set by the guest, counters at %#x: the ping still goes through "
	      "slot %u and comes back, nothing touched past the window", far, s);
	S->tx.nslots = txn;
	S->rx.nslots = rxn;
	S->fill.nslots = nb;
	S->features = feat;
}

int main(int argc, char **argv)
{
	const char *pcap = NULL;
	int offline = 0;
	for (int i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "-p") && i + 1 < argc) pcap = argv[++i];
		else if (!strcmp(argv[i], "-n")) offline = 1;
	}
	setvbuf(stdout, NULL, _IOLBF, 0);
	test_pure();
	test_csum();
	test_audit_detects_listener();

	char err[512];
	struct umsl_api api;
	if (umsl_load(&api, err, sizeof(err))) { printf("FAIL libslirp: %s\n", err); return 1; }
	printf("     libslirp %s\n", api.slirp_version_string());

	struct umnet_cfg cfg;
	umnet_cfg_default(&cfg);
	cfg.rx_slots = 8;   /* small, to exercise the backlog */
	cfg.ipv6 = UMNET_IPV6_ON;
	cfg.pcap_path = pcap;
	cfg.verbose = 1;
	uint64_t sz = umnet_shm_size(&cfg);
	/* the window, with GUARD bytes of unmapped address space after it: an access past the window faults */
	uint8_t *resv = mmap(NULL, sz + GUARD, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
	SHM = resv == MAP_FAILED ? MAP_FAILED :
	      mmap(resv, sz, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
	CHECK(SHM != MAP_FAILED, "shm window of %llu bytes, %u MiB unmapped after it", (unsigned long long)sz, GUARD >> 20);
	if (SHM == MAP_FAILED) return 1;
	S = (struct umnet_shm *)SHM;
	RAM = mmap(NULL, RAM_SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	struct umnet_env env = { .shm = SHM, .shm_size = sz, .ram = RAM, .ram_pa = RAM_PA, .ram_size = RAM_SIZE,
	                         .raise_irq = irq };
	int r = umnet_create(&env, &cfg, &api, &D);
	CHECK(r == 0, "umnet_create: %d", r);
	if (r) return 1;
	CHECK(S->magic == UMNET_MAGIC && S->version == UMNET_VERSION && S->tx.nslots == 256 && S->rx.nslots == 8 &&
	      S->fill.nslots == 16 && (S->features & UMNET_F_TX_SG) && S->link_status == UMNET_LINK_UP,
	      "shm header: %s, mac %02x:%02x:%02x:%02x:%02x:%02x, tx %u rx %u slots, %u rx buffers, features %#x", S->name,
	      S->mac[0], S->mac[1], S->mac[2], S->mac[3], S->mac[4], S->mac[5], S->tx.nslots, S->rx.nslots,
	      S->fill.nslots, S->features);
	memcpy(MYMAC, S->mac, 6);
	for (uint32_t i = 0; i < S->fill.nslots; i++)   /* lend the whole pool, in a scrambled order */
		lend((i * 5u) & (S->fill.nslots - 1));

	static uint8_t f[65536], rf[65536];
	char a1[16], a2[16], a3[16];

	/* disabled interface: frames are dropped */
	tx(f, dhcp_build(f, 1, 0x1111, 0, 0));
	uint32_t n = rx_raw(rf, 500);
	CHECK(n == 0 && S->rx_dropped >= 1, "enable=0: reply dropped (rx_dropped %llu)", (unsigned long long)S->rx_dropped);

	S->enable = 1;
	S->irq_mask = UMNET_IRQ_RX;
	umnet_notify(D, UMNET_QUEUE_CTRL);

	/* DHCP */
	struct dhcp_res dr;
	tx(f, dhcp_build(f, 1, 0x2222, 0, 0));
	n = rx_match(rf, 3000, is_dhcp_reply, NULL);
	dhcp_parse(rf, n, &dr);
	CHECK(n && dr.type == 2 && dr.yiaddr == 0x0a00020f && dr.router == 0x0a000202 && dr.dns == 0x0a000203,
	      "DHCP OFFER: yiaddr %s router %s dns %s lease %u s", ipstr(dr.yiaddr, a1), ipstr(dr.router, a2),
	      ipstr(dr.dns, a3), dr.lease);
	tx(f, dhcp_build(f, 3, 0x2223, dr.yiaddr, dr.server));
	n = rx_match(rf, 3000, is_dhcp_reply, NULL);
	dhcp_parse(rf, n, &dr);
	CHECK(n && dr.type == 5 && dr.yiaddr == 0x0a00020f && dr.mask == 0xffffff00, "DHCP ACK: %s mask %s",
	      ipstr(dr.yiaddr, a1), ipstr(dr.mask, a2));
	MYIP = dr.yiaddr;

	/* ARP for the gateway */
	memset(f, 0, 60);
	static const uint8_t bc[6] = { 0xff, 0xff, 0xff, 0xff, 0xff, 0xff };
	eth(f, bc, 0x0806);
	put16(f + 14, 1); put16(f + 16, 0x0800); f[18] = 6; f[19] = 4; put16(f + 20, 1);
	memcpy(f + 22, MYMAC, 6); put32(f + 28, MYIP); put32(f + 38, 0x0a000202);
	tx(f, 60);
	n = rx_match(rf, 2000, is_arp_reply_gw, NULL);
	if (n) memcpy(GWMAC, rf + 22, 6);
	CHECK(n != 0, "ARP: 10.0.2.2 is at %02x:%02x:%02x:%02x:%02x:%02x", GWMAC[0], GWMAC[1], GWMAC[2], GWMAC[3], GWMAC[4],
	      GWMAC[5]);

	/* ping the gateway */
	struct icmp_arg ia = { 0x4242, 1, 0x0a000202 };
	tx(f, echo_req(f, 0x0a000202, ia.id, ia.seq));
	n = rx_match(rf, 2000, is_echo_reply, &ia);
	CHECK(n != 0, "ICMP: echo reply from 10.0.2.2");

	/* IPv6: router solicitation -> RA with the ULA prefix; ICMPv6 echo to the gateway (answering its NS) */
	{
		static const uint8_t ll[8] = { 0xfe, 0x80 }, ula[8] = { 0xfd, 0x00, 0x00, 0x10, 0x00, 0x00, 0x00, 0x02 };
		static const uint8_t allr[16] = { 0xff, 0x02, [15] = 2 }, mc2[6] = { 0x33, 0x33, 0, 0, 0, 2 };
		uint8_t gw6[16] = { 0xfd, 0x00, 0x00, 0x10, 0x00, 0x00, 0x00, 0x02, [15] = 2 };
		eui64(MYLL6, ll);
		eui64(MYIP6, ula);
		uint8_t b[16] = { 133, 0, 0, 0, 0, 0, 0, 0, 1, 1 };
		memcpy(b + 10, MYMAC, 6);
		tx(f, icmp6(f, mc2, MYLL6, allr, b, 16));
		n = rx_match(rf, 3000, is_ra, NULL);
		char pfx[64] = "-";
		unsigned plen = 0;
		uint8_t gwmac6[6] = { 0 };
		memcpy(gwmac6, rf + 6, 6);
		for (uint32_t o = 14 + 40 + 16; n && o + 8 <= n && rf[o + 1]; o += rf[o + 1] * 8u)
			if (rf[o] == 3 && o + 32 <= n) {
				plen = rf[o + 2];
				inet_ntop(AF_INET6, rf + o + 16, pfx, sizeof(pfx));
			}
		CHECK(n && plen == 64 && !strcmp(pfx, "fd00:10:0:2::"), "IPv6: RA prefix %s/%u", pfx, plen);
		uint16_t id6 = 0x6666;
		uint8_t e[16] = { 128, 0, 0, 0, 0x66, 0x66, 0, 1, 'x', 'n', 'u', '-', 'u', 'm', '6', '!' };
		tx(f, icmp6(f, gwmac6, MYIP6, gw6, e, 16));
		n = rx_match(rf, 3000, is_echo6_reply, &id6);
		char from[64] = "-";
		if (n) inet_ntop(AF_INET6, rf + 14 + 8, from, sizeof(from));
		CHECK(n != 0, "IPv6: echo reply from %s", from);
	}

	/* TX scatter-gather: the same echo request in 3 guest-physical segments; then one with a segment outside RAM */
	ia.seq = 2;
	uint32_t el = echo_req(f, 0x0a000202, ia.id, ia.seq);
	tx_sg(f, el, 3, 0);
	n = rx_match(rf, 2000, is_echo_reply, &ia);
	CHECK(n != 0, "TX SG: echo request in 3 segments -> reply");
	uint64_t txd0 = S->tx_dropped;
	ia.seq = 3;
	el = echo_req(f, 0x0a000202, ia.id, ia.seq);
	tx_sg(f, el, 2, RAM_PA + RAM_SIZE - 8);
	n = rx_match(rf, 700, is_echo_reply, &ia);
	CHECK(n == 0 && S->tx_dropped == txd0 + 1, "TX SG: segment beyond guest RAM -> frame dropped");

	/* v2.1 large-MTU link: a 4042-byte echo (TX by segments: longer than a slot). The reply needs 2 RX buffers: without
	   the guest's UMNET_F_RX_MRG ack the host drops it, with the ack it comes as 2 descs (MORE, DATA_VALID) */
	CHECK(S->mtu == UMNET_MTU_DEFAULT && S->max_frame == UMNET_MTU_DEFAULT + 14 && (S->features & UMNET_F_RX_MRG) &&
	      (S->features & UMNET_F_CSUM), "v2.1: mtu %u, max_frame %u, features %#x", S->mtu, S->max_frame, S->features);
	uint64_t rxd0 = S->rx_dropped;
	ia.seq = 4;
	el = echo_req_n(f, 0x0a000202, ia.id, ia.seq, 4000);
	tx_sg(f, el, 2, 0);
	n = rx_match(rf, 700, is_echo_reply, &ia);
	CHECK(n == 0 && S->rx_dropped > rxd0, "v2.1: %u-byte reply without the guest's RX_MRG ack -> dropped", el);
	S->guest_features = UMNET_F_RX_MRG | UMNET_F_CSUM;
	ia.seq = 5;
	el = echo_req_n(f, 0x0a000202, ia.id, ia.seq, 4000);
	tx_sg(f, el, 2, 0);
	n = rx_match(rf, 2000, is_echo_reply, &ia);
	CHECK(n == el && g_rx_ndesc == 2 && (g_rx_flags & UMNET_DESC_DATA_VALID) && !memcmp(rf + 42, f + 42, 4000),
	      "v2.1: %u-byte echo reply in %u descs (flags %#x), payload intact", n, g_rx_ndesc, g_rx_flags);

	/* backlog: 20 pings without draining an 8-slot RX ring, then drain */
	for (uint16_t s = 100; s < 120; s++) tx(f, echo_req(f, 0x0a000202, ia.id, s));
	usleep(300000);
	unsigned got = 0;
	for (uint16_t s = 100; s < 120; s++) { ia.seq = s; if (rx_match(rf, 2000, is_echo_reply, &ia)) got++; }
	struct umnet_stats st;
	umnet_get_stats(D, &st);
	CHECK(got == 20 && st.rx_backlogged > 0, "RX backlog: 20/20 replies through an 8-slot ring (%llu backlogged)",
	      (unsigned long long)st.rx_backlogged);

	/* RX pool: 24 replies, 16 buffers. The guest keeps every buffer it gets (like a stack holding mbufs): the host
	   runs dry and backlogs (rx_need_fill); lending the buffers back late and in reverse order delivers the rest. */
	{
		struct umnet_ring *r = &S->rx;
		uint32_t held[32], nh = 0;
		unsigned seen = 0, early = 0;
		for (uint16_t q = 200; q < 224; q++) tx(f, echo_req(f, 0x0a000202, ia.id, q));
		int64_t end = now_ms() + 2000;
		while (nh < S->fill.nslots && now_ms() < end) {
			uint32_t c = r->cons;
			if (c == __atomic_load_n(&r->prod, __ATOMIC_ACQUIRE)) { usleep(10000); continue; }
			struct umnet_desc *dd = (struct umnet_desc *)(SHM + r->desc_offset) + (c & (r->nslots - 1));
			const uint8_t *fr = SHM + r->buf_offset + (uint64_t)dd->buf * r->slot_size;
			if (dd->len >= 42 && fr[23] == 1 && fr[34] == 0 && get16(fr + 40) >= 200 && get16(fr + 40) < 224)
				seen |= 1u << (get16(fr + 40) - 200);
			held[nh++] = dd->buf;
			__atomic_store_n(&r->cons, c + 1, __ATOMIC_RELEASE);
			umnet_notify(D, UMNET_QUEUE_RX);
		}
		usleep(200000);
		early = (unsigned)__builtin_popcount(seen);
		uint32_t need = __atomic_load_n(&S->rx_need_fill, __ATOMIC_ACQUIRE);
		int stalled = r->cons == __atomic_load_n(&r->prod, __ATOMIC_ACQUIRE);
		for (uint32_t k = nh; k-- > 0;) lend(held[k]);   /* reverse order */
		umnet_notify(D, UMNET_QUEUE_RX);
		for (uint32_t k; (k = rx_raw(rf, 800)) != 0;)
			if (k >= 42 && rf[23] == 1 && rf[34] == 0 && get16(rf + 40) >= 200 && get16(rf + 40) < 224)
				seen |= 1u << (get16(rf + 40) - 200);
		CHECK(nh == 16 && early == 16 && need == 1 && stalled && __builtin_popcount(seen) == 24,
		      "RX pool: 16 buffers held -> host waits (rx_need_fill %u); after lending them back in reverse order "
		      "%d/24 replies", need, __builtin_popcount(seen));
	}

	/* policy: cloud metadata address is never sent out */
	uint64_t denied0 = st.tx_denied;
	ia.seq = 7; ia.from = 0xa9fea9fe;
	tx(f, echo_req(f, 0xa9fea9fe, ia.id, ia.seq));
	tx(f, udp(f, GWMAC, MYIP, 0xa9fea9fe, 40001, 80, "x", 1));
	n = rx_match(rf, 1000, is_echo_reply, &ia);
	umnet_get_stats(D, &st);
	CHECK(n == 0 && st.tx_denied == denied0 + 2, "policy: 2 frames to 169.254.169.254 dropped before libslirp");

	/* DNS + TCP through the NAT */
	if (offline) {
		printf("SKIP DNS / TCP (offline)\n");
		g_skip += 2;
	} else {
		struct dns_arg da = { 0x5151, 33333 };
		uint64_t c0 = (umnet_get_stats(D, &st), st.tx_csum);
		uint32_t ql = dns_query(f, "www.example.com", da.id, da.port);
		make_partial4(f);   /* checksum offload: the host completes it, else libslirp drops the query */
		tx_flags(f, ql, UMNET_DESC_CSUM);
		n = rx_match(rf, 5000, is_dns_reply, &da);
		unsigned an = 0;
		uint32_t aip = n ? dns_first_a(rf, n, &an) : 0;
		umnet_get_stats(D, &st);
		CHECK(n && aip && st.tx_csum == c0 + 1, "DNS via 10.0.2.3 (query sent with checksum offload): www.example.com -> "
		      "%s (%u answers, rcode %u)", ipstr(aip, a1), an, n ? (rf[45] & 15) : 99);
		if (aip) {
			char resp[4096];
			int rl = http_head(aip, "www.example.com", resp, sizeof(resp));
			char *eol = rl > 0 ? strpbrk(resp, "\r\n") : NULL;
			if (eol) *eol = 0;
			CHECK(rl > 0 && !strncmp(resp, "HTTP/1.", 7), "TCP via NAT: HEAD http://www.example.com/ -> \"%s\" (%d bytes)",
			      rl > 0 ? resp : "", rl);
		} else {
			g_fail++;
			printf("FAIL TCP: no address\n");
		}
	}

	test_hostile_sizes();
	audit_sockets();
	umnet_get_stats(D, &st);
	printf("     stats: tx %llu (dropped %llu, denied %llu), rx %llu (dropped %llu, backlogged %llu), irqs %u\n",
	       (unsigned long long)st.tx_frames, (unsigned long long)st.tx_dropped, (unsigned long long)st.tx_denied,
	       (unsigned long long)st.rx_frames, (unsigned long long)st.rx_dropped, (unsigned long long)st.rx_backlogged, g_irqs);
	umnet_destroy(D);
	printf("DONE pass=%d fail=%d skip=%d\n", g_pass, g_fail, g_skip);
	return g_fail ? 1 : 0;
}
