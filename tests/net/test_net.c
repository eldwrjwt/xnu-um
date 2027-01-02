/*
 * tests/net: unit + loopback test of the xnu-um net0 device (host/dev/net/umnet.c) and its NAT helper xnu-um-net
 * (natmain.c, with the real libslirp), spawned as the host spawns it (core/helper.c, keep_net). A fake guest drives
 * the shared-memory rings exactly as drivers/UMNet does (include/um/dev_net.h) and speaks just enough DHCP, ARP,
 * ICMP, DNS and TCP to check the NAT end to end. Every frame goes to a pcap file.
 *
 *   test-net -H HELPER -d DIR [-p out.pcap]     DIR: a folder of ours for the test's resolv.conf
 *
 * No real network: the test first moves into its own user and network namespaces (it needs them: run the
 * container with --security-opt seccomp=unconfined; without them the server checks are skipped), gives lo the
 * address 192.0.2.1 and runs its own servers there: DNS on 127.0.0.1:53 (the helper's resolver, which the guest itself
 * may not reach), HTTP on 192.0.2.1:8080, UDP echo on 192.0.2.1:7, and a listener on 127.0.0.1:8081 that must never
 * see a connection.
 * The helper's log (its stderr) is read back for the guard's refusals and its own socket audit.
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#define _GNU_SOURCE
#include "umnet.h"
#include "natdns.h"
#include "nataudit.h"
#include "netpol.h"
#include "um_helper.h"
#include <um/dev_net.h>
#include <arpa/inet.h>
#include <dirent.h>
#include <fcntl.h>
#include <net/if.h>
#include <poll.h>
#include <sched.h>
#include <stdarg.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <errno.h>
#include <pthread.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

/* core/helper.c's two needs from the runtime */
int um_verbose = 1;
void um_log(const char *fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	fputs("xnu-um: ", stderr);
	vfprintf(stderr, fmt, ap);
	fputc('\n', stderr);
	va_end(ap);
}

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

