/*
 * xnu-um host network device: net0 rings <-> a SOCK_SEQPACKET link to a back end (umnet.h), on one thread
 * ("um-net0"). The thread only copies and checks frames; the NAT runs in its own process (natmain.c).
 *
 * Works the same in both host modes: it uses no shared library, only the locks its host build gives it (the fast
 * mode's shared ones), and in the fast mode the thread runs in the server, where devices are opened.
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#define _GNU_SOURCE
#include "umnet.h"
#include <um/dev_net.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <time.h>
#include <unistd.h>

#define NB 16u                             /* frames per batch on the link, each way */

struct umnet_dev {
	struct umnet_env env;
	struct umnet_cfg cfg;
	struct umnet_shm *shm;
	struct umnet_desc *txd, *rxd;
	uint32_t *fill;                    /* fill ring: RX buffer ids lent by the guest */
	uint8_t *txb, *rxb;
	/* the ring sizes and the offered features as set up here: the copies in shared memory are the guest's to
	   change, so the host never reads them back (a bigger nslots would index past the descriptor arrays) */
	uint32_t txn, rxn;                 /* TX / RX descriptor slots (powers of two) */
	uint32_t nbufs;                    /* RX pool size (fill ring slots) */
	uint32_t features;                 /* UMNET_F_* offered to the guest */
	uint32_t sg_bad;                   /* TX segments that were not guest memory (the first 8 are logged) */
	int efd, link, pcap;
	_Atomic int link_up;
	pthread_t thr;
	int thr_started;
	volatile int stop;
	uint32_t mtu, max_frame;           /* the link: shm->mtu / max_frame (v2.1: up to 65520 / 65534) */
	/* RX: frames read from the link, not yet in the ring (the ring was full) */
	uint8_t *rxq[NB];
	uint32_t rxq_len[NB], rxq_head, rxq_n;
	/* TX: frames taken from the ring and checked, not yet on the link (the link was full) */
	uint8_t *txq[NB];
	uint32_t txq_len[NB], txq_head, txq_n;
	uint64_t tx_denied, rx_held, tx_csum, link_full;
	/* prof=1: latency histograms (log2 microsecond buckets) + rates, logged every 5 s while there is traffic */
	struct {
		_Atomic uint64_t irq_t0;          /* first IRQ raise not yet answered by a guest RX doorbell */
		_Atomic uint64_t h_irq_drain[24]; /* IRQ raised -> guest rang the RX doorbell after draining (vCPU thread) */
		uint64_t h_rx_tx[24];             /* first RX frame since the last TX -> next TX frame (guest turnaround) */
		uint64_t first_rx_ns;
		uint64_t rx_fr, rx_by, tx_fr, tx_by, irqs, held, polls, wake_ev;
		_Atomic uint64_t notif_rx, notif_tx;
		int64_t next_ms;
	} pf;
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
	umnp_default(&cfg->pol);
}

/* ---------------- pcap (a plain fd: no stdio lock between host processes) ---------------- */

static void wr_all(int fd, const void *p, size_t n)
{
	const uint8_t *b = p;
	while (n) {
		ssize_t w = write(fd, b, n);
		if (w < 0 && errno == EINTR)
			continue;
		if (w <= 0)
			return;
		b += w;
		n -= (size_t)w;
	}
}

