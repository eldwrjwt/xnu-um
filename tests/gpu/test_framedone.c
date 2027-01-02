/*
 * Frame done (dev_display.h 1.4), host only (no guest): a memfd stands in for guest RAM, display0 runs its vsync
 * thread at 10 Hz with share=, and the test plays both the guest (it draws into the primary plane and rings queue 1
 * through umdisp_notify, as the kernel's dev_notify does) and a raw share viewer that ACKs every frame.
 *
 *   nobody looks: UMDISP_HOST_VIEWER is clear, rings are only counted, no look.
 *   a viewer comes: the bit is set, UMDISP_IRQ_FLAGS raised.
 *   a ring in mid-period: the change reaches the viewer within a few ms, long before the next vblank.
 *   no ring: the change waits for a vblank, as before.
 *   a ring, then more drawn without one: the next vblank finds more (counted).
 *   a ring, then only the cursor moves: the next vblank's frame of the cursor alone is not counted as more.
 *   a storm of rings: at most one look per UMDISP_FRAMEDONE_GAP_MS.
 *   the viewer leaves: the bit is clear, UMDISP_IRQ_FLAGS raised, rings only counted; one that comes back starts
 *     the looks again.
 *
 * Usage: test_framedone OUTDIR
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#define _GNU_SOURCE
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#include "umdisplay.h"
#include "umshare.h"

static int fails;
#define CHECK(c, ...) do { \
	if (!(c)) { fails++; printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } \
} while (0)

#define RAM_BASE 0x80000000ull
#define RAM_SIZE (64ull << 20)
#define SHM_OFF  (40ull << 20)
enum { W = 640, H = 400 };
static uint8_t *ram;
static struct umdisp_shm *S;
static uint64_t nirq;
static uint32_t irq_flags, irq_st;         /* host_flags and irq_status as the last interrupt found them */

static void *p2h(void *ctx, uint64_t pa, uint64_t len)
{
	(void)ctx;
	return pa >= RAM_BASE && len <= RAM_SIZE && pa - RAM_BASE <= RAM_SIZE - len ? ram + (pa - RAM_BASE) : NULL;
}

/* the guest's interrupt handler: it reads the state when the interrupt comes, then counts it */
static void irq(void *ctx)
{
	(void)ctx;
	__atomic_store_n(&irq_flags, __atomic_load_n(&S->host_flags, __ATOMIC_ACQUIRE), __ATOMIC_RELAXED);
	__atomic_store_n(&irq_st, __atomic_load_n(&S->irq_status, __ATOMIC_ACQUIRE), __ATOMIC_RELAXED);
	__atomic_fetch_add(&nirq, 1, __ATOMIC_RELEASE);
}

