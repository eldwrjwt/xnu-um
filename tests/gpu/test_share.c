/*
 * P0 zero-copy scanout test (host only, no guest): a memfd stands in for guest RAM, display0 runs its vsync thread
 * with share= and png=, and umview (--vk --verify, lavapipe) imports the framebuffer in place and checks every frame
 * against guest memory. The writer draws moving rectangles and a cursor; afterwards the display's cost counters must
 * show 0 bytes copied by the host, damage smaller than the screen, and ACKed latency.
 *
 * Usage: test_share OUTDIR UMVIEW [--check]
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#define _GNU_SOURCE
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "umdisplay.h"

static int fails;
#define CHECK(c, ...) do { if (!(c)) { fails++; printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

#define RAM_BASE 0x80000000ull
#define RAM_SIZE (64ull << 20)
#define SHM_OFF  (40ull << 20)
static uint8_t *ram;

static void *p2h(void *ctx, uint64_t pa, uint64_t len)
{
	(void)ctx;
	return pa >= RAM_BASE && len <= RAM_SIZE && pa - RAM_BASE <= RAM_SIZE - len ? ram + (pa - RAM_BASE) : NULL;
}
static void noirq(void *ctx) { (void)ctx; }

/* stand-in for the runtime's write tracking (umdev_env.dirty_pages): the test queues the runs it wrote */
static int fake_on;
static uint64_t fake_pa, fake_len;
static int fake_dirty(void *ctx, uint64_t pa, uint64_t len, void (*cb)(void *, uint64_t, uint64_t), void *arg)
{
	(void)ctx;
	if (!__atomic_load_n(&fake_on, __ATOMIC_ACQUIRE))
		return -1;
	uint64_t l = __atomic_exchange_n(&fake_len, 0, __ATOMIC_ACQ_REL);
	if (l && fake_pa >= pa && fake_pa + l <= pa + len)
		cb(arg, fake_pa, l);
	return 0;
}

static void msleep(int ms)
{
	struct timespec ts = { ms / 1000, (long)(ms % 1000) * 1000000 };
	nanosleep(&ts, NULL);
}

static void fill(uint32_t *fb, uint32_t stride_px, int x0, int y0, int w, int h, uint32_t v)
{
	for (int y = y0; y < y0 + h; y++)
		for (int x = x0; x < x0 + w; x++)
			fb[(size_t)y * stride_px + x] = v;
}