/* memory outside the fake RAM that the device may read through env.read_pa (as the fast mode's heap file) */
#define FAKEW_PA 0x40000000000ull
static uint8_t FAKEW[8192];
static _Atomic unsigned g_fake_reads;
static int fake_read_pa(void *ctx, uint64_t pa, void *dst, uint32_t len)
{
	(void)ctx;
	if (pa < FAKEW_PA || pa - FAKEW_PA > sizeof(FAKEW) || len > sizeof(FAKEW) - (pa - FAKEW_PA))
		return -1;
	memcpy(dst, FAKEW + (pa - FAKEW_PA), len);
	g_fake_reads++;
	return 0;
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

/* the guest's answer to an ARP request for MYIP, as a 60-byte frame in f[64] */
static void arp_reply_build(uint8_t *f, const uint8_t *req)
{
	memset(f, 0, 64);
	eth(f, req + 6, 0x0806);
	uint8_t *a = f + 14;
	put16(a, 1); put16(a + 2, 0x0800); a[4] = 6; a[5] = 4; put16(a + 6, 2);
	memcpy(a + 8, MYMAC, 6); put32(a + 14, MYIP);
	memcpy(a + 18, req + 14 + 8, 6); memcpy(a + 24, req + 14 + 14, 4);
}

static void arp_reply_to(const uint8_t *req)
{
	uint8_t f[64];
	arp_reply_build(f, req);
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
/* Ethernet + IPv6 + UDP (checksummed) */
static uint32_t udp6(uint8_t *f, const uint8_t *dmac, const uint8_t *src, const uint8_t *dst, uint16_t sp,
                     uint16_t dp, const void *pl, uint32_t n)
{
	uint32_t o = eth(f, dmac, 0x86dd);
	uint8_t *ip = f + o, *u = ip + 40;
	const uint32_t ul = 8 + n;
	memset(ip, 0, 48);
	ip[0] = 0x60; put16(ip + 4, (uint16_t)ul); ip[6] = 17; ip[7] = 64;
	memcpy(ip + 8, src, 16); memcpy(ip + 24, dst, 16);
	put16(u, sp); put16(u + 2, dp); put16(u + 4, (uint16_t)ul);
	memcpy(u + 8, pl, n);
	uint32_t sum = 17 + ul;
	for (int i = 0; i < 32; i += 2) sum += (uint32_t)(ip[8 + i] << 8 | ip[9 + i]);
	const uint16_t c = csum(u, ul, sum);
	put16(u + 6, c ? c : 0xffff);
	return o + 40 + ul;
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
static int http_head(uint32_t ip, uint16_t port, const char *host, char *resp, size_t cap)
{
	static uint8_t f[2048], r[65536];   /* r: rx_raw may write a whole large-MTU frame */
	static uint16_t lp = 40000;
	struct tcp_arg a = { ip, port, lp++ };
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

/* ---------------- socket audit (nataudit.c, run here on this process) ---------------- */

/* the audit must catch a real listener: open one on 127.0.0.1 (test only, closed right away) */
static void test_audit_detects_listener(void)
{
	struct nataudit au;
	struct nataudit_result a;
	const int op = nataudit_open(&au);
	int s = socket(AF_INET, SOCK_STREAM, 0);
	struct sockaddr_in sa = { .sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
	int ok = !op && s >= 0 && !bind(s, (struct sockaddr *)&sa, sizeof(sa)) && !listen(s, 1);
	int v = ok ? nataudit_run(&au, &a, NULL, 0) : -1;
	if (s >= 0)
		close(s);
	int v2 = nataudit_run(&au, &a, NULL, 0);
	CHECK(ok && v == 1 && v2 == 0, "socket audit detects a planted 127.0.0.1 listener (%d violation(s)), and its removal", v);
	char la[64];
	unsigned port = 0, st = 0;
	unsigned long ino = 0;
	int p = nataudit_parse_line("   1: 0100007F:1F91 00000000:0000 0A 00000000:00000000 00:00000000 00000000  1000"
	                            "        0 123456 1 0000000000000000 100 0 0 10 0", la, sizeof(la), &port, &st, &ino);
	CHECK(p && port == 8081 && st == 0x0a && ino == 123456 && !strcmp(la, "0100007F:1F91"),
	      "socket audit: a /proc/net/tcp line parsed (port %u, state %02x, inode %lu)", port, st, ino);
}

/* ---------------- the test's own network (no real network) ---------------- */

static int write_file(const char *path, const char *s)
{
	int fd = open(path, O_WRONLY | O_CLOEXEC);
	if (fd < 0)
		return -1;
	ssize_t n = write(fd, s, strlen(s));
	close(fd);
	return n == (ssize_t)strlen(s) ? 0 : -1;
}

#define OWNIP 0xc0000202u   /* 192.0.2.2: the test's "own address of the host" (own=), with a listener */
#define LANIP 0x0a630001u   /* 10.99.0.1: a "local network" address for lan=0 */

/* own user + network namespace; lo up with 192.0.2.1, 192.0.2.2 and 10.99.0.1 as more addresses. 0, or -1 */
static int own_network(void)
{
	const unsigned uid = (unsigned)getuid(), gid = (unsigned)getgid();
	if (unshare(CLONE_NEWUSER | CLONE_NEWNET))
		return -1;
	char m[64];
	snprintf(m, sizeof(m), "%u %u 1", uid, uid);
	write_file("/proc/self/setgroups", "deny");
	if (write_file("/proc/self/uid_map", m))
		return -1;
	snprintf(m, sizeof(m), "%u %u 1", gid, gid);
	if (write_file("/proc/self/gid_map", m))
		return -1;
	int s = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
	struct ifreq ifr;
	memset(&ifr, 0, sizeof(ifr));
	snprintf(ifr.ifr_name, sizeof(ifr.ifr_name), "lo");
	ifr.ifr_flags = IFF_UP | IFF_LOOPBACK | IFF_RUNNING;
	int r = s >= 0 && !ioctl(s, SIOCSIFFLAGS, &ifr) ? 0 : -1;
	static const uint32_t addr[] = { 0xc0000201, OWNIP, LANIP };   /* lo:1 192.0.2.1, lo:2 192.0.2.2, lo:3 10.99.0.1 */
	for (unsigned i = 0; i < sizeof(addr) / sizeof(addr[0]) && !r; i++) {
		memset(&ifr, 0, sizeof(ifr));
		snprintf(ifr.ifr_name, sizeof(ifr.ifr_name), "lo:%u", i + 1);
		struct sockaddr_in *a = (struct sockaddr_in *)&ifr.ifr_addr;
		a->sin_family = AF_INET;
		a->sin_addr.s_addr = htonl(addr[i]);
		if (ioctl(s, SIOCSIFADDR, &ifr))
			r = -1;
	}
	if (s >= 0)
		close(s);
	return r;
}

static _Atomic unsigned g_dns_q, g_http_conns, g_forbidden_conns, g_own_conns, g_lan_conns;
static _Atomic int g_dns_mute;   /* 1: the test's resolver reads queries and never answers */

/* DNS on 127.0.0.1:53 and 10.99.0.1:53: "test.example" A -> 192.0.2.1, anything else NXDOMAIN */
static void *dns_server(void *arg)
{
	int s = (int)(intptr_t)arg;
	uint8_t b[1500];
	for (;;) {
		struct sockaddr_in from;
		socklen_t fl = sizeof(from);
		ssize_t n = recvfrom(s, b, sizeof(b) - 16, 0, (struct sockaddr *)&from, &fl);
		if (n < 17)
			continue;
		g_dns_q++;
		if (g_dns_mute)
			continue;   /* a silent resolver */
		static const uint8_t qn[] = { 4, 't', 'e', 's', 't', 7, 'e', 'x', 'a', 'm', 'p', 'l', 'e', 0, 0, 1, 0, 1 };
		const int hit = n >= 12 + (ssize_t)sizeof(qn) && !memcmp(b + 12, qn, sizeof(qn));
		b[2] = 0x81;
		b[3] = hit ? 0x80 : 0x83;
		size_t len = (size_t)n;
		if (hit) {
			b[6] = 0; b[7] = 1;
			static const uint8_t ans[] = { 0xc0, 12, 0, 1, 0, 1, 0, 0, 0, 60, 0, 4, 192, 0, 2, 1 };
			len = 12 + sizeof(qn);
			memcpy(b + len, ans, sizeof(ans));
			len += sizeof(ans);
		}
		sendto(s, b, len, 0, (struct sockaddr *)&from, fl);
	}
	return NULL;
}

/* HTTP on 192.0.2.1:8080 (one short answer per connection), and the listener that must stay unreached */
static void *http_server(void *arg)
{
	int s = (int)(intptr_t)arg;
	for (;;) {
		int c = accept4(s, NULL, NULL, SOCK_CLOEXEC);
		if (c < 0)
			continue;
		g_http_conns++;
		char b[1024];
		(void)!read(c, b, sizeof(b));
		static const char resp[] = "HTTP/1.0 200 OK\r\nContent-Length: 0\r\n\r\n";
		(void)!write(c, resp, sizeof(resp) - 1);
		close(c);
	}
	return NULL;
}

/* the listener on the host's own address 192.0.2.2:8080: must never see a connection */
static void *own_server(void *arg)
{
	int s = (int)(intptr_t)arg;
	for (;;) {
		int c = accept4(s, NULL, NULL, SOCK_CLOEXEC);
		if (c >= 0) {
			g_own_conns++;
			close(c);
		}
	}
	return NULL;
}

/* a TCP listener on 10.99.0.1:8080: counts connections, lan=1 reaches it, lan=0 must not */
static void *lan_server(void *arg)
{
	int s = (int)(intptr_t)arg;
	for (;;) {
		int c = accept4(s, NULL, NULL, SOCK_CLOEXEC);
		if (c >= 0) {
			g_lan_conns++;
			close(c);
		}
	}
	return NULL;
}

static void *forbidden_server(void *arg)
{
	int s = (int)(intptr_t)arg;
	for (;;) {
		int c = accept4(s, NULL, NULL, SOCK_CLOEXEC);
		if (c >= 0) {
			g_forbidden_conns++;
			close(c);
		}
	}
	return NULL;
}

static int listen_on(int type, uint32_t ip, uint16_t port)
{
	int s = socket(AF_INET, type | SOCK_CLOEXEC, 0), one = 1;
	struct sockaddr_in sa = { .sin_family = AF_INET, .sin_port = htons(port), .sin_addr.s_addr = htonl(ip) };
	setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
	if (s < 0 || bind(s, (struct sockaddr *)&sa, sizeof(sa)) || (type == SOCK_STREAM && listen(s, 64))) {
		if (s >= 0)
			close(s);
		return -1;
	}
	return s;
}

/* UDP echo on 192.0.2.1:7 */
static void *echo_server(void *arg)
{
	int s = (int)(intptr_t)arg;
	uint8_t b[2048];
	for (;;) {
		struct sockaddr_in from;
		socklen_t fl = sizeof(from);
		ssize_t n = recvfrom(s, b, sizeof(b), 0, (struct sockaddr *)&from, &fl);
		if (n > 0)
			sendto(s, b, (size_t)n, 0, (struct sockaddr *)&from, fl);
	}
	return NULL;
}

static int start_servers(void)
{
	int d = listen_on(SOCK_DGRAM, 0x7f000001, 53), h = listen_on(SOCK_STREAM, 0xc0000201, 8080),
	    x = listen_on(SOCK_STREAM, 0x7f000001, 8081), e = listen_on(SOCK_DGRAM, 0xc0000201, 7),
	    o = listen_on(SOCK_STREAM, OWNIP, 8080), ld = listen_on(SOCK_DGRAM, LANIP, 53),
	    lh = listen_on(SOCK_STREAM, LANIP, 8080);
	if (d < 0 || h < 0 || x < 0 || e < 0 || o < 0 || ld < 0 || lh < 0)
		return -1;
	pthread_t t;
	pthread_create(&t, NULL, own_server, (void *)(intptr_t)o);
	pthread_create(&t, NULL, dns_server, (void *)(intptr_t)ld);
	pthread_create(&t, NULL, lan_server, (void *)(intptr_t)lh);
	pthread_create(&t, NULL, echo_server, (void *)(intptr_t)e);
	pthread_create(&t, NULL, dns_server, (void *)(intptr_t)d);
	pthread_create(&t, NULL, http_server, (void *)(intptr_t)h);
	pthread_create(&t, NULL, forbidden_server, (void *)(intptr_t)x);
	return 0;
}

/* ---------------- the helper ---------------- */

static struct um_helper *H;
static pthread_mutex_t g_hl_mu = PTHREAD_MUTEX_INITIALIZER;
static char g_hlog[65536];          /* the helper's stderr, as read so far */
static size_t g_hlog_n;
static _Atomic int g_h_exited, g_h_status;

static void h_exit(void *ctx, int ws) { (void)ctx; g_h_status = ws; g_h_exited = 1; }

static void *hlog_reader(void *arg)
{
	int fd = (int)(intptr_t)arg;
	char b[4096];
	ssize_t n;
	while ((n = read(fd, b, sizeof(b))) > 0) {
		fwrite(b, 1, (size_t)n, stdout);
		pthread_mutex_lock(&g_hl_mu);
		size_t c = (size_t)n < sizeof(g_hlog) - 1 - g_hlog_n ? (size_t)n : sizeof(g_hlog) - 1 - g_hlog_n;
		memcpy(g_hlog + g_hlog_n, b, c);
		g_hlog_n += c;
		g_hlog[g_hlog_n] = 0;
		pthread_mutex_unlock(&g_hl_mu);
	}
	return NULL;
}

/* how often s appears in the helper's log */
static unsigned hlog_count(const char *s)
{
	unsigned k = 0;
	pthread_mutex_lock(&g_hl_mu);
	for (const char *p = g_hlog; (p = strstr(p, s)); p += strlen(s))
		k++;
	pthread_mutex_unlock(&g_hl_mu);
	return k;
}

/* the helper on one end of a new link, with the policy table pol (umnp_to_arg), ipv6 ("ipv6=on" or "ipv6=off") and
   its stderr into hlog_reader; the host end, or -1 */
static int spawn_helper(const char *path, const char *resolv, const char *pol, const char *ipv6)
{
	int sp[2], lp[2];
	if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sp) || pipe2(lp, O_CLOEXEC))
		return -1;
	static char e_resolv[1100], e_lib[1100];
	const char *env[3] = { NULL, NULL, NULL };
	int ne = 0;
	snprintf(e_resolv, sizeof(e_resolv), "XNU_UM_NET_RESOLV=%s", resolv);
	env[ne++] = e_resolv;
	const char *lib = getenv("XNU_UM_LIBSLIRP");
	if (lib && *lib) {
		snprintf(e_lib, sizeof(e_lib), "XNU_UM_LIBSLIRP=%s", lib);
		env[ne++] = e_lib;
	}
	static char a_pol[4 + UMNP_ARG_MAX];
	snprintf(a_pol, sizeof(a_pol), "pol=%s", pol);
	const char *argv[] = { "mtu=16384", ipv6, "verbose=1", a_pol, NULL };
	struct um_helper_cfg c = { .name = "xnu-um-net", .path = path, .argv = argv, .env = env, .fds = &sp[1],
	                           .nfds = 1, .watch_fd = -1, .rlimit_nofile = 4096, .keep_net = 1, .on_exit = h_exit };
	/* the helper's fds 1 and 2 are the runtime's stderr: a pipe to the reader while it starts */
	fflush(stderr);
	const int save = dup(2);
	dup2(lp[1], 2);
	const char *why = NULL;
	int r = um_helper_spawn(&c, &H, &why);
	dup2(save, 2);
	close(save);
	close(lp[1]);
	close(sp[1]);
	if (r) {
		printf("     helper spawn: %d (%s)\n", r, why ? why : "?");
		close(sp[0]);
		close(lp[0]);
		return -1;
	}
	pthread_t t;
	pthread_create(&t, NULL, hlog_reader, (void *)(intptr_t)lp[0]);
	return sp[0];
}

/* a TCP SYN from the guest, as a frame (ip4 fills the checksums) */
static uint32_t syn_frame(uint8_t *f, uint32_t dst, uint16_t dport, uint16_t sport)
{
	struct tcp_arg a = { dst, dport, sport };
	return tcp_seg(f, &a, 0x5000, 0, 0x02, NULL, 0, 1);
}

/* the host's own addresses (umnp_add_host_addrs): the test's namespace, and an if_inet6 file of its own */
static void test_host_addrs(const char *dir, int own)
{
	struct umnp p;
	umnp_default(&p);
	int e4, e6;
	int full = umnp_add_host_addrs(&p, NULL, &e4, &e6);
	unsigned seen = 0;   /* bit 0: 192.0.2.1, 1: 192.0.2.2, 2: 10.99.0.1, in any order */
	for (uint32_t i = 0; i < p.nown4; i++)
		seen |= p.own4[i] == 0xc0000201 ? 1u : p.own4[i] == OWNIP ? 2u : p.own4[i] == LANIP ? 4u : 8u;
	const int has1 = p.nown4 == 3, has2 = seen == 7;
	for (uint32_t i = 0; own && !has2 && i < p.nown4; i++)
		printf("     own IPv4 %08x\n", p.own4[i]);
	if (own)
		CHECK(!e4 && !full && has1 && has2 && p.nown6 == 0, "host addresses: 192.0.2.1, 192.0.2.2 and 10.99.0.1 of lo "
		      "taken, 127.0.0.1 and ::1 left out (%u IPv4, %u IPv6, if_inet6: %s)", p.nown4, p.nown6,
		      e6 ? strerror(e6) : "ok");
	else
		CHECK(!e4 && !full, "host addresses: this namespace's read (%u IPv4, %u IPv6)", p.nown4, p.nown6);
	/* 30 lines refused anyway, then 20 global addresses, then a line cut off: 16 taken, the list full */
	char path[1100];
	snprintf(path, sizeof(path), "%s/if_inet6", dir);
	FILE *f = fopen(path, "w");
	if (!f) {
		CHECK(0, "host addresses: %s: %s", path, strerror(errno));
		return;
	}
	for (int i = 0; i < 15; i++)
		fprintf(f, "fe8000000000000000000000000000%02x 02 40 20 80       lo\n", i + 1);
	for (int i = 0; i < 15; i++)
		fprintf(f, "00000000000000000000000000000001 01 80 10 80       lo\n");
	for (int i = 0; i < 20; i++)
		fprintf(f, "20010db80000000000000000000000%02x 03 40 00 80     eth0\n", i + 1);
	fprintf(f, "20010db8000000000000000000ff");   /* no end of line */
	fclose(f);
	umnp_default(&p);
	full = umnp_add_host_addrs(&p, path, &e4, &e6);
	static const uint8_t first[16] = { 0x20, 0x01, 0x0d, 0xb8, [15] = 1 };
	static const uint8_t last[16] = { 0x20, 0x01, 0x0d, 0xb8, [15] = 16 };
	CHECK(!e6 && (full & UMNP_HOST_FULL6) && p.nown6 == 16 && !memcmp(p.own6[0], first, 16) &&
	      !memcmp(p.own6[15], last, 16), "host addresses: of 20 global ones after 30 link-local and loopback lines "
	      "the first 16 taken, the list full (%u)", p.nown6);
	umnp_default(&p);
	snprintf(path, sizeof(path), "%s/no-such-file", dir);
	umnp_add_host_addrs(&p, path, &e4, &e6);
	CHECK(e6 == ENOENT && p.nown6 == 0, "host addresses: a missing if_inet6 is reported (%s)", strerror(e6));
}

/* the next frame on the link matching p within ms, answering libslirp's ARP requests for MYIP meanwhile; its length,
   or 0 */
static uint32_t link_match(int link, uint8_t *out, int ms, pred_fn p, void *arg)
{
	const int64_t end = now_ms() + ms;
	for (;;) {
		const int64_t left = end - now_ms();
		struct pollfd pf = { .fd = link, .events = POLLIN };
		if (left <= 0 || poll(&pf, 1, (int)left) <= 0)
			return 0;
		const ssize_t n = recv(link, out, 65536, MSG_DONTWAIT);
		if (n == 0)
			return 0;   /* the helper is gone */
		if (n < 0)
			continue;
		if (n >= 42 && get16(out + 12) == 0x0806 && get16(out + 20) == 1 && get32(out + 38) == MYIP) {
			uint8_t a[64];
			arp_reply_build(a, out);
			send(link, a, 60, MSG_NOSIGNAL);
			continue;
		}
		if (p(out, (uint32_t)n, arg))
			return (uint32_t)n;
	}
}

/* lan=0: a second helper whose resolver sits at 10.99.0.1 (a local network), driven by frames written onto its link
   directly (the host's check never sees them: this is the helper's own check) */
static void test_lan0(const char *helper, const char *dir)
{
	char resolv[1024], a1[16];
	snprintf(resolv, sizeof(resolv), "%s/resolv-lan.conf", dir);
	FILE *rf0 = fopen(resolv, "w");
	if (rf0) {
		fprintf(rf0, "# test-net: the test's DNS server, in a local network\nnameserver 10.99.0.1\n");
		fclose(rf0);
	}
	struct umnp p;
	umnp_default(&p);
	p.lan = 0;
	char arg[UMNP_ARG_MAX];
	const unsigned s0 = hlog_count("local networks refused"), a0 = hlog_count("socket audit (start)");
	g_h_exited = 0;
	const int link = umnp_to_arg(&p, arg, sizeof(arg)) ? -1 : spawn_helper(helper, resolv, arg, "ipv6=on");
	for (int64_t until = now_ms() + 3000; link >= 0 && hlog_count("sandbox locked") < 2 && now_ms() < until;)
		usleep(10000);
	CHECK(link >= 0 && hlog_count("local networks refused") == s0 + 1, "lan=0: a second helper (pid %d, \"%s\"), "
	      "its start line says local networks refused", H ? (int)um_helper_pid(H) : -1, arg);
	if (link < 0)
		return;
	static uint8_t f[2048], rf[65536];

	/* libslirp learns the guest's MAC and address from its ARP request for the gateway */
	static const uint8_t bc[6] = { 0xff, 0xff, 0xff, 0xff, 0xff, 0xff };
	memset(f, 0, 60);
	eth(f, bc, 0x0806);
	put16(f + 14, 1); put16(f + 16, 0x0800); f[18] = 6; f[19] = 4; put16(f + 20, 1);
	memcpy(f + 22, MYMAC, 6); put32(f + 28, MYIP); put32(f + 38, 0x0a000202);
	send(link, f, 60, MSG_NOSIGNAL);
	uint32_t n = link_match(link, rf, 2000, is_arp_reply_gw, NULL);
	CHECK(n != 0, "lan=0: ARP for 10.0.2.2 answered on the link");

	/* DNS via 10.0.2.3: the helper asks the resolver on 10.99.0.1 itself, so lan=0 does not cut it off */
	struct dns_arg da = { 0x5353, 33400 };
	const unsigned q0 = g_dns_q;
	uint32_t fl = dns_query(f, "test.example", da.id, da.port);
	send(link, f, fl, MSG_NOSIGNAL);
	n = link_match(link, rf, 5000, is_dns_reply, &da);
	unsigned an = 0;
	const uint32_t aip = n ? dns_first_a(rf, n, &an) : 0;
	CHECK(n && aip == 0xc0000201 && g_dns_q == q0 + 1, "lan=0: DNS via 10.0.2.3 still answered by the resolver on "
	      "10.99.0.1: test.example -> %s", ipstr(aip, a1));

	/* the guest's own traffic: to 10.99.0.1 (TCP, UDP), fd12::1 and ::ffff:10.99.0.1 refused; 192.0.2.1 reached */
	static const uint8_t rootq[17] = { 0x12, 0x34, 1, 0, 0, 1, [12] = 0, 0, 1, 0, 1 };   /* ". A" */
	static const uint8_t fd12[16] = { 0xfd, 0x12, [15] = 1 };
	static const uint8_t m4[16] = { [10] = 0xff, [11] = 0xff, [12] = 10, [13] = 99, [14] = 0, [15] = 1 };
	const unsigned l0 = hlog_count("refused: local network"), c0 = g_lan_conns, q1 = g_dns_q, h0 = g_http_conns;
	fl = syn_frame(f, LANIP, 8080, 42030);
	send(link, f, fl, MSG_NOSIGNAL);
	fl = udp(f, GWMAC, MYIP, LANIP, 42031, 53, rootq, sizeof(rootq));
	send(link, f, fl, MSG_NOSIGNAL);
	fl = udp6(f, GWMAC, MYIP6, fd12, 42032, 53, rootq, sizeof(rootq));
	send(link, f, fl, MSG_NOSIGNAL);
	fl = udp6(f, GWMAC, MYIP6, m4, 42033, 53, rootq, sizeof(rootq));
	send(link, f, fl, MSG_NOSIGNAL);
	struct tcp_arg ta = { 0xc0000201, 8080, 42034 };
	fl = syn_frame(f, ta.rip, ta.rport, ta.lport);
	send(link, f, fl, MSG_NOSIGNAL);
	n = link_match(link, rf, 3000, is_tcp_from, &ta);
	const int syn = n && (rf[47] & 0x12) == 0x12;
	fl = tcp_seg(f, &ta, 0x5001, 0, 0x04, NULL, 0, 0);
	send(link, f, fl, MSG_NOSIGNAL);
	usleep(1000000);
	const unsigned l1 = hlog_count("refused: local network");
	CHECK(l1 >= l0 + 4 && g_lan_conns == c0 && g_dns_q == q1 && syn && g_http_conns == h0 + 1,
	      "lan=0: TCP and UDP to 10.99.0.1, UDP to fd12::1 and ::ffff:10.99.0.1 refused in the helper (%u), nothing "
	      "reached (%u connections, %u queries); TCP to 192.0.2.1:8080 answered", l1 - l0, g_lan_conns - c0,
	      g_dns_q - q1);

	CHECK(um_helper_kill(H) == 0, "lan=0: helper killed");
	for (int64_t until = now_ms() + 3000; !g_h_exited && now_ms() < until;)
		usleep(10000);
	CHECK(g_h_exited && hlog_count("socket audit (start)") == a0 + 1 && hlog_count("POLICY VIOLATION") == 0,
	      "lan=0: the helper's socket audit ran and found no listener; it is gone");
	um_helper_stop(H);
	close(link);
}

/* ipv6=off with lan=0: the guest's IPv6 frames reach no socket of the helper (else the guard would log its refusal
   of fd12::1 and ::ffff:10.99.0.1, family 10); IPv4 to 10.99.0.1 is still refused (family 2) */
static void test_ipv6_off(const char *helper, const char *dir)
{
	char resolv[1024];
	snprintf(resolv, sizeof(resolv), "%s/resolv-lan.conf", dir);
	struct umnp p;
	umnp_default(&p);
	p.lan = 0;
	char arg[UMNP_ARG_MAX];
	const unsigned s0 = hlog_count("sandbox locked"), o0 = hlog_count("IPv6 off, local networks refused");
	const unsigned r4 = hlog_count("refused: local network (family 2)");
	const unsigned r6 = hlog_count("refused: local network (family 10)"), q0 = g_dns_q;
	g_h_exited = 0;
	const int link = umnp_to_arg(&p, arg, sizeof(arg)) ? -1 : spawn_helper(helper, resolv, arg, "ipv6=off");
	for (int64_t until = now_ms() + 3000; link >= 0 && hlog_count("sandbox locked") == s0 && now_ms() < until;)
		usleep(10000);
	CHECK(link >= 0 && hlog_count("IPv6 off, local networks refused") == o0 + 1, "ipv6=off: a third helper (pid %d), "
	      "its start line says IPv6 off", H ? (int)um_helper_pid(H) : -1);
	if (link < 0)
		return;
	static uint8_t f[2048];
	static const uint8_t rootq[17] = { 0x12, 0x34, 1, 0, 0, 1, [12] = 0, 0, 1, 0, 1 };   /* ". A" */
	static const uint8_t fd12[16] = { 0xfd, 0x12, [15] = 1 };
	static const uint8_t m4[16] = { [10] = 0xff, [11] = 0xff, [12] = 10, [13] = 99, [14] = 0, [15] = 1 };
	uint32_t fl = udp6(f, GWMAC, MYIP6, fd12, 42040, 53, rootq, sizeof(rootq));
	send(link, f, fl, MSG_NOSIGNAL);
	fl = udp6(f, GWMAC, MYIP6, m4, 42041, 53, rootq, sizeof(rootq));
	send(link, f, fl, MSG_NOSIGNAL);
	fl = udp(f, GWMAC, MYIP, LANIP, 42042, 53, rootq, sizeof(rootq));
	send(link, f, fl, MSG_NOSIGNAL);
	usleep(1000000);
	const unsigned d4 = hlog_count("refused: local network (family 2)") - r4;
	const unsigned d6 = hlog_count("refused: local network (family 10)") - r6;
	CHECK(d6 == 0 && d4 == 1 && g_dns_q == q0, "ipv6=off: UDP to fd12::1 and ::ffff:10.99.0.1 reached no socket of "
	      "the helper (%u IPv6 refusals), UDP to 10.99.0.1 was refused (%u), nothing reached the resolver", d6, d4);
	CHECK(um_helper_kill(H) == 0, "ipv6=off: helper killed");
	for (int64_t until = now_ms() + 3000; !g_h_exited && now_ms() < until;)
		usleep(10000);
	um_helper_stop(H);
	close(link);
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

static int sa4(struct sockaddr_in *s, const char *a)
{
	memset(s, 0, sizeof(*s));
	s->sin_family = AF_INET;
	return inet_pton(AF_INET, a, &s->sin_addr);
}

static int sa6(struct sockaddr_in6 *s, const char *a)
{
	memset(s, 0, sizeof(*s));
	s->sin6_family = AF_INET6;
	return inet_pton(AF_INET6, a, &s->sin6_addr);
}

static void test_pure(void)
{
	struct umnp p;
	umnp_default(&p);
	uint8_t f[64] = { 0 };
	put16(f + 12, 0x0800);
	f[14] = 0x45;
	put32(f + 30, 0xa9fea9fe);
	CHECK(umnp_frame_check(&p, f, 64) == UMNP_METADATA, "policy: 169.254.169.254 refused (%s)",
	      umnp_reason(umnp_frame_check(&p, f, 64)));
	put32(f + 30, 0x7f000001);
	CHECK(umnp_frame_check(&p, f, 64) == UMNP_LOOPBACK, "policy: 127.0.0.1 refused");
	put32(f + 30, 0xa9fe0001);
	CHECK(umnp_frame_check(&p, f, 64) == UMNP_LINKLOCAL, "policy: 169.254.0.1 refused");
	put32(f + 30, 0x0a000202);
	CHECK(umnp_frame_check(&p, f, 64) == UMNP_OK, "policy: the gateway 10.0.2.2 is the guest's own link");
	put32(f + 30, 0x11223344);
	CHECK(umnp_frame_check(&p, f, 64) == UMNP_OK, "policy: 17.34.51.68 allowed");
	CHECK(umnp_add_deny(&p, "17.0.0.0/8") == 0 && umnp_frame_check(&p, f, 64) == UMNP_DENY, "policy: deny=17.0.0.0/8");
	CHECK(umnp_add_deny(&p, "1.2.3.4/33") == -1 && umnp_add_deny(&p, "x") == -1, "policy: bad CIDRs refused");
	char arg[256];
	struct umnp q;
	umnp_add_deny(&p, "192.168.7.0/24");
	CHECK(!umnp_to_arg(&p, arg, sizeof(arg)) && !umnp_from_arg(&q, arg) && q.ndeny == 2 &&
	      umnp_frame_check(&q, f, 64) == UMNP_DENY, "policy: the table as the helper's argument and back (%s)", arg);
	CHECK(umnp_from_arg(&q, "nodefaultdeny=1") == -1 && umnp_from_arg(&q, "deny=1.2.3.4/40") == -1,
	      "policy: unknown keys and bad networks in the argument refused");
	put16(f + 12, 0x0806);
	CHECK(umnp_frame_check(&p, f, 64) == UMNP_OK, "policy: ARP never filtered");
	uint8_t g[80] = { 0 };
	static const uint8_t imds6[16] = { 0xfd, 0x00, 0x0e, 0xc2, [15] = 0x54 }, v6[16] = { 0x20, 0x01, 0x0d, 0xb8, [15] = 1 };
	put16(g + 12, 0x86dd);
	g[14] = 0x60;
	memcpy(g + 14 + 24, imds6, 16);
	int d1 = umnp_frame_check(&p, g, sizeof(g));
	memcpy(g + 14 + 24, v6, 16);
	CHECK(d1 == UMNP_METADATA && umnp_frame_check(&p, g, sizeof(g)) == UMNP_OK,
	      "policy: IPv6 fd00:ec2::254 refused, 2001:db8::1 allowed");
	/* multicast and broadcast never leave; the frames the NAT itself needs (DHCP, ff02::/16) still reach it */
	static const uint8_t mdns6[16] = { 0xff, 0x02, [15] = 0xfb }, site6[16] = { 0xff, 0x05, [15] = 1 };
	memcpy(g + 14 + 24, mdns6, 16);
	int m6own = umnp_frame_check(&p, g, sizeof(g)), m6 = umnp_check6(&p, mdns6);
	memcpy(g + 14 + 24, site6, 16);
	int m6site = umnp_frame_check(&p, g, sizeof(g));
	put16(f + 12, 0x0800);
	put32(f + 30, 0xe00000fb);   /* 224.0.0.251 */
	int m4 = umnp_frame_check(&p, f, 64);
	put32(f + 30, 0xffffffff);
	f[23] = 17;
	put16(f + 36, 5353);
	int b4 = umnp_frame_check(&p, f, 64);
	put16(f + 36, 67);
	int dhcp = umnp_frame_check(&p, f, 64);
	CHECK(m4 == UMNP_MULTICAST && b4 == UMNP_MULTICAST && dhcp == UMNP_OK && umnp_check4(&p, 0xf0000001) ==
	      UMNP_MULTICAST && m6own == UMNP_OK && m6 == UMNP_MULTICAST && m6site == UMNP_MULTICAST,
	      "policy: 224.0.0.251, 240.0.0.1, 255.255.255.255 (not DHCP) and ff05::1 refused (%s); DHCP broadcast and "
	      "ff02::fb pass the host's check, the helper refuses ff02::fb", umnp_reason(m4));
	/* own=: the host's own addresses, also in the IPv4-mapped form; the other IPv6 forms that carry IPv4 */
	struct umnp o;
	umnp_default(&o);
	uint8_t o6[16];
	inet_pton(AF_INET6, "2001:db8::77", o6);
	int own = umnp_add_own(&o, "198.51.100.7") == 0 && umnp_add_own(&o, "2001:db8::77") == 0 &&
	          umnp_add_own(&o, "198.51.100.7") == 0 && o.nown4 == 1 && umnp_add_own(&o, "x") == -1 &&
	          umnp_check4(&o, 0xc6336407) == UMNP_OWN && umnp_check6(&o, o6) == UMNP_OWN &&
	          umnp_check4(&o, 0xc6336408) == UMNP_OK;
	static const char *const v4in6[] = { "::10.1.2.3", "::ffff:198.51.100.7", "64:ff9b:1::a01:203",
	                                     "2002:c000:201::1" };
	static const int why[] = { UMNP_V4IN6, UMNP_OWN, UMNP_V4IN6, UMNP_V4IN6 };
	for (unsigned i = 0; i < 4; i++) {
		uint8_t a6[16];
		inet_pton(AF_INET6, v4in6[i], a6);
		if (umnp_check6(&o, a6) != why[i])
			printf("     %s -> %s\n", v4in6[i], umnp_reason(umnp_check6(&o, a6)));
		own &= umnp_check6(&o, a6) == why[i];
	}
	char oarg[UMNP_ARG_MAX];
	struct umnp o2;
	own &= !umnp_to_arg(&o, oarg, sizeof(oarg)) && !umnp_from_arg(&o2, oarg) && o2.nown4 == 1 && o2.nown6 == 1 &&
	       umnp_check6(&o2, o6) == UMNP_OWN;
	for (uint32_t i = 0; i < UMNP_MAX_OWN; i++)
		umnp_add_own4(&o2, 0x0b000000u + i);
	own &= umnp_add_own4(&o2, 0x0c000000u) == -1;
	CHECK(own, "policy: own= addresses refused (%s), IPv4-mapped too; ::/96, 64:ff9b:1::/48, 2002::/16 refused "
	      "(%s); own= in the helper's argument (%s)", umnp_reason(UMNP_OWN), umnp_reason(UMNP_V4IN6), oarg);
	/* the helper's check on socket addresses, IPv4-mapped and NAT64 forms included */
	struct sockaddr_in s4;
	struct sockaddr_in6 s6;
	int ok = 1;
	static const char *const bad6[] = { "::1", "::", "fe80::1", "::ffff:127.0.0.1", "::ffff:169.254.169.254",
	                                    "64:ff9b::a9fe:a9fe", "::ffff:17.1.2.3" };
	for (unsigned i = 0; i < sizeof(bad6) / sizeof(bad6[0]); i++)
		ok &= sa6(&s6, bad6[i]) == 1 && umnp_check_sa(&p, (struct sockaddr *)&s6, sizeof(s6)) != UMNP_OK;
	ok &= sa6(&s6, "2001:db8::1") == 1 && umnp_check_sa(&p, (struct sockaddr *)&s6, sizeof(s6)) == UMNP_OK;
	ok &= sa4(&s4, "127.1.2.3") == 1 && umnp_check_sa(&p, (struct sockaddr *)&s4, sizeof(s4)) == UMNP_LOOPBACK;
	ok &= sa4(&s4, "0.0.0.0") == 1 && umnp_check_sa(&p, (struct sockaddr *)&s4, sizeof(s4)) == UMNP_UNSPEC;
	ok &= sa4(&s4, "192.0.2.1") == 1 && umnp_check_sa(&p, (struct sockaddr *)&s4, sizeof(s4)) == UMNP_OK;
	ok &= umnp_check_sa(&p, (struct sockaddr *)&s4, 4) == UMNP_UNSPEC;   /* short */
	CHECK(ok, "policy: socket addresses (loopback, unspecified, link-local, IPv4-mapped, NAT64, a deny= network) "
	      "refused, others allowed");
	/* lan=0|1: the same addresses with both settings, as sockets (IPv4, IPv6, IPv4-mapped) and as guest frames */
	static const char *const lan[] = { "10.99.0.1", "172.16.0.1", "172.31.255.254", "192.168.1.1", "100.64.0.1",
	                                   "fd12::1", "fc00::1", "::ffff:10.99.0.1", "::ffff:192.168.1.1",
	                                   "64:ff9b::a63:1" };
	static const char *const wan[] = { "172.32.0.1", "100.128.0.1", "11.0.0.1", "192.169.0.1", "2001:db8::1",
	                                   "fe00::1", "::ffff:17.1.2.3" };
	struct umnp l0, l1;
	umnp_default(&l1);
	umnp_default(&l0);
	l0.lan = 0;
	int on = 1, off = 1;
	for (unsigned i = 0; i < sizeof(lan) / sizeof(lan[0]); i++) {
		int r0, r1;
		if (strchr(lan[i], ':')) {
			sa6(&s6, lan[i]);
			r0 = umnp_check_sa(&l0, (struct sockaddr *)&s6, sizeof(s6));
			r1 = umnp_check_sa(&l1, (struct sockaddr *)&s6, sizeof(s6));
		} else {
			sa4(&s4, lan[i]);
			r0 = umnp_check_sa(&l0, (struct sockaddr *)&s4, sizeof(s4));
			r1 = umnp_check_sa(&l1, (struct sockaddr *)&s4, sizeof(s4));
		}
		if (r0 != UMNP_LAN || r1 != UMNP_OK)
			printf("     lan: %s -> lan=0 %s, lan=1 %s\n", lan[i], umnp_reason(r0), umnp_reason(r1));
		off &= r0 == UMNP_LAN;
		on &= r1 == UMNP_OK;
	}
	for (unsigned i = 0; i < sizeof(wan) / sizeof(wan[0]); i++) {
		int r0;
		if (strchr(wan[i], ':')) {
			sa6(&s6, wan[i]);
			r0 = umnp_check_sa(&l0, (struct sockaddr *)&s6, sizeof(s6));
		} else {
			sa4(&s4, wan[i]);
			r0 = umnp_check_sa(&l0, (struct sockaddr *)&s4, sizeof(s4));
		}
		if (r0 != UMNP_OK)
			printf("     lan=0: %s -> %s\n", wan[i], umnp_reason(r0));
		off &= r0 == UMNP_OK;
	}
	CHECK(on && off, "policy: lan=1 lets 10/8, 172.16/12, 192.168/16, 100.64/10, fc00::/7 (also IPv4-mapped, NAT64) "
	      "through; lan=0 refuses them (%s) and nothing next to them", umnp_reason(UMNP_LAN));
	/* as guest frames: the guest's own net and the DNS address stay open with lan=0 */
	uint8_t h[64] = { 0 };
	put16(h + 12, 0x0800);
	h[14] = 0x45;
	put32(h + 30, 0x0a000203);
	const int own0 = umnp_frame_check(&l0, h, 64);
	put32(h + 30, 0x0a630001);
	const int f0 = umnp_frame_check(&l0, h, 64), f1 = umnp_frame_check(&l1, h, 64);
	static const uint8_t fd12[16] = { 0xfd, 0x12, [15] = 1 }, own6[16] = { 0xfd, 0, 0, 0x10, 0, 0, 0, 2, [15] = 3 };
	memset(g, 0, sizeof(g));
	put16(g + 12, 0x86dd);
	g[14] = 0x60;
	memcpy(g + 14 + 24, fd12, 16);
	const int g0 = umnp_frame_check(&l0, g, sizeof(g)), g1 = umnp_frame_check(&l1, g, sizeof(g));
	memcpy(g + 14 + 24, own6, 16);
	const int gown = umnp_frame_check(&l0, g, sizeof(g));
	CHECK(own0 == UMNP_OK && f0 == UMNP_LAN && f1 == UMNP_OK && g0 == UMNP_LAN && g1 == UMNP_OK && gown == UMNP_OK,
	      "policy: guest frames to 10.99.0.1 and fd12::1 refused with lan=0, allowed with lan=1; 10.0.2.3 and "
	      "fd00:10:0:2::3 (the guest's own link) allowed with lan=0");
	CHECK(!umnp_to_arg(&l0, arg, sizeof(arg)) && !strncmp(arg, "lan=0;", 6) && !umnp_from_arg(&q, arg) && !q.lan &&
	      !umnp_from_arg(&q, "deny=") && q.lan && umnp_from_arg(&q, "lan=2") == -1 && umnp_from_arg(&q, "lan=") == -1,
	      "policy: lan= in the helper's argument (%s); default 1; lan=2 and lan= refused", arg);
	struct umnet_cfg c;
	umnet_cfg_default(&c);
	CHECK(umnet_shm_size(&c) % 16384 == 0 && umnet_shm_size(&c) >= 2 * 256 * 2048, "layout: shm %llu bytes",
	      (unsigned long long)umnet_shm_size(&c));
}

static unsigned fake_if(const char *n) { return !strcmp(n, "eth0") ? 2 : 0; }

static void test_dns_pure(void)
{
	static const char rc[] = "# comment\nsearch example\nnameserver 127.0.0.53\n nameserver   fe80::1%eth0\n"
	                         "nameserver fe80::2%nosuch\nnameserver 2001:db8::53\nnameserver bogus\noptions edns0\n";
	struct sockaddr_storage ss[4];
	int n = natdns_parse_resolv(rc, sizeof(rc) - 1, ss, 4, fake_if);
	const struct sockaddr_in *a = (const void *)&ss[0];
	const struct sockaddr_in6 *b = (const void *)&ss[1], *c = (const void *)&ss[2];
	CHECK(n == 3 && a->sin_family == AF_INET && ntohl(a->sin_addr.s_addr) == 0x7f000035 && ntohs(a->sin_port) == 53 &&
	      b->sin6_family == AF_INET6 && b->sin6_scope_id == 2 && c->sin6_family == AF_INET6 && !c->sin6_scope_id,
	      "DNS: resolv.conf nameservers (IPv4, scoped IPv6, IPv6; an unknown scope and junk left out): %d", n);
	/* a query frame to 10.0.2.3, the reply frame back: addresses, ports and checksums */
	static uint8_t f[256], r[512];
	memcpy(MYMAC, (uint8_t[6]){ 0x52, 0x54, 0, 0x12, 0x34, 0x56 }, 6);
	memcpy(GWMAC, (uint8_t[6]){ 0x52, 0x55, 10, 0, 2, 3 }, 6);
	uint8_t q[40] = { 0x12, 0x34, 1, 0, 0, 1 };
	uint32_t fl = udp(f, GWMAC, 0x0a00020f, 0x0a000203, 4444, 53, q, sizeof(q));
	struct natdns_peer pe;
	const uint8_t *m;
	size_t ml;
	int hit = natdns_match(f, fl, &pe, &m, &ml);
	uint8_t ans[48];
	memcpy(ans, q, sizeof(q));
	ans[2] = 0x81;
	size_t rl = hit ? natdns_reply_frame(&pe, ans, sizeof(ans), r, sizeof(r)) : 0;
	uint32_t ps = 0;
	for (int i = 0; i < 8; i += 2) ps += get16(r + 26 + i);
	ps += 17 + (uint32_t)(rl - 34);
	CHECK(hit && ml == sizeof(q) && pe.guest_port == 4444 && rl == 14 + 20 + 8 + sizeof(ans) && !memcmp(r, MYMAC, 6) &&
	      !memcmp(r + 6, GWMAC, 6) && get32(r + 26) == 0x0a000203 && get32(r + 30) == 0x0a00020f &&
	      get16(r + 34) == 53 && get16(r + 36) == 4444 && csum(r + 14, 20, 0) == 0 && csum(r + 34, rl - 34, ps) == 0 &&
	      !memcmp(r + 42, ans, sizeof(ans)), "DNS: query to 10.0.2.3 recognised, reply frame correct (%zu bytes)", rl);
	put16(f + 36, 54);
	CHECK(!natdns_match(f, fl, &pe, &m, &ml), "DNS: UDP to another port of 10.0.2.3 is not taken");
	fl = udp(f, GWMAC, 0x0a00020f, 0x08080808, 4444, 53, q, sizeof(q));
	CHECK(!natdns_match(f, fl, &pe, &m, &ml), "DNS: a query to another server is not taken (it goes through the NAT)");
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
	const char *pcap = NULL, *helper = NULL, *dir = NULL;
	for (int i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "-p") && i + 1 < argc) pcap = argv[++i];
		else if (!strcmp(argv[i], "-H") && i + 1 < argc) helper = argv[++i];
		else if (!strcmp(argv[i], "-d") && i + 1 < argc) dir = argv[++i];
	}
	setvbuf(stdout, NULL, _IOLBF, 0);
	if (!helper || !dir) {
		printf("usage: test-net -H HELPER -d DIR [-p out.pcap]\n");
		return 2;
	}
	/* first, while single-threaded: the test's own network */
	const int own = own_network() == 0;
	test_pure();
	test_host_addrs(dir, own);
	test_dns_pure();
	test_csum();
	test_audit_detects_listener();
	const int servers = own && start_servers() == 0;
	if (!servers)
		printf("SKIP the server checks: no own network namespace here (run with --security-opt seccomp=unconfined)\n");
	char resolv[1024];
	snprintf(resolv, sizeof(resolv), "%s/resolv.conf", dir);
	FILE *rf0 = fopen(resolv, "w");
	if (rf0) {
		fprintf(rf0, "# test-net: the test's own DNS server\nnameserver 127.0.0.1\n");
		fclose(rf0);
	}
	/* the table of both checks: the test's "own address" 192.0.2.2 (the host fills own= in from its interfaces) */
	struct umnp tpol;
	umnp_default(&tpol);
	umnp_add_own4(&tpol, OWNIP);
	char tpol_arg[UMNP_ARG_MAX];
	if (umnp_to_arg(&tpol, tpol_arg, sizeof(tpol_arg)))
		return 1;
	const int link = spawn_helper(helper, resolv, tpol_arg, "ipv6=on");
	CHECK(link >= 0, "helper %s spawned (pid %d)", helper, H ? (int)um_helper_pid(H) : -1);
	if (link < 0)
		return 1;
	if (um_helper_isolated(H)) {
		char p[64];
		struct stat a, b;
		snprintf(p, sizeof(p), "/proc/%d/ns/net", (int)um_helper_pid(H));
		CHECK(!stat(p, &a) && !stat("/proc/self/ns/net", &b) && a.st_ino == b.st_ino,
		      "helper: the host's (here: the test's) network namespace, its own user namespace");
	}
	struct umnet_cfg cfg;
	umnet_cfg_default(&cfg);
	cfg.rx_slots = 8;   /* small: frames wait on the link while the ring is full */
	cfg.pcap_path = pcap;
	cfg.verbose = 1;
	cfg.peer_name = "test helper";
	cfg.pol = tpol;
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
	                         .read_pa = fake_read_pa, .raise_irq = irq };
	int r = umnet_create(&env, &cfg, link, &D);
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
	/* a segment in memory outside RAM that env.read_pa serves (the fast mode's heap file): the frame goes out */
	ia.seq = 30;
	el = echo_req(f, 0x0a000202, ia.id, ia.seq);
	const uint32_t last = el / 2;   /* tx_sg's second piece starts here */
	memcpy(FAKEW + 100, f + last, el - last);
	tx_sg(f, el, 2, FAKEW_PA + 100);
	n = rx_match(rf, 2000, is_echo_reply, &ia);
	CHECK(n != 0 && g_fake_reads >= 1, "TX SG: a segment outside RAM read through env.read_pa (%u reads) -> reply",
	      g_fake_reads);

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
	CHECK(got == 20 && st.rx_held > 0, "RX backlog: 20/20 replies through an 8-slot ring (%llu held on the link)",
	      (unsigned long long)st.rx_held);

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
	tx(f, udp(f, GWMAC, MYIP, 0x7f000001, 40001, 53, "x", 1));
	usleep(100000);
	umnet_get_stats(D, &st);
	CHECK(st.tx_denied == denied0 + 3, "policy: a frame to 127.0.0.1 dropped before libslirp");

	if (servers) {
		/* DNS: 10.0.2.3 -> the helper -> the test's resolver on 127.0.0.1 (which the guest itself may not reach) */
		struct dns_arg da = { 0x5151, 33333 };
		uint64_t c0 = (umnet_get_stats(D, &st), st.tx_csum);
		const unsigned q0 = g_dns_q;
		uint32_t ql = dns_query(f, "test.example", da.id, da.port);
		make_partial4(f);   /* checksum offload: the host completes it, else the query is dropped */
		tx_flags(f, ql, UMNET_DESC_CSUM);
		n = rx_match(rf, 5000, is_dns_reply, &da);
		unsigned an = 0;
		uint32_t aip = n ? dns_first_a(rf, n, &an) : 0;
		umnet_get_stats(D, &st);
		CHECK(n && aip == 0xc0000201 && st.tx_csum == c0 + 1 && g_dns_q == q0 + 1 && get16(rf + 42) == 0x5151,
		      "DNS via 10.0.2.3 (checksum offload) answered by the resolver on 127.0.0.1: test.example -> %s "
		      "(%u answers, the guest's id kept)", ipstr(aip, a1), an);
		da.id = 0x5252;
		tx(f, dns_query(f, "other.example", da.id, da.port));
		n = rx_match(rf, 5000, is_dns_reply, &da);
		CHECK(n && (rf[45] & 15) == 3, "DNS: other.example -> NXDOMAIN (rcode %u)", n ? rf[45] & 15u : 99u);

		/* a silent resolver: 65 queries (one more than the helper keeps in flight) go unanswered; once the helper
		   has given up on them (4 tries of 1.5 s), every slot is free again and the next query is answered */
		g_dns_mute = 1;
		for (uint16_t k = 0; k < 65; k++)
			tx(f, dns_query(f, "test.example", (uint16_t)(0x6000 + k), (uint16_t)(34000 + k)));
		usleep(6800000);
		while (rx_raw(rf, 100))
			;
		g_dns_mute = 0;
		da.id = 0x5353;
		tx(f, dns_query(f, "test.example", da.id, da.port));
		n = rx_match(rf, 5000, is_dns_reply, &da);
		aip = n ? dns_first_a(rf, n, &an) : 0;
		CHECK(n && aip == 0xc0000201, "DNS: after 65 unanswered queries to a silent resolver the next one is "
		      "answered (%s)", ipstr(aip, a1));

		/* UDP through the NAT (libslirp's own UDP socket, no explicit bind) */
		tx(f, udp(f, GWMAC, MYIP, 0xc0000201, 43000, 7, "xnu-um udp", 10));
		int64_t uend = now_ms() + 3000;
		uint32_t un = 0;
		while (now_ms() < uend) {
			un = rx_raw(rf, 500);
			if (un >= 52 && get16(rf + 12) == 0x0800 && rf[23] == 17 && get32(rf + 26) == 0xc0000201 &&
			    get16(rf + 34) == 7 && get16(rf + 36) == 43000)
				break;
			un = 0;
		}
		CHECK(un && !memcmp(rf + 42, "xnu-um udp", 10), "UDP via NAT: echo from 192.0.2.1:7");

		/* TCP through the NAT to the test's HTTP server */
		char resp[4096];
		int rl = http_head(0xc0000201, 8080, "test.example", resp, sizeof(resp));
		char *eol = rl > 0 ? strpbrk(resp, "\r\n") : NULL;
		if (eol) *eol = 0;
		CHECK(rl > 0 && !strncmp(resp, "HTTP/1.0 200", 12) && g_http_conns >= 1,
		      "TCP via NAT: HEAD http://192.0.2.1:8080/ -> \"%s\"", rl > 0 ? resp : "");

		/* 20 connections at once: 20 SYNs, 20 SYN-ACKs (libslirp answers once its own connect succeeded) */
		const unsigned h0 = g_http_conns;
		for (uint16_t k = 0; k < 20; k++)
			tx(f, syn_frame(f, 0xc0000201, 8080, (uint16_t)(41000 + k)));
		uint32_t seen = 0;
		int64_t end = now_ms() + 5000;
		while (__builtin_popcount(seen) < 20 && now_ms() < end) {
			uint32_t k = rx_raw(rf, 500);
			if (k >= 54 && get16(rf + 12) == 0x0800 && rf[23] == 6 && get16(rf + 34) == 8080 &&
			    get16(rf + 36) >= 41000 && get16(rf + 36) < 41020 && (rf[47] & 0x12) == 0x12)
				seen |= 1u << (get16(rf + 36) - 41000);
		}
		for (uint16_t k = 0; k < 20; k++) {   /* reset them all */
			struct tcp_arg a = { 0xc0000201, 8080, (uint16_t)(41000 + k) };
			tx(f, tcp_seg(f, &a, 0x5001, 0, 0x04, NULL, 0, 0));
		}
		usleep(300000);
		CHECK(__builtin_popcount(seen) == 20 && g_http_conns - h0 == 20, "TCP: 20 parallel connections (%d SYN-ACKs, "
		      "%u accepted by the server)", __builtin_popcount(seen), g_http_conns - h0);

		/* the guard in the helper: frames written onto the link directly (the host's check never sees them) to the
		   host's loopback, to the metadata service and to the test's resolver on 127.0.0.1; and, through the ring,
		   to 10.0.2.2, which libslirp maps to the host unless disable_host_loopback */
		const unsigned r0 = hlog_count("refused: loopback"), m0 = hlog_count("refused: metadata service");
		const unsigned dq0 = g_dns_q;
		uint32_t fl = syn_frame(f, 0x7f000001, 8081, 42001);
		CHECK(send(link, f, fl, MSG_NOSIGNAL) == (ssize_t)fl, "guard: SYN to 127.0.0.1:8081 written onto the link");
		fl = syn_frame(f, 0xa9fea9fe, 80, 42002);
		send(link, f, fl, MSG_NOSIGNAL);
		static const uint8_t rootq[17] = { 0x12, 0x34, 1, 0, 0, 1, [12] = 0, 0, 1, 0, 1 };   /* ". A" */
		fl = udp(f, GWMAC, MYIP, 0x7f000001, 42003, 53, rootq, sizeof(rootq));
		send(link, f, fl, MSG_NOSIGNAL);
		tx(f, syn_frame(f, 0x0a000202, 8081, 42004));
		usleep(1500000);
		const unsigned r1 = hlog_count("refused: loopback"), m1 = hlog_count("refused: metadata service");
		CHECK(g_forbidden_conns == 0 && g_dns_q == dq0 && r1 >= r0 + 2 && m1 >= m0 + 1,
		      "guard: nothing reached 127.0.0.1:8081 (%u) or the resolver (%u), the helper refused %u loopback and %u "
		      "metadata address(es)", g_forbidden_conns, g_dns_q - dq0, r1 - r0, m1 - m0);

		/* mDNS to 224.0.0.251 and ff02::fb written onto the link directly: the helper sends neither; through the
		   ring the host drops the IPv4 one (ff02::/16 is the guest's own link for the host's check) */
		static const uint8_t mc4mac[6] = { 0x01, 0x00, 0x5e, 0, 0, 0xfb }, mc6mac[6] = { 0x33, 0x33, 0, 0, 0, 0xfb };
		static const uint8_t mdns6[16] = { 0xff, 0x02, [15] = 0xfb };
		const unsigned mc0 = hlog_count("refused: multicast or broadcast");
		fl = udp(f, mc4mac, MYIP, 0xe00000fb, 5353, 5353, rootq, sizeof(rootq));
		send(link, f, fl, MSG_NOSIGNAL);
		fl = udp6(f, mc6mac, MYIP6, mdns6, 5353, 5353, rootq, sizeof(rootq));
		send(link, f, fl, MSG_NOSIGNAL);
		umnet_get_stats(D, &st);
		const uint64_t dn0 = st.tx_denied;
		tx(f, udp(f, mc4mac, MYIP, 0xe00000fb, 5353, 5353, rootq, sizeof(rootq)));
		usleep(1000000);
		umnet_get_stats(D, &st);
		const unsigned mc1 = hlog_count("refused: multicast or broadcast");
		CHECK(mc1 >= mc0 + 2 && st.tx_denied == dn0 + 1, "guard: mDNS to 224.0.0.251 and ff02::fb refused in the "
		      "helper (%u), the IPv4 one through the ring dropped by the host", mc1 - mc0);

		/* the host's own address (own= 192.0.2.2, a listener there): through the ring the host drops the SYN, written
		   onto the link the helper refuses the connect; nothing is accepted */
		const unsigned ow0 = hlog_count("refused: the host's own address");
		umnet_get_stats(D, &st);
		const uint64_t dn1 = st.tx_denied;
		tx(f, syn_frame(f, OWNIP, 8080, 42010));
		fl = syn_frame(f, OWNIP, 8080, 42011);
		send(link, f, fl, MSG_NOSIGNAL);
		usleep(1000000);
		umnet_get_stats(D, &st);
		const unsigned ow1 = hlog_count("refused: the host's own address");
		CHECK(g_own_conns == 0 && st.tx_denied == dn1 + 1 && ow1 >= ow0 + 1, "own=: SYN to 192.0.2.2:8080 dropped by "
		      "the host through the ring and refused by the helper on the link (%u), nothing accepted (%u)",
		      ow1 - ow0, g_own_conns);

		/* lan=1 (the default): 10.99.0.1:8080, in a local network, is reached like any other address */
		const unsigned lc0 = g_lan_conns;
		struct tcp_arg la = { LANIP, 8080, 42020 };
		tx(f, syn_frame(f, LANIP, 8080, la.lport));
		n = rx_match(rf, 3000, is_tcp_from, &la);
		const int lsyn = n && (rf[47] & 0x12) == 0x12;
		tx(f, tcp_seg(f, &la, 0x5001, 0, 0x04, NULL, 0, 0));
		usleep(300000);
		CHECK(lsyn && g_lan_conns == lc0 + 1, "lan=1: SYN to 10.99.0.1:8080 answered, %u connection accepted",
		      g_lan_conns - lc0);
	}

	test_hostile_sizes();

	/* the helper's own socket audit ran under its sandbox */
	CHECK(hlog_count("socket audit (start)") == 1 && hlog_count("POLICY VIOLATION") == 0 &&
	      hlog_count("sandbox locked") == 1, "helper: sandbox locked, its socket audit ran and found no listener");

	/* the helper ends: link down (one IRQ_LINK), the device goes on and drops what the guest sends */
	umnet_get_stats(D, &st);
	const uint64_t txd1 = st.tx_dropped;
	__atomic_fetch_and(&S->irq_status, ~UMNET_IRQ_LINK, __ATOMIC_SEQ_CST);
	S->irq_mask |= UMNET_IRQ_LINK;
	CHECK(um_helper_kill(H) == 0, "helper killed");
	int64_t until = now_ms() + 3000;
	while ((!g_h_exited || S->link_status) && now_ms() < until)
		usleep(10000);
	tx(f, echo_req(f, 0x0a000202, 0x7777, 1));
	usleep(200000);
	umnet_get_stats(D, &st);
	CHECK(g_h_exited && S->link_status == 0 && (S->irq_status & UMNET_IRQ_LINK) && !st.link_up &&
	      st.tx_dropped == txd1 + 1, "helper gone: link down, IRQ_LINK raised, later TX dropped, the device goes on");
	um_helper_stop(H);
	if (servers)
		test_lan0(helper, dir);
	if (servers)
		test_ipv6_off(helper, dir);

	umnet_get_stats(D, &st);
	printf("     stats: tx %llu (dropped %llu, denied %llu), rx %llu (dropped %llu, held %llu), irqs %u\n",
	       (unsigned long long)st.tx_frames, (unsigned long long)st.tx_dropped, (unsigned long long)st.tx_denied,
	       (unsigned long long)st.rx_frames, (unsigned long long)st.rx_dropped, (unsigned long long)st.rx_held, g_irqs);
	umnet_destroy(D);
	close(link);
	printf("DONE pass=%d fail=%d skip=%d\n", g_pass, g_fail, g_skip);
	return g_fail ? 1 : 0;
}

