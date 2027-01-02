/*
 * xnu-um host network backend core: net0 rings <-> libslirp, on one thread ("xnu-um-net") that owns the slirp
 * instance (libslirp is not thread-safe). See umnet.h for the network and the security policy.
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#define _GNU_SOURCE
#include "umnet.h"
#include <um/dev_net.h>
#include <arpa/inet.h>
#include <dirent.h>
#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <time.h>
#include <unistd.h>

#define BACKLOG 256u
#define MAX_TIMERS 8u

struct umnet_timer {
	int used, armed, opaque_kind;
	umsl_timer_cb cb;
	void *cb_opaque;
	umsl_timer_id id;
	int64_t expire_ms;
};

struct umnet_dev {
	struct umnet_env env;
	struct umnet_cfg cfg;
	const struct umsl_api *api;
	struct umnet_shm *shm;
	struct umnet_desc *txd, *rxd;
	uint32_t *fill;                    /* fill ring: RX buffer ids lent by the guest */
	uint8_t *txb, *rxb;
	/* the ring sizes and the offered features as set up here: the copies in shared memory are the guest's to
	   change, so the host never reads them back (a bigger nslots would index past the descriptor arrays) */
	uint32_t txn, rxn;                 /* TX / RX descriptor slots (powers of two) */
	uint32_t nbufs;                    /* RX pool size (fill ring slots) */
	uint32_t features;                 /* UMNET_F_* offered to the guest */
	Slirp *slirp;
	int efd;
	pthread_t thr;
	int thr_started;
	volatile int stop;
	struct pollfd *pfd;
	unsigned npfd, pfdcap;
	struct umnet_timer timers[MAX_TIMERS];
	/* RX backlog (frames slirp produced while the RX ring was full) */
	struct { uint8_t *buf; uint32_t len; } bl[BACKLOG];
	unsigned bl_head, bl_n;
	FILE *pcap;
	uint64_t tx_denied, rx_backlogged, tx_csum;
	int ipv6;
	/* prof=1: latency histograms (log2 microsecond buckets) + rates, logged every 5 s while there is traffic */
	struct {
		_Atomic uint64_t irq_t0;          /* first IRQ raise not yet answered by a guest RX doorbell */
		_Atomic uint64_t h_irq_drain[24]; /* IRQ raised -> guest rang the RX doorbell after draining (vCPU thread) */
		uint64_t h_rx_tx[24];             /* first RX frame since the last TX -> next TX frame (guest turnaround) */
		uint64_t first_rx_ns;
		uint64_t rx_fr, rx_by, tx_fr, tx_by, irqs, bl, polls, wake_ev;
		_Atomic uint64_t notif_rx, notif_tx;
		int64_t next_ms;
	} pf;
	uint32_t mtu, max_frame;           /* the link: shm->mtu / max_frame (v2.1: up to 65520 / 65534) */
	uint8_t txframe[UMNET_MAX_FRAME_MAX];   /* TX copy-out buffer (net thread only) */
};

/* ---------------- helpers ---------------- */