int main(int argc, char **argv)
{
	if (argc < 3) {
		fprintf(stderr, "usage: test_share OUTDIR UMVIEW [--check]\n");
		return 2;
	}
	const char *out = argv[1], *umview = argv[2];
	int cpu_check = argc > 3 && !strcmp(argv[3], "--check");
	int fd = memfd_create("test-ram", 0);
	if (fd < 0 || ftruncate(fd, (off_t)RAM_SIZE))
		return 2;
	ram = mmap(NULL, RAM_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	if (ram == MAP_FAILED)
		return 2;

	/* a fresh directory per run: the display never unlinks its socket path, and container PIDs repeat */
	char run[256], sock[300], png[300];
	mkdir(out, 0755);
	snprintf(run, sizeof(run), "%s/share-XXXXXX", out);
	if (!mkdtemp(run))
		return 2;
	snprintf(sock, sizeof(sock), "%s/s.sock", run);
	snprintf(png, sizeof(png), "%s/png", run);
	mkdir(png, 0755);

	enum { W = 640, H = 400 };
	struct umdisp_config dc;
	memset(&dc, 0, sizeof(dc));
	dc.nmodes = 1;
	dc.modes[0] = (struct umdisp_mode){ W, H, 60000, UMDISP_MODE_PREFERRED };
	dc.vsync_thread = 1;
	dc.png_dir = png;
	dc.png_interval_ms = 200;
	dc.share_path = sock;
	uint64_t dsz = umdisp_shm_size(&dc);
	struct umdev_env de = { .shm = ram + SHM_OFF, .shm_size = dsz, .shm_pa = RAM_BASE + SHM_OFF, .pa_to_hva = p2h,
	                        .ram_fd = fd, .ram_phys_base = RAM_BASE, .ram_size = RAM_SIZE, .raise_irq = noirq,
	                        .dirty_pages = fake_dirty };
	struct umdisp_dev *d = NULL;
	CHECK(umdisp_create(&de, &dc, &d) == 0, "umdisp_create");
	if (!d)
		return 1;
	struct umdisp_shm *s = (struct umdisp_shm *)(ram + SHM_OFF);
	uint32_t *fb = (uint32_t *)(void *)((uint8_t *)s + s->fb_offset);
	uint32_t spx = s->planes[0].stride / 4;
	fill(fb, spx, 0, 0, W, H, 0x00203040);

	/* cursor: 16x16 opaque white, at (100,100) */
	uint32_t *cur = (uint32_t *)(void *)((uint8_t *)s + s->cursor_offset);
	for (int y = 0; y < 16; y++)
		for (int x = 0; x < 16; x++)
			cur[y * UMDISP_CURSOR_MAX + x] = 0xffffffffu;
	struct umdisp_plane *c = &s->planes[UMDISP_PLANE_CURSOR];
	c->width = 16; c->height = 16; c->x = 100; c->y = 100; c->format = UMDISP_FMT_ARGB8888; c->enable = 1;
	__atomic_fetch_add(&c->req_gen, 1, __ATOMIC_RELEASE);

	enum { STEPS = 20 };
	char nframes[16];
	snprintf(nframes, sizeof(nframes), "%d", STEPS + 1);
	pid_t pid = fork();
	if (pid == 0) {
		if (cpu_check)
			execl(umview, umview, "--check", "--quiet", "--frames", nframes, sock, (char *)NULL);
		else
			execl(umview, umview, "--vk", "--verify", "--quiet", "--frames", nframes, sock, (char *)NULL);
		_exit(127);
	}
	/* wait for the viewer's first (full) frame */
	struct umdisp_perf p;
	for (int i = 0; i < 300; i++) {
		umdisp_perf_get(d, &p);
		if (p.lat_n >= 1 && p.lat_n == p.share_frames)
			break;
		msleep(20);
	}
	CHECK(p.share_frames >= 1, "first share frame (frames %llu)", (unsigned long long)p.share_frames);
	uint64_t px_first = p.damage_px;
	/* STEPS moves of a 64x48 box; wait for each frame to be acked and the screen to be quiet, so the viewer's
	   --verify never races the writer */
	for (int i = 0; i < STEPS; i++) {
		uint64_t f0 = p.share_frames;
		int bx = 20 + i * 24, by = 40 + (i % 5) * 50;
		fill(fb, spx, bx, by, 64, 48, 0x00ff0000u | (uint32_t)(i * 12) << 8);
		for (int k = 0; k < 300; k++) {
			umdisp_perf_get(d, &p);
			if (p.share_frames > f0 && p.lat_n == p.share_frames)
				break;
			msleep(5);
		}
		msleep(40);
		umdisp_perf_get(d, &p);
	}
	int st = 0;
	waitpid(pid, &st, 0);
	CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 0, "umview exit status %d", WIFEXITED(st) ? WEXITSTATUS(st) : -1);
	umdisp_perf_get(d, &p);
	uint64_t avg_px = p.share_frames > 1 ? (p.damage_px - px_first) / (p.share_frames - 1) : 0;
	printf("share: frames %llu (busy %llu), first frame %llu px, then avg damage %llu px of %d, host copy %llu B, "
	       "scan %llu B/frame, viewer upload avg %llu B, vblank->acked avg %llu us max %llu us, host cpu/frame %llu us, "
	       "png %llu\n",
	       (unsigned long long)p.share_frames, (unsigned long long)p.share_busy, (unsigned long long)px_first,
	       (unsigned long long)avg_px, W * H, (unsigned long long)p.copy_bytes,
	       (unsigned long long)(p.consumed ? p.scan_bytes / p.consumed : 0),
	       (unsigned long long)(p.share_frames ? p.viewer_upload_bytes / p.share_frames : 0),
	       (unsigned long long)(p.lat_n ? p.lat_sum_ns / p.lat_n / 1000 : 0), (unsigned long long)(p.lat_max_ns / 1000),
	       (unsigned long long)(p.consumed ? p.cpu_ns / p.consumed / 1000 : 0),
	       (unsigned long long)umdisp_frames_written(d));
	CHECK(p.share_frames >= STEPS + 1, "share frames %llu", (unsigned long long)p.share_frames);
	CHECK(p.copy_bytes == 0, "host copied %llu bytes (PNG + share must read in place)", (unsigned long long)p.copy_bytes);
	CHECK(px_first == (uint64_t)W * H, "first frame is full damage (%llu)", (unsigned long long)px_first);
	CHECK(avg_px > 0 && avg_px <= 128 * 128 * 2, "damage per move %llu px (box 64x48 -> at most 4 tiles)",
	      (unsigned long long)avg_px);
	CHECK(umdisp_frames_written(d) >= 1, "png written in place");

	/* guest-reported damage: the host stops scanning and uses the ring */
	s->damage.guest_reports = 1;
	uint64_t scan0 = p.scan_bytes, f0 = p.share_frames, g0 = p.guest_damage_rects;
	fill(fb, spx, 300, 300, 10, 10, 0x0000ff00);
	uint32_t hd = s->damage.head;
	s->damage.ring[hd % UMDISP_DAMAGE_RING] = (struct umdisp_rect){ 300, 300, 310, 310 };
	__atomic_store_n(&s->damage.head, hd + 1, __ATOMIC_RELEASE);
	msleep(600);   /* the viewer is gone: the ring is drained at the next PNG check (200 ms) */
	umdisp_perf_get(d, &p);
	CHECK(p.guest_damage_rects == g0 + 1, "guest damage rect consumed (%llu)", (unsigned long long)p.guest_damage_rects);
	CHECK(p.scan_bytes == scan0, "no host scan with guest damage (%llu more bytes)",
	      (unsigned long long)(p.scan_bytes - scan0));
	(void)f0;   /* the viewer has exited: frames are not sent any more, the ring is still drained */

	/* runtime write tracking: only the reported tile rows are hashed (plus the slow safety band), never a frame */
	s->damage.guest_reports = 0;
	__atomic_store_n(&fake_on, 1, __ATOMIC_RELEASE);
	msleep(600);
	umdisp_perf_get(d, &p);
	uint64_t scan1 = p.scan_bytes, runs1 = p.tracked_runs, png1 = umdisp_frames_written(d);
	fill(fb, spx, 10, 50, 30, 10, 0x000000ffu);
	fake_pa = RAM_BASE + SHM_OFF + s->fb_offset + 50ull * s->planes[0].stride;
	__atomic_store_n(&fake_len, 10ull * s->planes[0].stride, __ATOMIC_RELEASE);
	msleep(600);
	umdisp_perf_get(d, &p);
	CHECK(p.tracked_runs == runs1 + 1, "tracked run consumed (%llu)", (unsigned long long)(p.tracked_runs - runs1));
	CHECK(p.scan_bytes - scan1 < (uint64_t)s->planes[0].stride * s->planes[0].height / 2,
	      "no frame scan with write tracking (%llu bytes)", (unsigned long long)(p.scan_bytes - scan1));
	CHECK(umdisp_frames_written(d) == png1 + 1, "png for the tracked change (%llu)",
	      (unsigned long long)(umdisp_frames_written(d) - png1));
	printf("tracking: idle + 1 change: %llu tracked frames, %llu scanned bytes (written tile rows + safety bands), 1 png\n",
	       (unsigned long long)p.tracked_frames, (unsigned long long)(p.scan_bytes - scan1));

	/* a write the tracker does not see (the guest kernel's, as UMIOMFB's conversions), reported in the ring with
	   guest_reports = 0: its rows are hashed again at the next PNG check, long before the safety band comes round;
	   a report of rows that did not change makes no PNG */
	uint64_t g1 = p.guest_damage_rects, pngk = umdisp_frames_written(d);
	fill(fb, spx, 20, H - 20, 40, 10, 0x00ff00ffu);
	hd = s->damage.head;
	s->damage.ring[hd % UMDISP_DAMAGE_RING] = (struct umdisp_rect){ 0, 0, W, H };
	__atomic_store_n(&s->damage.head, hd + 1, __ATOMIC_RELEASE);
	msleep(250);
	umdisp_perf_get(d, &p);
	CHECK(p.guest_damage_rects == g1 + 1, "untracked write's report consumed (%llu)",
	      (unsigned long long)(p.guest_damage_rects - g1));
	CHECK(umdisp_frames_written(d) == pngk + 1, "png for the reported untracked write (%llu)",
	      (unsigned long long)(umdisp_frames_written(d) - pngk));
	hd = s->damage.head;
	s->damage.ring[hd % UMDISP_DAMAGE_RING] = (struct umdisp_rect){ 0, 0, W, H };
	__atomic_store_n(&s->damage.head, hd + 1, __ATOMIC_RELEASE);
	msleep(250);
	CHECK(umdisp_frames_written(d) == pngk + 1, "no png for a report of unchanged rows (%llu)",
	      (unsigned long long)(umdisp_frames_written(d) - pngk));
	umdisp_destroy(d);

	/* idle backoff: a PNG change check every vblank (60 Hz) is the only consumer, no write tracking. After 1 s idle
	   each vblank hashes a quarter of the rows; a change is still found (within 4 vblanks) and gets its PNG. */
	__atomic_store_n(&fake_on, 0, __ATOMIC_RELEASE);
	char png2[320];
	snprintf(png2, sizeof(png2), "%s-idle", png);
	mkdir(png2, 0755);
	dc.png_dir = png2;
	dc.png_interval_ms = 1;   /* due every vblank */
	dc.share_path = NULL;
	d = NULL;
	CHECK(umdisp_create(&de, &dc, &d) == 0, "umdisp_create (idle)");
	if (!d)
		return 1;
	fill(fb, spx, 0, 0, W, H, 0x00405060);
	msleep(1600);
	umdisp_perf_get(d, &p);
	uint64_t c0 = p.consumed, sb0 = p.scan_bytes, bs0 = p.band_scans, pn0 = umdisp_frames_written(d);
	msleep(1000);
	umdisp_perf_get(d, &p);
	uint64_t dc_ = p.consumed - c0, per = dc_ ? (p.scan_bytes - sb0) / dc_ : 0;
	CHECK(dc_ >= 30 && p.band_scans - bs0 == dc_, "idle vblanks %llu, band scans %llu", (unsigned long long)dc_,
	      (unsigned long long)(p.band_scans - bs0));
	CHECK(per <= (uint64_t)W * H * 4 / 4 + (uint64_t)W * 64 * 4, "idle scan %llu B/vblank (frame %d B)",
	      (unsigned long long)per, W * H * 4);
	CHECK(umdisp_frames_written(d) == pn0, "no png while idle");
	fill(fb, spx, 500, 350, 20, 20, 0x00ffffff);   /* bottom band: found by the band scan, not a full one */
	msleep(250);
	umdisp_perf_get(d, &p);
	CHECK(umdisp_frames_written(d) == pn0 + 1, "png for the idle change (%llu)",
	      (unsigned long long)(umdisp_frames_written(d) - pn0));
	printf("idle backoff: %llu vblanks, scan %llu B/vblank of %d (%.0f%%), change found and encoded\n",
	       (unsigned long long)dc_, (unsigned long long)per, W * H * 4, 100.0 * (double)per / (W * H * 4));
	umdisp_destroy(d);

	/* umshare v2: a PAGES primary from 3 out-of-order RAM pieces (a scattered IOSurface). The host scans it out through
	   its remapped view and sends the segment list once per list; the viewer remaps the same pages and checks every
	   frame against them (--vk --verify). A list change mid-run must reach the viewer as a new list. */
	{
		char sock2[320], vout[320];
		snprintf(sock2, sizeof(sock2), "%s/s2.sock", run);
		snprintf(vout, sizeof(vout), "%s/umview-pages.txt", run);
		dc.png_dir = NULL;
		dc.share_path = sock2;
		d = NULL;
		CHECK(umdisp_create(&de, &dc, &d) == 0, "umdisp_create (pages)");
		if (!d)
			return 1;
		const uint64_t pg = 4096, A = RAM_BASE + (12ull << 20), B = RAM_BASE + (8ull << 20), C = RAM_BASE + (10ull << 20);
		struct umdisp_seg *sgt = (struct umdisp_seg *)(void *)((uint8_t *)s + s->sg_offset);
		sgt[0] = (struct umdisp_seg){ A, 100 * pg };
		sgt[1] = (struct umdisp_seg){ B, 100 * pg };
		sgt[2] = (struct umdisp_seg){ C, 50 * pg };   /* 250 pages = W * H * 4 */
		uint32_t *pc[3] = { p2h(NULL, A, 100 * pg), p2h(NULL, B, 100 * pg), p2h(NULL, C, 50 * pg) };
		const uint32_t per_piece = 100 * 1024;   /* words in pieces 0 and 1 */
#define PIX(i) (pc[(i) / per_piece][(i) % per_piece])
		for (uint32_t i = 0; i < (uint32_t)(W * H); i++)
			PIX(i) = 0x00102030u + i;
		c->enable = 0;
		__atomic_fetch_add(&c->req_gen, 1, __ATOMIC_RELEASE);
		struct umdisp_plane *pr = &s->planes[0];
		pr->src_kind = UMDISP_SRC_PAGES; pr->src = 0; pr->sg_count = 3;
		pr->width = W; pr->height = H; pr->stride = W * 4; pr->format = UMDISP_FMT_XRGB8888; pr->enable = 1;
		__atomic_fetch_add(&pr->req_gen, 1, __ATOMIC_RELEASE);
		enum { MOVES = 4 };
		char nf[16];
		snprintf(nf, sizeof(nf), "%d", MOVES + 2);
		pid_t vp = fork();
		if (vp == 0) {
			if (!freopen(vout, "w", stdout))
				_exit(126);
			if (cpu_check)
				execl(umview, umview, "--check", "--quiet", "--frames", nf, sock2, (char *)NULL);
			else
				execl(umview, umview, "--vk", "--verify", "--quiet", "--frames", nf, sock2, (char *)NULL);
			_exit(127);
		}
		struct umdisp_perf q0, q;
		umdisp_perf_get(d, &q0);
		for (int i = 0; i < 300; i++) {
			umdisp_perf_get(d, &q);
			if (q.lat_n >= 1 && q.lat_n == q.share_frames)
				break;
			msleep(20);
		}
		for (int m = 0; m <= MOVES; m++) {
			uint64_t f0 = q.share_frames;
			if (m < MOVES) {
				for (uint32_t y = 0; y < 32; y++)   /* a 64x32 box, crossing piece boundaries for m >= 2 */
					for (uint32_t x = 0; x < 64; x++)
						PIX((uint32_t)(40 + m * 80 + y) * W + 100 + x) = 0x00ff0000u | (uint32_t)m << 8;
			} else {
				sgt[1] = (struct umdisp_seg){ B + 100 * pg, 100 * pg };   /* a new list: piece 1 elsewhere */
				__atomic_fetch_add(&pr->req_gen, 1, __ATOMIC_RELEASE);
			}
			for (int k = 0; k < 300; k++) {
				umdisp_perf_get(d, &q);
				if (q.share_frames > f0 && q.lat_n == q.share_frames)
					break;
				msleep(5);
			}
			msleep(40);
		}
#undef PIX
		int vst = 0;
		waitpid(vp, &vst, 0);
		umdisp_perf_get(d, &q);
		char line[256] = "";
		FILE *vf = fopen(vout, "r");
		while (vf && fgets(line, sizeof(line), vf))
			if (strstr(line, "segment lists"))
				break;
		if (vf)
			fclose(vf);
		printf("share v2 pages: frames %llu, host copy %llu B, host remaps %llu, viewer upload %llu B; viewer: %s",
		       (unsigned long long)(q.share_frames - q0.share_frames), (unsigned long long)(q.copy_bytes - q0.copy_bytes),
		       (unsigned long long)(q.pages_remaps - q0.pages_remaps),
		       (unsigned long long)(q.viewer_upload_bytes - q0.viewer_upload_bytes), line[0] ? line : "(no segment line)\n");
		CHECK(WIFEXITED(vst) && WEXITSTATUS(vst) == 0, "umview (pages) exit status %d", WIFEXITED(vst) ? WEXITSTATUS(vst) : -1);
		CHECK(q.share_frames - q0.share_frames >= MOVES + 2, "pages share frames %llu",
		      (unsigned long long)(q.share_frames - q0.share_frames));
		CHECK(q.copy_bytes == q0.copy_bytes, "pages scanout copied %llu B", (unsigned long long)(q.copy_bytes - q0.copy_bytes));
		CHECK(q.pages_remaps - q0.pages_remaps == 2, "host remaps %llu (want 2: initial list + new list)",
		      (unsigned long long)(q.pages_remaps - q0.pages_remaps));
		CHECK(q.viewer_upload_bytes > q0.viewer_upload_bytes, "the viewer got pixels");
		CHECK(strstr(line, "2 views built") != NULL, "viewer built 2 views");
		umdisp_destroy(d);
	}
	printf("%s\n", fails ? "test_share: FAILED" : "test_share: ok");
	return fails ? 1 : 0;
}