static uint64_t now_ns(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static void usleep_ns(uint64_t ns)
{
	struct timespec ts = { (time_t)(ns / 1000000000ull), (long)(ns % 1000000000ull) };
	nanosleep(&ts, NULL);
}

static void msleep(int ms)
{
	usleep_ns((uint64_t)ms * 1000000ull);
}

static void fill(uint32_t *fb, uint32_t stride_px, int x0, int y0, int w, int h, uint32_t v)
{
	for (int y = y0; y < y0 + h; y++)
		for (int x = x0; x < x0 + w; x++)
			fb[(size_t)y * stride_px + x] = v;
}

/* ---- a raw viewer ---- */
static int raw_connect(const char *sock)
{
	struct umshare_hello hl;
	struct sockaddr_un sa = { .sun_family = AF_UNIX };
	snprintf(sa.sun_path, sizeof(sa.sun_path), "%s", sock);
	int s = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
	if (s < 0 || connect(s, (struct sockaddr *)&sa, sizeof(sa))) {
		if (s >= 0)
			close(s);
		return -1;
	}
	union { char buf[CMSG_SPACE(sizeof(int))]; struct cmsghdr align; } u;
	struct iovec iov = { &hl, sizeof(hl) };
	struct msghdr mh = { .msg_iov = &iov, .msg_iovlen = 1, .msg_control = u.buf, .msg_controllen = sizeof(u.buf) };
	struct pollfd pf = { .fd = s, .events = POLLIN };
	if (poll(&pf, 1, 3000) != 1 || recvmsg(s, &mh, MSG_CMSG_CLOEXEC) != (ssize_t)sizeof(hl) ||
	    hl.magic != UMSHARE_MAGIC) {
		close(s);
		return -1;
	}
	struct cmsghdr *c = CMSG_FIRSTHDR(&mh);
	if (c && c->cmsg_type == SCM_RIGHTS) {
		int fd;
		memcpy(&fd, CMSG_DATA(c), sizeof(int));
		close(fd);
	}
	return s;
}

/* waits up to ms for a frame, ACKs it; 0 got one (at *t) */
static int raw_frame(int s, int ms, uint64_t *t)
{
	static union { struct umshare_frame f; uint8_t raw[sizeof(struct umshare_frame) + 64 * 1024]; } m;
	const uint64_t end = now_ns() + (uint64_t)ms * 1000000ull;
	for (;;) {
		const uint64_t n0 = now_ns();
		if (n0 >= end)
			return -1;
		struct pollfd pf = { .fd = s, .events = POLLIN };
		if (poll(&pf, 1, (int)((end - n0 + 999999) / 1000000)) != 1)
			return -1;
		ssize_t n = recv(s, &m, sizeof(m), 0);
		if (n <= 0)
			return -1;
		if (n < (ssize_t)sizeof(m.f) || m.f.type != UMSHARE_FRAME)
			continue;                         /* another message: not a frame */
		if (t)
			*t = now_ns();
		struct umshare_ack a = { .type = UMSHARE_ACK, .seq = m.f.seq };
		send(s, &a, sizeof(a), MSG_NOSIGNAL);
		return 0;
	}
}

/* frames until none came for ms: how many */
static int drain(int s, int ms)
{
	int n = 0;
	while (raw_frame(s, ms, NULL) == 0)
		n++;
	return n;
}

/* until the next vblank: its time (the host's vblank_ns) */
static uint64_t after_vblank(void)
{
	const uint64_t v0 = __atomic_load_n(&S->vblank_count, __ATOMIC_ACQUIRE);
	for (int i = 0; i < 400 && __atomic_load_n(&S->vblank_count, __ATOMIC_ACQUIRE) == v0; i++)
		usleep_ns(250000ull);
	return __atomic_load_n(&S->vblank_ns, __ATOMIC_ACQUIRE);
}

static int flags_become(uint32_t bit, int set, int ms)
{
	for (int t = 0; t < ms; t += 5) {
		if (!!(__atomic_load_n(&S->host_flags, __ATOMIC_ACQUIRE) & bit) == set)
			return 1;
		msleep(5);
	}
	return 0;
}

/* 1 when the host's vblank count passes vc within ms. A vblank counts itself just after it sends its frame; a frame
   sent between vblanks is followed by no count until the next one, a period later */
static int count_passes(uint64_t vc, int ms)
{
	for (int t = 0; t < ms * 4; t++) {
		if (__atomic_load_n(&S->vblank_count, __ATOMIC_ACQUIRE) > vc)
			return 1;
		usleep_ns(250000ull);
	}
	return 0;
}

/* a new interrupt (more than n0 so far) within ms: 1, with host_flags and irq_status as it found them. The host sets
   the bit at the vblank, sends that vblank's frame, then adds to irq_status and raises the interrupt: the guest
   reads the state in its handler, so that is where the state is judged */
static int irq_after(uint64_t n0, int ms, uint32_t *flags, uint32_t *st)
{
	for (int t = 0; t < ms; t += 5) {
		if (__atomic_load_n(&nirq, __ATOMIC_ACQUIRE) > n0) {
			*flags = __atomic_load_n(&irq_flags, __ATOMIC_RELAXED);
			*st = __atomic_load_n(&irq_st, __ATOMIC_RELAXED);
			return 1;
		}
		msleep(5);
	}
	return 0;
}

static int cmp_u64(const void *a, const void *b)
{
	const uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
	return x < y ? -1 : x > y;
}

int main(int argc, char **argv)
{
	if (argc < 2) {
		fprintf(stderr, "usage: test_framedone OUTDIR\n");
		return 2;
	}
	const char *out = argv[1];
	int fd = memfd_create("test-ram", 0);
	if (fd < 0 || ftruncate(fd, (off_t)RAM_SIZE))
		return 2;
	ram = mmap(NULL, RAM_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	if (ram == MAP_FAILED)
		return 2;
	char run[256], sock[300];
	mkdir(out, 0755);
	snprintf(run, sizeof(run), "%s/framedone-XXXXXX", out);
	if (!mkdtemp(run))
		return 2;
	snprintf(sock, sizeof(sock), "%s/f.sock", run);

	struct umdisp_config dc;
	memset(&dc, 0, sizeof(dc));
	dc.nmodes = 1;
	dc.refresh_mhz = 10000;
	dc.modes[0] = (struct umdisp_mode){ W, H, 10000, UMDISP_MODE_PREFERRED };
	dc.vsync_thread = 1;
	dc.share_path = sock;
	uint64_t dsz = umdisp_shm_size(&dc);
	struct umdev_env de = { .shm = ram + SHM_OFF, .shm_size = dsz, .shm_pa = RAM_BASE + SHM_OFF, .pa_to_hva = p2h,
	                        .ram_fd = fd, .ram_phys_base = RAM_BASE, .ram_size = RAM_SIZE, .raise_irq = irq };
	struct umdisp_dev *d = NULL;
	CHECK(umdisp_create(&de, &dc, &d) == 0, "umdisp_create");
	if (!d)
		return 1;
	S = (struct umdisp_shm *)(ram + SHM_OFF);
	CHECK(S->version == UMDISP_VERSION, "version %#x, want %#x", S->version, UMDISP_VERSION);
	uint32_t *fb = (uint32_t *)(void *)((uint8_t *)S + S->fb_offset);
	const uint32_t spx = S->planes[0].stride / 4;
	fill(fb, spx, 0, 0, W, H, 0x00203040);
	__atomic_store_n(&S->irq_mask, UMDISP_IRQ_FLAGS, __ATOMIC_RELEASE);   /* as the driver: VSYNC masked */
	struct umdisp_perf p0, p1;
	uint32_t col = 0x00100000u;

	/* ---- nobody looks: the bit clear, rings only counted ---- */
	msleep(300);
	umdisp_perf_get(d, &p0);
	CHECK(!(S->host_flags & UMDISP_HOST_VIEWER), "the viewer bit set with nobody looking (host_flags %#x)",
	      S->host_flags);
	for (int i = 0; i < 20; i++)
		umdisp_notify(d, UMDISP_QUEUE_FRAMEDONE);
	msleep(300);
	umdisp_perf_get(d, &p1);
	CHECK(p1.fd_ignored - p0.fd_ignored == 20 && p1.fd_rings == p0.fd_rings && p1.fd_looks == p0.fd_looks,
	      "nobody looks: %llu rings only counted (want 20), %llu taken, %llu looks (want 0)",
	      (unsigned long long)(p1.fd_ignored - p0.fd_ignored), (unsigned long long)(p1.fd_rings - p0.fd_rings),
	      (unsigned long long)(p1.fd_looks - p0.fd_looks));

	/* ---- a viewer comes: the bit set, UMDISP_IRQ_FLAGS raised ---- */
	__atomic_store_n(&S->irq_status, 0, __ATOMIC_RELEASE);
	const uint64_t irq0 = __atomic_load_n(&nirq, __ATOMIC_RELAXED);
	int c1 = raw_connect(sock);
	CHECK(c1 >= 0, "connect");
	if (c1 < 0)
		return 1;
	CHECK(raw_frame(c1, 3000, NULL) == 0, "the first frame");
	uint32_t ihf = 0, ist = 0;
	const int iok = irq_after(irq0, 1000, &ihf, &ist);
	CHECK(iok && (ihf & UMDISP_HOST_VIEWER) && (ist & UMDISP_IRQ_FLAGS), "a viewer: %s, host_flags %#x irq_status "
	      "%#x at it (want an interrupt, the viewer bit and UMDISP_IRQ_FLAGS)", iok ? "an interrupt" : "none", ihf,
	      ist);
	drain(c1, 250);

	/* ---- a ring in mid-period: the change at the viewer within a few ms, long before the next vblank ---- */
	umdisp_perf_get(d, &p0);
	uint64_t lat[10];
	int nlat = 0, ring_late = 0;
	for (int i = 0; i < 10; i++) {
		after_vblank();
		usleep_ns(30000000ull);
		fill(fb, spx, 100, 100, 64, 64, ++col);
		const uint64_t vc = __atomic_load_n(&S->vblank_count, __ATOMIC_ACQUIRE);
		const uint64_t t0 = now_ns();
		umdisp_notify(d, UMDISP_QUEUE_FRAMEDONE);
		uint64_t tf = 0;
		if (raw_frame(c1, 200, &tf) == 0) {
			lat[nlat++] = tf - t0;
			ring_late += count_passes(vc, 40);   /* the next vblank's frame, not the look's */
		}
		drain(c1, 20);
	}
	umdisp_perf_get(d, &p1);
	qsort(lat, (size_t)nlat, sizeof(lat[0]), cmp_u64);
	const double l50 = nlat ? (double)lat[nlat / 2] / 1e6 : -1, lmax = nlat ? (double)lat[nlat - 1] / 1e6 : -1;
	CHECK(nlat == 10 && !ring_late && l50 < 10 && p1.fd_sent - p0.fd_sent >= 10, "ring in mid-period: %d of 10 "
	      "frames, %d only with the next vblank, ring -> frame p50 %.2f ms max %.2f ms (want p50 < 10), %llu looks "
	      "sent", nlat, ring_late, l50, lmax, (unsigned long long)(p1.fd_sent - p0.fd_sent));
	printf("framedone: a ring in mid-period: ring -> frame at the viewer p50 %.2f ms, max %.2f ms (the vblank: 100 "
	       "ms apart); %llu rings, %llu looks\n", l50, lmax, (unsigned long long)(p1.fd_rings - p0.fd_rings),
	       (unsigned long long)(p1.fd_looks - p0.fd_looks));

	/* ---- no ring: the change waits for the vblank, as before ---- */
	umdisp_perf_get(d, &p0);
	int early = 0, nnr = 0;
	for (int i = 0; i < 5; i++) {
		after_vblank();
		usleep_ns(30000000ull);
		fill(fb, spx, 100, 100, 64, 64, ++col);
		const uint64_t vc = __atomic_load_n(&S->vblank_count, __ATOMIC_ACQUIRE);
		if (raw_frame(c1, 1000, NULL) == 0) {
			nnr++;
			early += !count_passes(vc, 40);
		}
		drain(c1, 20);
	}
	umdisp_perf_get(d, &p1);
	CHECK(nnr == 5 && !early && p1.fd_looks == p0.fd_looks, "no ring: %d of 5 frames, %d before the next vblank, "
	      "%llu looks (want 0)", nnr, early, (unsigned long long)(p1.fd_looks - p0.fd_looks));

	/* ---- a ring, then more drawn without one: the next vblank finds more ---- */
	umdisp_perf_get(d, &p0);
	after_vblank();
	usleep_ns(30000000ull);
	fill(fb, spx, 100, 100, 64, 64, ++col);
	umdisp_notify(d, UMDISP_QUEUE_FRAMEDONE);
	const int more_look = raw_frame(c1, 200, NULL) == 0;
	fill(fb, spx, 300, 200, 32, 32, ++col);
	const int more_vb = raw_frame(c1, 1000, NULL) == 0;
	drain(c1, 150);
	umdisp_perf_get(d, &p1);
	CHECK(more_look && more_vb && p1.fd_more - p0.fd_more == 1, "more after the ring: the look's frame %d, the "
	      "vblank's %d, %llu counted (want 1)", more_look, more_vb, (unsigned long long)(p1.fd_more - p0.fd_more));

	/* ---- a ring, then only the cursor moves: the vblank's frame of the cursor alone is no late write ---- */
	uint32_t *cimg = (uint32_t *)(void *)((uint8_t *)S + S->cursor_offset);
	for (int y = 0; y < 16; y++)
		for (int x = 0; x < 16; x++)
			cimg[y * UMDISP_CURSOR_MAX + x] = 0xffffffffu;
	struct umdisp_plane *cp = &S->planes[UMDISP_PLANE_CURSOR];
	cp->width = 16; cp->height = 16; cp->x = 400; cp->y = 300; cp->format = UMDISP_FMT_ARGB8888; cp->enable = 1;
	__atomic_fetch_add(&cp->req_gen, 1, __ATOMIC_RELEASE);
	drain(c1, 250);                              /* the cursor's own first frame */
	umdisp_perf_get(d, &p0);
	after_vblank();
	usleep_ns(30000000ull);
	fill(fb, spx, 100, 100, 64, 64, ++col);
	umdisp_notify(d, UMDISP_QUEUE_FRAMEDONE);
	const int cur_look = raw_frame(c1, 200, NULL) == 0;
	cp->x += 40;
	__atomic_fetch_add(&cp->req_gen, 1, __ATOMIC_RELEASE);
	const int cur_vb = raw_frame(c1, 1000, NULL) == 0;
	drain(c1, 150);
	umdisp_perf_get(d, &p1);
	CHECK(cur_look && cur_vb && p1.fd_more == p0.fd_more && p1.share_pictures - p0.share_pictures == 1,
	      "the cursor alone after the ring: the look's frame %d, the vblank's %d, %llu counted as more (want 0), "
	      "%llu frames with damage (want 1) of %llu sent", cur_look, cur_vb,
	      (unsigned long long)(p1.fd_more - p0.fd_more), (unsigned long long)(p1.share_pictures - p0.share_pictures),
	      (unsigned long long)(p1.share_frames - p0.share_frames));
	cp->enable = 0;
	__atomic_fetch_add(&cp->req_gen, 1, __ATOMIC_RELEASE);
	drain(c1, 250);

	/* ---- a storm: a ring and a change every 0.2 ms for 100 ms: at most one look per gap ---- */
	umdisp_perf_get(d, &p0);
	const uint64_t s0 = now_ns();
	int nstorm = 0;
	while (now_ns() - s0 < 100000000ull) {
		fill(fb, spx, 400, 300, 8, 8, ++col);
		umdisp_notify(d, UMDISP_QUEUE_FRAMEDONE);
		nstorm++;
		usleep_ns(200000ull);
	}
	const double storm_ms = (double)(now_ns() - s0) / 1e6;
	msleep(20);
	umdisp_perf_get(d, &p1);
	drain(c1, 150);
	const uint64_t looks = p1.fd_looks - p0.fd_looks;
	const uint64_t bound = (uint64_t)(storm_ms / UMDISP_FRAMEDONE_GAP_MS) + 3;
	CHECK(looks >= 10 && looks <= bound, "storm: %d rings in %.1f ms gave %llu looks (want 10 .. %llu)", nstorm,
	      storm_ms, (unsigned long long)looks, (unsigned long long)bound);
	printf("framedone: a storm of %d rings in %.1f ms: %llu looks (at most one per %u ms), cpu %llu us each\n",
	       nstorm, storm_ms, (unsigned long long)looks, UMDISP_FRAMEDONE_GAP_MS,
	       (unsigned long long)(looks ? (p1.fd_cpu_ns - p0.fd_cpu_ns) / looks / 1000 : 0));

	/* ---- the viewer leaves: the bit clear, UMDISP_IRQ_FLAGS raised, rings only counted ---- */
	__atomic_store_n(&S->irq_status, 0, __ATOMIC_RELEASE);
	const uint64_t irq1 = __atomic_load_n(&nirq, __ATOMIC_ACQUIRE);
	close(c1);
	const int lok = irq_after(irq1, 1000, &ihf, &ist);
	CHECK(lok && !(ihf & UMDISP_HOST_VIEWER) && (ist & UMDISP_IRQ_FLAGS), "the viewer left: %s, host_flags %#x "
	      "irq_status %#x at it (want an interrupt, the bit clear and UMDISP_IRQ_FLAGS)", lok ? "an interrupt" : "none",
	      ihf, ist);
	msleep(150);
	umdisp_perf_get(d, &p0);
	for (int i = 0; i < 10; i++) {
		fill(fb, spx, 100, 100, 64, 64, ++col);
		umdisp_notify(d, UMDISP_QUEUE_FRAMEDONE);
		msleep(3);
	}
	msleep(300);
	umdisp_perf_get(d, &p1);
	CHECK(p1.fd_ignored - p0.fd_ignored == 10 && p1.fd_looks == p0.fd_looks, "after the viewer left: %llu rings "
	      "only counted (want 10), %llu looks (want 0)", (unsigned long long)(p1.fd_ignored - p0.fd_ignored),
	      (unsigned long long)(p1.fd_looks - p0.fd_looks));

	/* ---- one comes back: the looks start again ---- */
	c1 = raw_connect(sock);
	CHECK(c1 >= 0 && raw_frame(c1, 3000, NULL) == 0 && flags_become(UMDISP_HOST_VIEWER, 1, 1000), "a viewer "
	      "again: host_flags %#x", S->host_flags);
	if (c1 < 0)
		return 1;
	drain(c1, 250);
	after_vblank();
	usleep_ns(30000000ull);
	fill(fb, spx, 100, 100, 64, 64, ++col);
	const uint64_t vcb = __atomic_load_n(&S->vblank_count, __ATOMIC_ACQUIRE);
	const uint64_t tb = now_ns();
	umdisp_perf_get(d, &p0);
	umdisp_notify(d, UMDISP_QUEUE_FRAMEDONE);
	uint64_t tbf = 0;
	const int bgot = raw_frame(c1, 200, &tbf) == 0, bvbl = bgot && count_passes(vcb, 40);
	umdisp_perf_get(d, &p1);
	/* what the look is for: the ring's frame before the next vblank, sent by the look */
	CHECK(bgot && !bvbl && p1.fd_sent > p0.fd_sent, "a viewer again: the ring's frame after %.2f ms, %s, %llu sent "
	      "by a look (want it before the next vblank, sent by a look)", bgot ? (double)(tbf - tb) / 1e6 : -1.0,
	      bvbl ? "with a vblank" : "between vblanks", (unsigned long long)(p1.fd_sent - p0.fd_sent));
	CHECK(p1.fd_flips == 3, "%llu viewer bit changes (want 3: on, off, on)", (unsigned long long)p1.fd_flips);
	close(c1);
	umdisp_destroy(d);
	printf("framedone: %s (%d failures)\n", fails ? "FAILED" : "ok", fails);
	return fails ? 1 : 0;
}