static void pcap_open(struct umnet_dev *d)
{
	d->pcap = -1;
	if (!d->cfg.pcap_path)
		return;
	d->pcap = open(d->cfg.pcap_path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
	if (d->pcap < 0) {
		dlog(d, "pcap %s: %s", d->cfg.pcap_path, strerror(errno));
		return;
	}
	struct { uint32_t magic; uint16_t maj, min; int32_t zone; uint32_t sigfigs, snaplen, linktype; } h =
		{ 0xa1b2c3d4u, 2, 4, 0, 0, 65535, 1 };
	wr_all(d->pcap, &h, sizeof(h));
}

static void pcap_frame(struct umnet_dev *d, const void *p, uint32_t len)
{
	if (d->pcap < 0)
		return;
	struct timespec ts;
	clock_gettime(CLOCK_REALTIME, &ts);
	struct { uint32_t sec, usec, incl, orig; } r = { (uint32_t)ts.tv_sec, (uint32_t)(ts.tv_nsec / 1000), len, len };
	struct iovec v[2] = { { &r, sizeof(r) }, { (void *)p, len } };
	ssize_t w;
	do
		w = writev(d->pcap, v, 2);
	while (w < 0 && errno == EINTR);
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

/* ---------------- RX (link -> guest) ---------------- */

/* 1 delivered, 0 no rx descs or not enough lent buffers (the caller holds the frame), -1 dropped (too long for the
   guest, or the guest lent a bad id). A frame longer than a slot takes k descs and k buffers (UMNET_F_RX_MRG, acked). */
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
		if (k > rxn || k > d->nbufs) {   /* could never fit: drop instead of holding it forever */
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
	/* the back end's frames carry right checksums (the NAT makes them; a bridge would pass the sender's) */
	uint16_t first = (gf & UMNET_F_CSUM) ? UMNET_DESC_DATA_VALID : 0;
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

/* the held frames first, in order; 1 if some are still held */
static int rx_flush(struct umnet_dev *d)
{
	int any = 0;
	while (d->rxq_n) {
		const unsigned i = d->rxq_head;
		if (__atomic_load_n(&d->shm->enable, __ATOMIC_ACQUIRE)) {
			const int r = rx_put(d, d->rxq[i], d->rxq_len[i]);
			if (r == 0)
				break;
			any |= r > 0;
		} else {
			d->shm->rx_dropped++;
		}
		d->rxq_head = (i + 1) % NB;
		d->rxq_n--;
	}
	if (any)
		set_irq(d, UMNET_IRQ_RX);
	if (d->rxq_n) {
		__atomic_store_n(&d->shm->rx_need_fill, 1u, __ATOMIC_SEQ_CST);   /* the guest notifies after it lends / drains */
		set_irq(d, UMNET_IRQ_RX);   /* make sure the guest drains */
		return 1;
	}
	if (d->shm->rx_need_fill)
		__atomic_store_n(&d->shm->rx_need_fill, 0u, __ATOMIC_RELEASE);
	return 0;
}

static void link_gone(struct umnet_dev *d, const char *why)
{
	if (!atomic_exchange(&d->link_up, 0))
		return;
	__atomic_store_n(&d->shm->link_status, 0u, __ATOMIC_SEQ_CST);
	set_irq(d, UMNET_IRQ_LINK);
	if (why)
		dlog(d, "link down: %s; the guest goes on without network", why);
}

/* read what the link has, while the RX ring takes it (NB frames per call). Called only with nothing held */
static void rx_read(struct umnet_dev *d)
{
	struct mmsghdr m[NB];
	struct iovec v[NB];
	memset(m, 0, sizeof(m));
	for (unsigned i = 0; i < NB; i++) {
		v[i].iov_base = d->rxq[i];
		v[i].iov_len = d->max_frame + 1;   /* one byte more: a longer frame shows as MSG_TRUNC */
		m[i].msg_hdr.msg_iov = &v[i];
		m[i].msg_hdr.msg_iovlen = 1;
	}
	for (int round = 0; round < 64 && !d->rxq_n && atomic_load(&d->link_up); round++) {
		const int n = recvmmsg(d->link, m, NB, MSG_DONTWAIT, NULL);
		if (n < 0) {
			if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)
				link_gone(d, strerror(errno));
			return;
		}
		int eof = n == 0;
		d->rxq_head = 0;
		d->rxq_n = 0;
		for (int i = 0; i < n && !eof; i++) {
			const uint32_t len = m[i].msg_len;
			if (len == 0 && !(m[i].msg_hdr.msg_flags & MSG_TRUNC)) {   /* end of file: the peer is gone */
				eof = 1;
				break;
			}
			if (len < UMNET_MIN_FRAME || len > d->max_frame || (m[i].msg_hdr.msg_flags & MSG_TRUNC)) {
				d->shm->rx_dropped++;
				continue;
			}
			pcap_frame(d, d->rxq[i], len);
			if (i != (int)d->rxq_n) {   /* keep the queue dense */
				uint8_t *t = d->rxq[d->rxq_n];
				d->rxq[d->rxq_n] = d->rxq[i];
				d->rxq[i] = t;
				v[i].iov_base = d->rxq[i];
				v[d->rxq_n].iov_base = d->rxq[d->rxq_n];
			}
			d->rxq_len[d->rxq_n++] = len;
		}
		const int held = rx_flush(d);
		if (held)
			d->rx_held++;
		if (eof) {
			link_gone(d, "the back end closed the link");
			return;
		}
		if (held || n < (int)NB)
			return;
	}
}

/* ---------------- TX (guest -> link) ---------------- */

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
		if (g.len == 0 || g.len > len - off)
			return 0;
		if (g.pa >= d->env.ram_pa && g.pa - d->env.ram_pa <= d->env.ram_size &&
		    g.len <= d->env.ram_size - (g.pa - d->env.ram_pa)) {
			memcpy(frame + off, (const uint8_t *)d->env.ram + (g.pa - d->env.ram_pa), g.len);
		} else if (!d->env.read_pa || d->env.read_pa(d->env.ctx, g.pa, frame + off, g.len)) {
			if (d->sg_bad++ < 8)
				dlog(d, "TX frame dropped: segment %#llx+%u is not guest memory the device reads",
				     (unsigned long long)g.pa, g.len);
			return 0;
		}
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
   holds the pseudo-header sum. Returns 0 if the frame is not one of those (left unchanged: the NAT drops a bad sum). */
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

/* send the queued frames; 1 if the link is full (some are still queued) */
static int tx_flush(struct umnet_dev *d)
{
	while (d->txq_n) {
		if (!atomic_load(&d->link_up)) {
			d->shm->tx_dropped += d->txq_n;
			d->txq_n = 0;
			break;
		}
		struct mmsghdr m[NB];
		struct iovec v[NB];
		memset(m, 0, sizeof(m));
		for (unsigned i = 0; i < d->txq_n; i++) {
			const unsigned q = (d->txq_head + i) % NB;
			v[i].iov_base = d->txq[q];
			v[i].iov_len = d->txq_len[q];
			m[i].msg_hdr.msg_iov = &v[i];
			m[i].msg_hdr.msg_iovlen = 1;
		}
		const int n = sendmmsg(d->link, m, d->txq_n, MSG_DONTWAIT | MSG_NOSIGNAL);
		if (n < 0) {
			if (errno == EINTR)
				continue;
			if (errno == EAGAIN || errno == EWOULDBLOCK || errno == ENOBUFS) {
				d->link_full++;
				return 1;
			}
			link_gone(d, strerror(errno));
			continue;
		}
		d->txq_head = (d->txq_head + (unsigned)n) % NB;
		d->txq_n -= (unsigned)n;
	}
	d->txq_head = 0;
	return 0;
}

/* take frames from the TX ring while the link queue has room; returns the number of frames consumed */
static uint32_t tx_drain(struct umnet_dev *d)
{
	struct umnet_ring *r = &d->shm->tx;
	const uint32_t txn = d->txn;
	uint32_t cons = r->cons, n = 0;
	for (;;) {
		if (d->txq_n == NB && tx_flush(d))
			break;
		uint32_t prod = __atomic_load_n(&r->prod, __ATOMIC_ACQUIRE);
		if (cons == prod)
			break;
		if (prod - cons > txn) {   /* guest corrupted its counter: resynchronise */
			dlog(d, "TX ring: prod %u cons %u > %u slots, resetting", prod, cons, txn);
			cons = prod;
			__atomic_store_n(&r->cons, cons, __ATOMIC_RELEASE);
			break;
		}
		uint32_t s = cons & (txn - 1);
		struct umnet_desc desc;
		memcpy(&desc, &d->txd[s], sizeof(desc));   /* read once */
		uint32_t len = desc.len;
		uint8_t *frame = d->txq[(d->txq_head + d->txq_n) % NB];
		/* copy out first: the guest owns the buffer (and the segments' memory) again once cons moves; the policy check
		   below runs on this private copy, so the guest cannot change the frame after it was checked */
		int ok = len >= UMNET_MIN_FRAME && len <= d->max_frame;
		if (ok && (desc.flags & UMNET_DESC_SG))
			ok = tx_gather(d, s, desc.nseg, len, frame);
		else if (ok && len <= UMNET_SLOT_SIZE)
			memcpy(frame, d->txb + (uint64_t)s * UMNET_SLOT_SIZE, len);
		else
			ok = 0;
		cons++;
		__atomic_store_n(&r->cons, cons, __ATOMIC_RELEASE);
		n++;
		if (!ok) {
			d->shm->tx_dropped++;
			continue;
		}
		if ((desc.flags & UMNET_DESC_CSUM) && (d->features & UMNET_F_CSUM) && umnet_tx_csum(frame, len))
			d->tx_csum++;
		pcap_frame(d, frame, len);
		const int why = umnp_frame_check(&d->cfg.pol, frame, len);
		if (why != UMNP_OK) {
			if (d->cfg.verbose && d->tx_denied < 8)
				dlog(d, "TX frame refused: %s", umnp_reason(why));
			d->tx_denied++;
			d->shm->tx_dropped++;
			continue;
		}
		if (!atomic_load(&d->link_up)) {
			d->shm->tx_dropped++;
			continue;
		}
		d->shm->tx_frames++;
		if (d->cfg.prof) {
			if (d->pf.first_rx_ns) {
				d->pf.h_rx_tx[lg_us(now_ns() - d->pf.first_rx_ns)]++;
				d->pf.first_rx_ns = 0;
			}
			d->pf.tx_fr++;
			d->pf.tx_by += len;
		}
		d->txq_len[(d->txq_head + d->txq_n) % NB] = len;
		d->txq_n++;
	}
	tx_flush(d);
	if (n)
		set_irq(d, UMNET_IRQ_TXDONE);
	return n;
}

/* ---------------- the thread ---------------- */

static void kick(struct umnet_dev *d)
{
	uint64_t one = 1;
	ssize_t r;
	do
		r = write(d->efd, &one, sizeof(one));
	while (r < 0 && errno == EINTR);
}

static void *net_thread(void *arg)
{
	struct umnet_dev *d = arg;
	sigset_t all;
	sigfillset(&all);
	pthread_sigmask(SIG_BLOCK, &all, NULL);
	pthread_setname_np(pthread_self(), "um-net0");   /* not the helper's name: a kill by name must not hit the host */
	while (!d->stop) {
		const int up = atomic_load(&d->link_up);
		/* the link is left out while RX frames are held and nothing waits to be sent: a hang-up would wake the loop
		   at once, again and again, before the guest lent buffers (its doorbell wakes the loop then) */
		struct pollfd p[2] = { { .fd = d->efd, .events = POLLIN },
		                       { .fd = up && (!d->rxq_n || d->txq_n) ? d->link : -1 } };
		if (!d->rxq_n)
			p[1].events |= POLLIN;   /* the ring has room: read the link */
		if (d->txq_n)
			p[1].events |= POLLOUT;  /* frames wait for room on the link */
		int64_t now = mono_ns() / 1000000;
		int r = poll(p, 2, d->cfg.prof ? 1000 : -1);
		if (r > 0 && (p[0].revents & POLLIN)) {
			uint64_t v;
			ssize_t n = read(d->efd, &v, sizeof(v));
			(void)n;
			d->pf.wake_ev++;
		}
		d->pf.polls++;
		if (up && (p[1].revents & (POLLERR | POLLNVAL)))
			link_gone(d, "the link failed");
		if (d->rxq_n)
			rx_flush(d);
		if (!d->rxq_n && up && (p[1].revents & (POLLIN | POLLHUP)))
			rx_read(d);
		if (up && (p[1].revents & POLLHUP) && !(p[1].revents & POLLIN))
			link_gone(d, "the back end closed the link");
		/* rings: always look (cheap), whether or not the doorbell rang */
		tx_drain(d);
		prof_log(d, now);
	}
	return NULL;
}

/* ---------------- lifecycle ---------------- */

static const uint8_t default_mac[6] = { 0x52, 0x54, 0x00, 0x12, 0x34, 0x56 };

static void free_bufs(struct umnet_dev *d)
{
	for (unsigned i = 0; i < NB; i++) {
		free(d->rxq[i]);
		free(d->txq[i]);
	}
}

int umnet_create(const struct umnet_env *env, const struct umnet_cfg *cfg, int link_fd, struct umnet_dev **out)
{
	struct layout l;
	compute_layout(cfg, &l);
	if (!env->shm || env->shm_size < l.total)
		return -EINVAL;
	struct umnet_dev *d = calloc(1, sizeof(*d));
	if (!d)
		return -ENOMEM;
	d->env = *env;
	d->cfg = *cfg;
	d->shm = env->shm;
	d->link = link_fd;
	d->mtu = cfg_mtu(cfg);
	d->max_frame = d->mtu + 14;
	for (unsigned i = 0; i < NB; i++) {
		d->rxq[i] = malloc(d->max_frame + 1);
		d->txq[i] = malloc(d->max_frame);
		if (!d->rxq[i] || !d->txq[i]) {
			free_bufs(d);
			free(d);
			return -ENOMEM;
		}
	}
	memset(env->shm, 0, l.total);
	struct umnet_shm *s = d->shm;
	s->magic = UMNET_MAGIC;
	s->version = UMNET_VERSION;
	s->header_size = sizeof(*s);
	s->shm_size = (uint32_t)l.total;
	static const uint8_t zero[6];
	memcpy(s->mac, memcmp(cfg->mac, zero, 6) ? cfg->mac : default_mac, 6);
	s->mtu = (uint16_t)d->mtu;
	s->max_frame = d->max_frame;
	d->features = (env->ram ? UMNET_F_TX_SG : UMNET_F_NONE) | (d->mtu > 1500 ? UMNET_F_RX_MRG : 0) |
	              (cfg->no_csum ? 0 : UMNET_F_CSUM);
	s->features = d->features;
	snprintf(s->name, sizeof(s->name), "%s", cfg->peer_name ? cfg->peer_name : "link");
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
	atomic_store(&d->link_up, link_fd >= 0);
	s->link_status = link_fd >= 0 ? UMNET_LINK_UP : 0;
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
		free_bufs(d);
		free(d);
		return -e;
	}
	pcap_open(d);
	/* the thread must not inherit a vCPU thread's signal mask (runtime IRQ signals): block all while creating */
	sigset_t all, old;
	sigfillset(&all);
	pthread_sigmask(SIG_BLOCK, &all, &old);
	int r = pthread_create(&d->thr, NULL, net_thread, d);
	pthread_sigmask(SIG_SETMASK, &old, NULL);
	if (r) {
		if (d->pcap >= 0)
			close(d->pcap);
		close(d->efd);
		free_bufs(d);
		free(d);
		return -r;
	}
	d->thr_started = 1;
	if (cfg->verbose) {
		const uint8_t *m = s->mac;
		dlog(d, "%s, mac %02x:%02x:%02x:%02x:%02x:%02x, mtu %u, %u tx / %u rx slots, %u rx buffers, tx sg %s, "
		     "csum offload %s, shm %llu bytes, %u deny rules, link %s", s->name, m[0], m[1], m[2], m[3], m[4], m[5],
		     d->mtu, l.txn, l.rxn, l.nbufs, env->ram ? "on" : "off", cfg->no_csum ? "off" : "on",
		     (unsigned long long)l.total, cfg->pol.ndeny, link_fd >= 0 ? "up" : "down");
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

void umnet_link_down(struct umnet_dev *d, const char *why)
{
	if (!d)
		return;
	link_gone(d, why);   /* one line, from whichever of this and the link's own end comes first */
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
	     "loop %llu (wake %llu), link full %llu | irq->drain p50/90/99 %s (n %llu) | rx->next tx %s (n %llu)", dt,
	     (unsigned long long)d->pf.rx_fr, (double)d->pf.rx_by / dt / 1e6, (unsigned long long)d->pf.tx_fr,
	     (double)d->pf.tx_by / dt / 1e6, (unsigned long long)d->pf.irqs,
	     (unsigned long long)atomic_exchange(&d->pf.notif_rx, 0), (unsigned long long)atomic_exchange(&d->pf.notif_tx, 0),
	     (unsigned long long)d->pf.polls, (unsigned long long)d->pf.wake_ev, (unsigned long long)d->link_full, s1,
	     (unsigned long long)n1, s2, (unsigned long long)n2);
	d->pf.rx_fr = d->pf.rx_by = d->pf.tx_fr = d->pf.tx_by = d->pf.irqs = d->pf.held = d->pf.polls = d->pf.wake_ev = 0;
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
	st->rx_held = d->rx_held;
	st->tx_csum = d->tx_csum;
	st->link_full = d->link_full;
	st->link_up = atomic_load(&d->link_up);
}

void umnet_destroy(struct umnet_dev *d)
{
	if (!d)
		return;
	d->stop = 1;
	kick(d);
	if (d->thr_started)
		pthread_join(d->thr, NULL);
	if (d->pcap >= 0)
		close(d->pcap);
	close(d->efd);
	free_bufs(d);
	free(d);
}