static void dlog(struct umnet_dev *d, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void dlog(struct umnet_dev *d, const char *fmt, ...)
{
	char b[512];
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(b, sizeof(b), fmt, ap);
	va_end(ap);
	if (d->env.log)
		d->env.log(d->env.ctx, b);
	else
		fprintf(stderr, "net0: %s\n", b);
}

static int64_t mono_ns(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (int64_t)ts.tv_sec * 1000000000ll + ts.tv_nsec;
}

static uint32_t pow2_slots(uint32_t n)
{
	if (!n)
		n = 256;
	if (n < 8)
		n = 8;
	if (n > 4096)
		n = 4096;
	uint32_t p = 8;
	while (p < n)
		p <<= 1;
	return p;
}

static uint64_t rup(uint64_t v, uint64_t a) { return (v + a - 1) & ~(a - 1); }

struct layout { uint32_t txn, rxn, nbufs, txd, rxd, fill, txb, rxb; uint64_t total; };

static uint32_t cfg_mtu(const struct umnet_cfg *cfg)
{
	return cfg->mtu ? cfg->mtu : UMNET_MTU_DEFAULT;
}

static void compute_layout(const struct umnet_cfg *cfg, struct layout *l)
{
	l->txn = pow2_slots(cfg->tx_slots);
	/* a large-MTU frame takes up to 33 descs and buffers: 1024 descs keep ~2 MiB in flight */
	l->rxn = pow2_slots(cfg->rx_slots ? cfg->rx_slots : (cfg_mtu(cfg) > 1500 ? 1024 : 256));
	uint64_t off = rup(sizeof(struct umnet_shm), 64);
	l->txd = (uint32_t)off;
	off = rup(off + (uint64_t)l->txn * sizeof(struct umnet_desc), 64);
	l->rxd = (uint32_t)off;
	/* RX pool: twice the rx descs (the guest's stack may hold buffers for a while), at most 8192 */
	l->nbufs = cfg->rx_bufs ? pow2_slots(cfg->rx_bufs) : (l->rxn <= 2048 ? 2 * l->rxn : 4096);
	if (l->nbufs < l->rxn)
		l->nbufs = l->rxn;
	off = rup(off + (uint64_t)l->rxn * sizeof(struct umnet_desc), 64);
	l->fill = (uint32_t)off;
	off = rup(off + (uint64_t)l->nbufs * sizeof(uint32_t), 16384);
	l->txb = (uint32_t)off;
	off += (uint64_t)l->txn * UMNET_SLOT_SIZE;
	l->rxb = (uint32_t)off;
	off += (uint64_t)l->nbufs * UMNET_SLOT_SIZE;
	l->total = rup(off, 16384);
}

uint64_t umnet_shm_size(const struct umnet_cfg *cfg)
{
	struct layout l;
	compute_layout(cfg, &l);
	return l.total;
}

void umnet_cfg_default(struct umnet_cfg *cfg)
{
	memset(cfg, 0, sizeof(*cfg));
}

int umnet_cfg_add_deny(struct umnet_cfg *cfg, const char *cidr)
{
	char b[64];
	unsigned bits = 32;
	snprintf(b, sizeof(b), "%s", cidr);
	char *sl = strchr(b, '/');
	if (sl) {
		*sl = 0;
		char *e;
		unsigned long v = strtoul(sl + 1, &e, 10);
		if (*e || v > 32)
			return -1;
		bits = (unsigned)v;
	}
	struct in_addr a;
	if (inet_pton(AF_INET, b, &a) != 1 || cfg->ndeny >= UMNET_MAX_DENY)
		return -1;
	uint32_t mask = bits ? ~0u << (32 - bits) : 0;
	cfg->deny_mask[cfg->ndeny] = mask;
	cfg->deny_net[cfg->ndeny] = ntohl(a.s_addr) & mask;
	cfg->ndeny++;
	return 0;
}

int umnet_frame_denied(const struct umnet_cfg *cfg, const uint8_t *f, uint32_t len)
{
	if (len < 14 + 20)
		return 0;
	uint16_t et = (uint16_t)(f[12] << 8 | f[13]);
	if (et != 0x0800 && et != 0x86dd)
		return 0;
	const uint8_t *ip = f + 14;
	if (et == 0x86dd) {
		static const uint8_t imds6[16] = { 0xfd, 0x00, 0x0e, 0xc2, [15] = 0x54 };   /* fd00:ec2::254 */
		return len >= 14 + 40 && (ip[0] >> 4) == 6 && !cfg->no_default_deny && !memcmp(ip + 24, imds6, 16);
	}
	if ((ip[0] >> 4) != 4)
		return 0;
	uint32_t dst = (uint32_t)ip[16] << 24 | (uint32_t)ip[17] << 16 | (uint32_t)ip[18] << 8 | ip[19];
	if (!cfg->no_default_deny && (dst & 0xffff0000u) == 0xa9fe0000u)   /* 169.254.0.0/16 */
		return 1;
	for (uint32_t i = 0; i < cfg->ndeny; i++)
		if ((dst & cfg->deny_mask[i]) == cfg->deny_net[i])
			return 1;
	return 0;
}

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

/* ---------------- policy self-check ---------------- */

int umnet_socket_audit(struct umnet_audit *a, char *report, size_t len)
{
	memset(a, 0, sizeof(*a));
	if (report && len)
		report[0] = 0;
	size_t used = 0;
	unsigned long inos[512];
	unsigned ni = 0;
	DIR *dd = opendir("/proc/self/fd");
	struct dirent *de;
	while (dd && (de = readdir(dd))) {
		char p[300], t[64];
		snprintf(p, sizeof(p), "/proc/self/fd/%s", de->d_name);
		ssize_t l = readlink(p, t, sizeof(t) - 1);
		unsigned long ino;
		if (l > 0) {
			t[l] = 0;
			if (sscanf(t, "socket:[%lu]", &ino) == 1 && ni < 512)
				inos[ni++] = ino;
		}
	}
	if (dd)
		closedir(dd);
	a->sockets = ni;
	static const char *tabs[] = { "/proc/net/tcp", "/proc/net/tcp6", "/proc/net/udp", "/proc/net/udp6" };
	for (unsigned t = 0; t < sizeof(tabs) / sizeof(tabs[0]); t++) {
		FILE *f = fopen(tabs[t], "r");
		if (!f)
			continue;
		char line[512];
		int is_tcp = t < 2;
		if (!fgets(line, sizeof(line), f)) {
			fclose(f);
			continue;
		}
		while (fgets(line, sizeof(line), f)) {
			char la[64], ra[64];
			unsigned st, port = 0;
			unsigned long ino = 0;
			if (sscanf(line, "%*d: %63s %63s %x %*s %*s %*s %*d %*d %lu", la, ra, &st, &ino) != 4)
				continue;
			int mine = 0;
			for (unsigned i = 0; i < ni && !mine; i++)
				mine = inos[i] == ino;
			if (!mine)
				continue;
			char *c = strrchr(la, ':');
			if (c)
				sscanf(c + 1, "%x", &port);
			int bad = 0;
			if (is_tcp) {
				a->tcp++;
				if (st == 0x0a) { a->tcp_listen++; bad = 1; }
			} else {
				a->udp++;
				if (port && port < 32768) bad = 1;
			}
			a->violations += (unsigned)bad;
			if (report && used + 1 < len) {
				int n = snprintf(report + used, len - used, "%s%s local %s remote %s state %02x%s\n",
				                 bad ? "VIOLATION " : "", tabs[t] + 10, la, ra, st, is_tcp && st == 0x0a ? " (LISTEN)" : "");
				if (n > 0)
					used += (size_t)n < len - used ? (size_t)n : len - used - 1;
			}
		}
		fclose(f);
	}
	return (int)a->violations;
}

static void audit_log(struct umnet_dev *d, const char *when)
{
	struct umnet_audit a;
	char rep[2048];
	int v = umnet_socket_audit(&a, rep, sizeof(rep));
	if (v) {
		dlog(d, "POLICY VIOLATION (%s): %u host socket(s) listening or explicitly bound:", when, a.violations);
		char *save = NULL;
		for (char *l = strtok_r(rep, "\n", &save); l; l = strtok_r(NULL, "\n", &save))
			dlog(d, "  %s", l);
	} else if (d->cfg.verbose) {
		dlog(d, "socket audit (%s): %u sockets, %u TCP (0 listening), %u UDP (ephemeral only)", when, a.sockets, a.tcp,
		     a.udp);
	}
}

/* ---------------- pcap ---------------- */

static void pcap_open(struct umnet_dev *d)
{
	if (!d->cfg.pcap_path)
		return;
	d->pcap = fopen(d->cfg.pcap_path, "wb");
	if (!d->pcap) {
		dlog(d, "pcap %s: %s", d->cfg.pcap_path, strerror(errno));
		return;
	}
	struct { uint32_t magic; uint16_t maj, min; int32_t zone; uint32_t sigfigs, snaplen, linktype; } h =
		{ 0xa1b2c3d4u, 2, 4, 0, 0, 65535, 1 };
	fwrite(&h, sizeof(h), 1, d->pcap);
	fflush(d->pcap);
}

static void pcap_frame(struct umnet_dev *d, const void *p, uint32_t len)
{
	if (!d->pcap)
		return;
	struct timespec ts;
	clock_gettime(CLOCK_REALTIME, &ts);
	struct { uint32_t sec, usec, incl, orig; } r = { (uint32_t)ts.tv_sec, (uint32_t)(ts.tv_nsec / 1000), len, len };
	fwrite(&r, sizeof(r), 1, d->pcap);
	fwrite(p, 1, len, d->pcap);
	fflush(d->pcap);
}

/* ---------------- interrupts ---------------- */

static uint64_t now_ns(void) { return (uint64_t)mono_ns(); }
static unsigned lg_us(uint64_t ns) { uint64_t us = ns / 1000; unsigned b = 0; while (us && b < 23) { us >>= 1; b++; } return b; }
static void prof_log(struct umnet_dev *d, int64_t now_ms);

static void set_irq(struct umnet_dev *d, uint32_t bits)
{
	uint32_t old = __atomic_fetch_or(&d->shm->irq_status, bits, __ATOMIC_SEQ_CST);
	uint32_t mask = __atomic_load_n(&d->shm->irq_mask, __ATOMIC_ACQUIRE);
	if ((bits & ~old & mask) && d->env.raise_irq) {
		if (d->cfg.prof) {
			uint64_t z = 0;
			atomic_compare_exchange_strong(&d->pf.irq_t0, &z, now_ns());
			d->pf.irqs++;
		}
		d->env.raise_irq(d->env.ctx);
	}
}

/* ---------------- RX (host -> guest) ---------------- */

/* 1 delivered, 0 no rx descs or not enough lent buffers (the caller backlogs), -1 dropped (too long for the guest, or the
   guest lent a bad id). A frame longer than a slot takes k descs and k buffers (UMNET_F_RX_MRG, acked). */
static int rx_put(struct umnet_dev *d, const uint8_t *p, uint32_t len)
{
	struct umnet_ring *r = &d->shm->rx, *f = &d->shm->fill;
	const uint32_t rxn = d->rxn;
	uint32_t gf = __atomic_load_n(&d->shm->guest_features, __ATOMIC_ACQUIRE) & d->features;
	uint32_t k = 1;
	if (len > UMNET_SLOT_SIZE) {
		if (!(gf & UMNET_F_RX_MRG) || len > d->max_frame) {
			d->shm->rx_dropped++;
			return -1;
		}
		k = (len + UMNET_SLOT_SIZE - 1) / UMNET_SLOT_SIZE;
		if (k > rxn || k > d->nbufs) {   /* could never fit: drop instead of backlogging forever */
			d->shm->rx_dropped++;
			return -1;
		}
	}
	uint32_t prod = r->prod;   /* only this thread writes rx.prod and fill.cons */
	uint32_t cons = __atomic_load_n(&r->cons, __ATOMIC_ACQUIRE);
	if (prod - cons > rxn || rxn - (prod - cons) < k)
		return 0;
	uint32_t fc = f->cons;
	uint32_t fp = __atomic_load_n(&f->prod, __ATOMIC_ACQUIRE);
	if (fp - fc > d->nbufs) {   /* guest corrupted its counter: take what it says is there, but stay in range */
		dlog(d, "fill ring: prod %u cons %u > %u buffers, resetting", fp, fc, d->nbufs);
		f->cons = fp;
		return 0;
	}
	if (fp - fc < k)
		return 0;
	uint32_t ids[UMNET_MAX_FRAME_MAX / UMNET_SLOT_SIZE + 1];
	int bad = 0;
	for (uint32_t i = 0; i < k; i++) {
		ids[i] = __atomic_load_n(&d->fill[(fc + i) & (d->nbufs - 1)], __ATOMIC_RELAXED);   /* read once */
		bad |= ids[i] >= d->nbufs;
	}
	__atomic_store_n(&f->cons, fc + k, __ATOMIC_RELEASE);
	if (bad) {
		/* hand the good ids back as empty descs (the guest drops them and lends them again); never touch a bad one */
		for (uint32_t i = 0; i < k; i++) {
			if (ids[i] >= d->nbufs)
				continue;
			uint32_t s = prod++ & (rxn - 1);
			d->rxd[s] = (struct umnet_desc){ .len = 0, .buf = ids[i] };
		}
		__atomic_store_n(&r->prod, prod, __ATOMIC_RELEASE);
		d->shm->rx_dropped++;
		return -1;
	}
	uint16_t first = (gf & UMNET_F_CSUM) ? UMNET_DESC_DATA_VALID : 0;   /* slirp's own frames: checksums are right */
	for (uint32_t i = 0, off = 0; i < k; i++) {
		uint32_t n = len - off < UMNET_SLOT_SIZE ? len - off : UMNET_SLOT_SIZE;
		memcpy(d->rxb + (uint64_t)ids[i] * UMNET_SLOT_SIZE, p + off, n);
		uint32_t s = (prod + i) & (rxn - 1);
		d->rxd[s].len = n;
		d->rxd[s].flags = (uint16_t)((i ? 0 : first) | (i + 1 < k ? UMNET_DESC_MORE : 0));
		d->rxd[s].nseg = (uint16_t)(i ? 0 : k);
		d->rxd[s].buf = ids[i];
		d->rxd[s]._reserved = 0;
		off += n;
	}
	if (d->cfg.prof) {   /* host timestamp in the last 8 bytes of a one-buffer frame that leaves room: guest latency */
		uint64_t t = now_ns();
		if (k == 1 && len <= UMNET_SLOT_SIZE - 8)
			memcpy(d->rxb + (uint64_t)ids[0] * UMNET_SLOT_SIZE + UMNET_SLOT_SIZE - 8, &t, 8);
		if (!d->pf.first_rx_ns)
			d->pf.first_rx_ns = t;
		d->pf.rx_fr++;
		d->pf.rx_by += len;
	}
	__atomic_store_n(&r->prod, prod + k, __ATOMIC_RELEASE);   /* the whole frame at once */
	d->shm->rx_frames++;
	return 1;
}

static void rx_flush_backlog(struct umnet_dev *d)
{
	int any = 0;
	while (d->bl_n) {
		unsigned i = d->bl_head;
		if (!__atomic_load_n(&d->shm->enable, __ATOMIC_ACQUIRE)) {
			d->shm->rx_dropped++;
		} else {
			int r = rx_put(d, d->bl[i].buf, d->bl[i].len);
			if (r == 0)
				break;
			if (r > 0)
				any = 1;
		}
		free(d->bl[i].buf);
		d->bl[i].buf = NULL;
		d->bl_head = (i + 1) % BACKLOG;
		d->bl_n--;
	}
	if (!d->bl_n && d->shm->rx_need_fill)
		__atomic_store_n(&d->shm->rx_need_fill, 0u, __ATOMIC_RELEASE);
	if (any)
		set_irq(d, UMNET_IRQ_RX);
}

static slirp_ssize_t cb_send_packet(const void *buf, size_t len, void *opaque)
{
	struct umnet_dev *d = opaque;
	if (len < UMNET_MIN_FRAME || len > d->max_frame) {
		d->shm->rx_dropped++;
		return (slirp_ssize_t)len;
	}
	pcap_frame(d, buf, (uint32_t)len);
	if (!__atomic_load_n(&d->shm->enable, __ATOMIC_ACQUIRE)) {
		d->shm->rx_dropped++;
		return (slirp_ssize_t)len;
	}
	if (!d->bl_n) {
		int r = rx_put(d, buf, (uint32_t)len);
		if (r > 0)
			set_irq(d, UMNET_IRQ_RX);
		if (r != 0)
			return (slirp_ssize_t)len;
	}
	if (d->bl_n == BACKLOG) {
		d->shm->rx_dropped++;   /* TCP retransmits; DHCP/DNS retry */
		return (slirp_ssize_t)len;
	}
	unsigned i = (d->bl_head + d->bl_n) % BACKLOG;
	d->bl[i].buf = malloc(len);
	if (!d->bl[i].buf) {
		d->shm->rx_dropped++;
		return (slirp_ssize_t)len;
	}
	memcpy(d->bl[i].buf, buf, len);
	d->bl[i].len = (uint32_t)len;
	d->bl_n++;
	d->rx_backlogged++;
	d->pf.bl++;
	__atomic_store_n(&d->shm->rx_need_fill, 1u, __ATOMIC_SEQ_CST);   /* the guest notifies after it lends / drains */
	set_irq(d, UMNET_IRQ_RX);   /* make sure the guest drains */
	return (slirp_ssize_t)len;
}

/* ---------------- TX (guest -> host) ---------------- */

/* UMNET_DESC_SG: copy the frame from guest RAM into frame; 0 if the descriptor is malformed */
static int tx_gather(struct umnet_dev *d, uint32_t s, uint32_t nseg, uint32_t len, uint8_t *frame)
{
	if (!d->env.ram || nseg == 0 || nseg > UMNET_MAX_SEGS)
		return 0;
	const struct umnet_seg *sg = (const struct umnet_seg *)(void *)(d->txb + (uint64_t)s * UMNET_SLOT_SIZE);
	uint32_t off = 0;
	for (uint32_t i = 0; i < nseg; i++) {
		struct umnet_seg g;
		memcpy(&g, &sg[i], sizeof(g));   /* read once */
		if (g.len == 0 || g.len > len - off || g.pa < d->env.ram_pa || g.pa - d->env.ram_pa > d->env.ram_size ||
		    g.len > d->env.ram_size - (g.pa - d->env.ram_pa))
			return 0;
		memcpy(frame + off, (const uint8_t *)d->env.ram + (g.pa - d->env.ram_pa), g.len);
		off += g.len;
	}
	return off == len;
}

/* ones-complement sum of p[0..n) in memory byte order (RFC 1071: byte-order independent), folded to 16 bits */
static uint16_t ocsum(const uint8_t *p, size_t n)
{
	uint64_t s = 0;
	for (; n >= 8; p += 8, n -= 8) {
		uint64_t w;
		memcpy(&w, p, 8);
		s += w >> 32;
		s += w & 0xffffffffu;
	}
	for (; n >= 2; p += 2, n -= 2) {
		uint16_t w;
		memcpy(&w, p, 2);
		s += w;
	}
	if (n) {
		uint16_t w = 0;
		memcpy(&w, p, 1);   /* the odd byte, padded with a zero byte after it */
		s += w;
	}
	while (s >> 16)
		s = (s & 0xffff) + (s >> 16);
	return (uint16_t)s;
}

/* UMNET_DESC_CSUM: complete the TCP/UDP checksum of an IPv4 / IPv6 (no extension headers) frame whose checksum field
   holds the pseudo-header sum. Returns 0 if the frame is not one of those (left unchanged: slirp drops a bad sum). */
int umnet_tx_csum(uint8_t *f, uint32_t len)
{
	uint32_t l4, end;
	uint8_t proto;
	if (len < 14)
		return 0;
	uint16_t et = (uint16_t)(f[12] << 8 | f[13]);
	if (et == 0x0800) {
		if (len < 34 || (f[14] >> 4) != 4)
			return 0;
		uint32_t ihl = (f[14] & 15u) * 4;
		if (ihl < 20 || ((f[20] << 8 | f[21]) & 0x3fff))   /* fragments: the stack never offloads them */
			return 0;
		proto = f[23];
		l4 = 14 + ihl;
		end = 14 + (uint32_t)(f[16] << 8 | f[17]);
	} else if (et == 0x86dd) {
		if (len < 54)
			return 0;
		proto = f[20];
		l4 = 54;
		end = 54 + (uint32_t)(f[18] << 8 | f[19]);
	} else {
		return 0;
	}
	uint32_t off = proto == 6 ? 16 : proto == 17 ? 6 : 0;
	if (!off)
		return 0;
	if (end > len)
		end = len;
	if (end < l4 + off + 2)
		return 0;
	uint16_t c = (uint16_t)~ocsum(f + l4, end - l4);
	if (proto == 17 && c == 0)
		c = 0xffff;
	memcpy(f + l4 + off, &c, 2);
	return 1;
}

/* returns the number of frames consumed */
static uint32_t tx_drain(struct umnet_dev *d)
{
	struct umnet_ring *r = &d->shm->tx;
	const uint32_t txn = d->txn;
	uint32_t cons = r->cons, n = 0;
	uint8_t *frame = d->txframe;
	for (;;) {
		uint32_t prod = __atomic_load_n(&r->prod, __ATOMIC_ACQUIRE);
		if (cons == prod)
			break;
		if (prod - cons > txn) {   /* guest corrupted its counter: resynchronise */
			dlog(d, "TX ring: prod %u cons %u > %u slots, resetting", prod, cons, txn);
			cons = prod;
			break;
		}
		uint32_t s = cons & (txn - 1);
		struct umnet_desc desc;
		memcpy(&desc, &d->txd[s], sizeof(desc));   /* read once */
		uint32_t len = desc.len;
		/* copy out first: the guest owns the buffer (and the segments' memory) again once cons moves; the policy check
		   below runs on this private copy, so the guest cannot change the frame after it was checked */
		int ok = len >= UMNET_MIN_FRAME && len <= d->max_frame;
		if (ok && (desc.flags & UMNET_DESC_SG))
			ok = tx_gather(d, s, desc.nseg, len, frame);
		else if (ok && len <= UMNET_SLOT_SIZE)
			memcpy(frame, d->txb + (uint64_t)s * UMNET_SLOT_SIZE, len);
		else
			ok = 0;
		if (ok && (desc.flags & UMNET_DESC_CSUM) && (d->features & UMNET_F_CSUM)) {
			if (umnet_tx_csum(frame, len))
				d->tx_csum++;
		}
		if (ok) {
			cons++;
			__atomic_store_n(&r->cons, cons, __ATOMIC_RELEASE);
			pcap_frame(d, frame, len);
			if (umnet_frame_denied(&d->cfg, frame, len)) {
				d->tx_denied++;
				d->shm->tx_dropped++;
			} else {
				d->shm->tx_frames++;
				if (d->cfg.prof) {
					if (d->pf.first_rx_ns) {
						d->pf.h_rx_tx[lg_us(now_ns() - d->pf.first_rx_ns)]++;
						d->pf.first_rx_ns = 0;
					}
					d->pf.tx_fr++;
					d->pf.tx_by += len;
				}
				d->api->slirp_input(d->slirp, frame, (int)len);
			}
		} else {
			cons++;
			__atomic_store_n(&r->cons, cons, __ATOMIC_RELEASE);
			d->shm->tx_dropped++;
		}
		n++;
	}
	if (n)
		set_irq(d, UMNET_IRQ_TXDONE);
	return n;
}

/* ---------------- slirp callbacks ---------------- */

static void cb_guest_error(const char *msg, void *opaque)
{
	struct umnet_dev *d = opaque;
	if (d->cfg.verbose)
		dlog(d, "slirp guest error: %s", msg);
}

static int64_t cb_clock_get_ns(void *opaque) { (void)opaque; return mono_ns(); }

static struct umnet_timer *timer_alloc(struct umnet_dev *d)
{
	for (unsigned i = 0; i < MAX_TIMERS; i++)
		if (!d->timers[i].used) {
			memset(&d->timers[i], 0, sizeof(d->timers[i]));
			d->timers[i].used = 1;
			return &d->timers[i];
		}
	dlog(d, "out of timers");
	return NULL;
}

static void *cb_timer_new(umsl_timer_cb cb, void *cb_opaque, void *opaque)
{
	struct umnet_timer *t = timer_alloc(opaque);
	if (t) { t->cb = cb; t->cb_opaque = cb_opaque; }
	return t;
}

static void *cb_timer_new_opaque(umsl_timer_id id, void *cb_opaque, void *opaque)
{
	struct umnet_timer *t = timer_alloc(opaque);
	if (t) { t->opaque_kind = 1; t->id = id; t->cb_opaque = cb_opaque; }
	return t;
}

static void cb_timer_free(void *timer, void *opaque)
{
	(void)opaque;
	struct umnet_timer *t = timer;
	if (t) { t->used = 0; t->armed = 0; }
}

static void cb_timer_mod(void *timer, int64_t expire_ms, void *opaque)
{
	(void)opaque;
	struct umnet_timer *t = timer;
	if (t) { t->expire_ms = expire_ms; t->armed = 1; }
}

static void cb_register_poll_fd(int fd, void *opaque) { (void)fd; (void)opaque; }
static void cb_unregister_poll_fd(int fd, void *opaque) { (void)fd; (void)opaque; }

static void kick(struct umnet_dev *d)
{
	uint64_t one = 1;
	ssize_t r;
	do
		r = write(d->efd, &one, sizeof(one));
	while (r < 0 && errno == EINTR);
}

static void cb_notify(void *opaque) { kick(opaque); }

static int cb_add_poll(int fd, int events, void *opaque)
{
	struct umnet_dev *d = opaque;
	if (d->npfd == d->pfdcap) {
		unsigned cap = d->pfdcap ? d->pfdcap * 2 : 64;
		struct pollfd *n = realloc(d->pfd, cap * sizeof(*n));
		if (!n)
			return -1;
		d->pfd = n;
		d->pfdcap = cap;
	}
	short ev = 0;
	if (events & UMSL_POLL_IN) ev |= POLLIN;
	if (events & UMSL_POLL_OUT) ev |= POLLOUT;
	if (events & UMSL_POLL_PRI) ev |= POLLPRI;
	if (events & UMSL_POLL_ERR) ev |= POLLERR;
	if (events & UMSL_POLL_HUP) ev |= POLLHUP;
	d->pfd[d->npfd].fd = fd;
	d->pfd[d->npfd].events = ev;
	d->pfd[d->npfd].revents = 0;
	return (int)d->npfd++;
}

static int cb_get_revents(int idx, void *opaque)
{
	struct umnet_dev *d = opaque;
	if (idx < 0 || (unsigned)idx >= d->npfd)
		return 0;
	short r = d->pfd[idx].revents;
	int ev = 0;
	if (r & POLLIN) ev |= UMSL_POLL_IN;
	if (r & POLLOUT) ev |= UMSL_POLL_OUT;
	if (r & POLLPRI) ev |= UMSL_POLL_PRI;
	if (r & POLLERR) ev |= UMSL_POLL_ERR;
	if (r & (POLLHUP | POLLNVAL)) ev |= UMSL_POLL_HUP;
	return ev;
}

/* ---------------- the thread ---------------- */

static void run_timers(struct umnet_dev *d)
{
	int64_t now = mono_ns() / 1000000;
	for (unsigned i = 0; i < MAX_TIMERS; i++) {
		struct umnet_timer *t = &d->timers[i];
		if (!t->used || !t->armed || t->expire_ms > now)
			continue;
		t->armed = 0;
		if (t->opaque_kind)
			d->api->slirp_handle_timer(d->slirp, t->id, t->cb_opaque);
		else if (t->cb)
			t->cb(t->cb_opaque);
	}
}

static void *net_thread(void *arg)
{
	struct umnet_dev *d = arg;
	sigset_t all;
	sigfillset(&all);
	pthread_sigmask(SIG_BLOCK, &all, NULL);
	pthread_setname_np(pthread_self(), "xnu-um-net");
	int64_t next_audit = mono_ns() / 1000000 + 30000;
	uint32_t injected = 0;
	while (!d->stop) {
		/* after guest frames went into libslirp, poll again at once: slirp_pollfds_poll() is where libslirp sends
		   what it queued meanwhile (e.g. a reply that waited for the guest's ARP / NDP answer, which libslirp only
		   keeps for 1 s), as an emulator main loop would */
		uint32_t timeout = injected ? 0 : 1000;
		int64_t now = mono_ns() / 1000000;
		for (unsigned i = 0; i < MAX_TIMERS; i++) {
			struct umnet_timer *t = &d->timers[i];
			if (t->used && t->armed) {
				int64_t dt = t->expire_ms - now;
				if (dt < 0) dt = 0;
				if ((uint64_t)dt < timeout) timeout = (uint32_t)dt;
			}
		}
		d->npfd = 0;
		cb_add_poll(d->efd, UMSL_POLL_IN, d);
		d->api->slirp_pollfds_fill(d->slirp, &timeout, cb_add_poll, d);
		int r = poll(d->pfd, d->npfd, (int)timeout);
		int err = r < 0 && errno != EINTR;
		if (r > 0 && (d->pfd[0].revents & POLLIN)) {
			uint64_t v;
			ssize_t n = read(d->efd, &v, sizeof(v));
			(void)n;
			d->pf.wake_ev++;
		}
		d->pf.polls++;
		d->api->slirp_pollfds_poll(d->slirp, err, cb_get_revents, d);
		run_timers(d);
		/* rings: always look (cheap), whether or not the doorbell rang */
		injected = tx_drain(d);
		rx_flush_backlog(d);
		prof_log(d, now);
		if (now >= next_audit) {
			audit_log(d, "periodic");
			next_audit = now + 30000;
		}
	}
	audit_log(d, "shutdown");
	return NULL;
}

/* ---------------- lifecycle ---------------- */

static const uint8_t default_mac[6] = { 0x52, 0x54, 0x00, 0x12, 0x34, 0x56 };

int umnet_create(const struct umnet_env *env, const struct umnet_cfg *cfg, const struct umsl_api *api,
                 struct umnet_dev **out)
{
	struct layout l;
	compute_layout(cfg, &l);
	if (!env->shm || env->shm_size < l.total || !api || !api->slirp_new)
		return -EINVAL;
	struct umnet_dev *d = calloc(1, sizeof(*d));
	if (!d)
		return -ENOMEM;
	d->env = *env;
	d->cfg = *cfg;
	d->api = api;
	d->shm = env->shm;
	memset(env->shm, 0, l.total);
	struct umnet_shm *s = d->shm;
	s->magic = UMNET_MAGIC;
	s->version = UMNET_VERSION;
	s->header_size = sizeof(*s);
	s->shm_size = (uint32_t)l.total;
	static const uint8_t zero[6];
	memcpy(s->mac, memcmp(cfg->mac, zero, 6) ? cfg->mac : default_mac, 6);
	d->mtu = cfg_mtu(cfg);
	d->max_frame = d->mtu + 14;
	s->mtu = (uint16_t)d->mtu;
	s->max_frame = d->max_frame;
	d->features = (env->ram ? UMNET_F_TX_SG : UMNET_F_NONE) | (d->mtu > 1500 ? UMNET_F_RX_MRG : 0) |
	              (cfg->no_csum ? 0 : UMNET_F_CSUM);
	s->features = d->features;
	snprintf(s->name, sizeof(s->name), "slirp %s", api->slirp_version_string ? api->slirp_version_string() : "?");
	s->tx.nslots = l.txn;
	s->tx.slot_size = UMNET_SLOT_SIZE;
	s->tx.desc_offset = l.txd;
	s->tx.buf_offset = l.txb;
	s->rx.nslots = l.rxn;
	s->rx.slot_size = UMNET_SLOT_SIZE;
	s->rx.desc_offset = l.rxd;
	s->rx.buf_offset = l.rxb;
	s->fill.nslots = l.nbufs;
	s->fill.slot_size = sizeof(uint32_t);
	s->fill.desc_offset = l.fill;
	s->fill.buf_offset = 0;
	s->link_status = UMNET_LINK_UP;
	uint8_t *base = env->shm;
	d->txd = (struct umnet_desc *)(base + l.txd);
	d->rxd = (struct umnet_desc *)(base + l.rxd);
	d->txb = base + l.txb;
	d->rxb = base + l.rxb;
	d->fill = (uint32_t *)(void *)(base + l.fill);
	d->txn = l.txn;
	d->rxn = l.rxn;
	d->nbufs = l.nbufs;

	d->efd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
	if (d->efd < 0) {
		int e = errno;
		free(d);
		return -e;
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
	sc.restricted = 0;              /* outbound Internet access is the point */
	sc.in_enabled = true;
	inet_pton(AF_INET, "10.0.2.0", &sc.vnetwork);
	inet_pton(AF_INET, "255.255.255.0", &sc.vnetmask);
	inet_pton(AF_INET, "10.0.2.2", &sc.vhost);
	inet_pton(AF_INET, "10.0.2.15", &sc.vdhcp_start);
	inet_pton(AF_INET, "10.0.2.3", &sc.vnameserver);
	d->ipv6 = cfg->ipv6 == UMNET_IPV6_ON || (cfg->ipv6 == UMNET_IPV6_AUTO && host_has_ipv6_route());
	sc.in6_enabled = d->ipv6;
	inet_pton(AF_INET6, "fd00:10:0:2::", &sc.vprefix_addr6);
	sc.vprefix_len = 64;
	inet_pton(AF_INET6, "fd00:10:0:2::2", &sc.vhost6);
	inet_pton(AF_INET6, "fd00:10:0:2::3", &sc.vnameserver6);
	sc.if_mtu = d->mtu;              /* libslirp's MSS towards the guest follows it (and the guest's SYN) */
	sc.if_mru = d->mtu;
	sc.disable_host_loopback = true; /* 10.0.2.2 is not the host's 127.0.0.1 */
	sc.enable_emu = false;           /* the emulation code (FTP/IRC...) would open host listening sockets */
	sc.outbound_addr = NULL;         /* no explicit bind() of outbound sockets */
	sc.outbound_addr6 = NULL;
	sc.disable_dns = false;          /* 10.0.2.3 forwards to the host resolver */
	sc.disable_dhcp = false;
	pcap_open(d);
	d->slirp = api->slirp_new(&sc, &cbs, d);
	if (!d->slirp) {
		if (d->pcap) fclose(d->pcap);
		close(d->efd);
		free(d);
		return -ENOMEM;
	}
	/* the thread must not inherit a vCPU thread's signal mask (runtime IRQ signals): block all while creating */
	sigset_t all, old;
	sigfillset(&all);
	pthread_sigmask(SIG_BLOCK, &all, &old);
	int r = pthread_create(&d->thr, NULL, net_thread, d);
	pthread_sigmask(SIG_SETMASK, &old, NULL);
	if (r) {
		api->slirp_cleanup(d->slirp);
		if (d->pcap) fclose(d->pcap);
		close(d->efd);
		free(d);
		return -r;
	}
	d->thr_started = 1;
	if (cfg->verbose) {
		const uint8_t *m = s->mac;
		dlog(d, "%s, mac %02x:%02x:%02x:%02x:%02x:%02x, mtu %u, %u tx / %u rx slots, %u rx buffers, tx sg %s, "
		     "csum offload %s, ipv6 %s, shm %llu bytes, %u deny rules + %s", s->name, m[0], m[1], m[2], m[3], m[4], m[5],
		     d->mtu, l.txn, l.rxn, l.nbufs, env->ram ? "on" : "off", cfg->no_csum ? "off" : "on", d->ipv6 ? "on (fd00:10:0:2::/64)" : "off", (unsigned long long)l.total,
		     cfg->ndeny, cfg->no_default_deny ? "no default" : "169.254.0.0/16 + fd00:ec2::254");
	}
	*out = d;
	return 0;
}

void umnet_notify(struct umnet_dev *d, uint32_t queue)
{
	/* the thread looks at both rings and the control words on every wakeup */
	if (!d)
		return;
	if (d->cfg.prof) {
		if (queue == UMNET_QUEUE_RX) {
			uint64_t t0 = atomic_exchange(&d->pf.irq_t0, 0);
			if (t0)
				atomic_fetch_add(&d->pf.h_irq_drain[lg_us(now_ns() - t0)], 1);
			atomic_fetch_add(&d->pf.notif_rx, 1);
		} else if (queue == UMNET_QUEUE_TX) {
			atomic_fetch_add(&d->pf.notif_tx, 1);
		}
	}
	kick(d);
}

/* "p50/p90/p99" of a log2-us histogram, as upper bucket bounds */
static void hist_str(char *b, size_t n, const uint64_t *h, uint64_t *tot)
{
	uint64_t t = 0;
	for (int i = 0; i < 24; i++) t += h[i];
	*tot = t;
	if (!t) { snprintf(b, n, "-"); return; }
	const double q[3] = { 0.5, 0.9, 0.99 };
	unsigned r[3] = { 0, 0, 0 };
	for (int k = 0; k < 3; k++) {
		uint64_t c = 0;
		for (int i = 0; i < 24; i++) { c += h[i]; if ((double)c >= q[k] * (double)t) { r[k] = i ? 1u << i : 1; break; } }
	}
	snprintf(b, n, "<%u/<%u/<%u us", r[0], r[1], r[2]);
}

static void prof_log(struct umnet_dev *d, int64_t now_ms)
{
	if (!d->cfg.prof || now_ms < d->pf.next_ms)
		return;
	double dt = d->pf.next_ms ? 5.0 + (double)(now_ms - d->pf.next_ms) / 1000.0 : 5.0;
	d->pf.next_ms = now_ms + 5000;
	if (!d->pf.rx_fr && !d->pf.tx_fr)
		return;
	uint64_t h1[24], h2[24], n1, n2;
	for (int i = 0; i < 24; i++) { h1[i] = atomic_exchange(&d->pf.h_irq_drain[i], 0); h2[i] = d->pf.h_rx_tx[i]; d->pf.h_rx_tx[i] = 0; }
	char s1[64], s2[64];
	hist_str(s1, sizeof(s1), h1, &n1);
	hist_str(s2, sizeof(s2), h2, &n2);
	dlog(d, "prof %.1fs: rx %llu fr %.2f MB/s, tx %llu fr %.2f MB/s, irqs %llu, doorbells rx %llu tx %llu, "
	     "loop %llu (wake %llu), backlogged %llu | irq->drain p50/90/99 %s (n %llu) | rx->next tx %s (n %llu)", dt,
	     (unsigned long long)d->pf.rx_fr, (double)d->pf.rx_by / dt / 1e6, (unsigned long long)d->pf.tx_fr,
	     (double)d->pf.tx_by / dt / 1e6, (unsigned long long)d->pf.irqs,
	     (unsigned long long)atomic_exchange(&d->pf.notif_rx, 0), (unsigned long long)atomic_exchange(&d->pf.notif_tx, 0),
	     (unsigned long long)d->pf.polls, (unsigned long long)d->pf.wake_ev, (unsigned long long)d->pf.bl, s1,
	     (unsigned long long)n1, s2, (unsigned long long)n2);
	d->pf.rx_fr = d->pf.rx_by = d->pf.tx_fr = d->pf.tx_by = d->pf.irqs = d->pf.bl = d->pf.polls = d->pf.wake_ev = 0;
}

void umnet_get_stats(struct umnet_dev *d, struct umnet_stats *st)
{
	memset(st, 0, sizeof(*st));
	if (!d)
		return;
	st->tx_frames = d->shm->tx_frames;
	st->tx_dropped = d->shm->tx_dropped;
	st->tx_denied = d->tx_denied;
	st->rx_frames = d->shm->rx_frames;
	st->rx_dropped = d->shm->rx_dropped;
	st->rx_backlogged = d->rx_backlogged;
	st->tx_csum = d->tx_csum;
}

void umnet_destroy(struct umnet_dev *d)
{
	if (!d)
		return;
	d->stop = 1;
	kick(d);
	if (d->thr_started)
		pthread_join(d->thr, NULL);
	d->api->slirp_cleanup(d->slirp);
	for (unsigned i = 0; i < BACKLOG; i++)
		free(d->bl[i].buf);
	if (d->pcap)
		fclose(d->pcap);
	close(d->efd);
	free(d->pfd);
	free(d);
}
