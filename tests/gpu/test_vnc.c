/*
 * RFB viewer socket test (host only, no guest): a memfd stands in for guest RAM, display0 runs its vsync thread with
 * vnc=PATH, and input0 is a real umin ring whose events this program consumes (as the guest would) and prints.
 * The "guest" draws a moving square, a fixed colour bar and a 16x16 cursor that follows the injected pointer.
 *
 *   test_vnc OUTDIR SECONDS [still]   serve OUTDIR/vnc-XXXXXX/view.sock (dir 0700) for SECONDS, then print the
 *                               input events received and the display's vnc counters. still: the square does not
 *                               move (two clients with different encodings then must decode the same picture)
 *   test_vnc OUTDIR SECONDS clip   as still, and the "guest" runs the clipboard agent's side of dev_display.h 1.2:
 *                               it prints every text the host puts into buffer [0] ("clip-in LEN: escaped"), and 1 s
 *                               after each client connects (clip.enabled 0 -> 1) it writes CLIP_GUEST_TEXT to [1]
 *   test_vnc OUTDIR SECONDS resize   as still, with resizemax 1280x800, and the "guest" acts like WindowServer on a
 *                               connect change: on UMDISP_IRQ_HOTPLUG it sets the preferred mode (cur_mode, mode_gen,
 *                               primary plane) and prints "guest: mode WxH", except a preferred width of 1000, which it
 *                               keeps out of ("guest: keeps WxH, refuses 1000xH": the host's answer times out), and a
 *                               width of 1104, which it takes and leaves again 1.5 s later ("guest: back to WxH", as
 *                               macOS 26's CoreDisplay does without a display pipe)
 *   test_vnc OUTDIR SECONDS noresize   as still with resize off (resize=0; the host default is on)
 * The screen also has a gradient, a noise block and two-colour "text" so ZRLE uses each of its tile kinds.
 *   test_vnc OUTDIR --policy    socket policy checks only: a 0755 directory and an existing path are refused,
 *                               the socket is created mode 0600
 *
 * The client side is tests/gpu/vnc_client.py (run it against the printed path while this serves).
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#define _GNU_SOURCE
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "../../host/backends/display/umdisplay.h"

static int fails;
#define CHECK(c, ...) do { if (!(c)) { fails++; printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

#define RAM_BASE 0x80000000ull
#define RAM_SIZE (64ull << 20)
#define SHM_OFF  (40ull << 20)
#define IN_OFF   (60ull << 20)
static uint8_t *ram;

static void *p2h(void *ctx, uint64_t pa, uint64_t len)
{
	(void)ctx;
	return pa >= RAM_BASE && len <= RAM_SIZE && pa - RAM_BASE <= RAM_SIZE - len ? ram + (pa - RAM_BASE) : NULL;
}
static void noirq(void *ctx) { (void)ctx; }

#define CLIP_GUEST_TEXT "Gr\xc3\xbc\xc3\x9f\x65 \xe2\x82\xac 5\nline2 \xe6\x97\xa5\xe6\x9c\xac"   /* "Grüße € 5\nline2 日本" */

/* the guest agent's side of dev_display.h 1.2 (what drivers/UMDisplay's user client does in the kernel) */
static void clip_guest(struct umdisp_shm *s, int t, int *was_on, int *write_at, uint32_t *hseq)
{
	struct umdisp_clip *c = &s->clip;
	if (!c->size)
		return;
	uint8_t *b = (uint8_t *)s + c->offset;
	uint32_t q = __atomic_load_n(&c->host_seq, __ATOMIC_ACQUIRE);
	if (q != *hseq && !(q & 1u)) {
		uint32_t n = c->host_len;
		static uint8_t tmp[UMDISP_CLIP_MAX];
		if (n <= c->size) {
			memcpy(tmp, b, n);
			__atomic_thread_fence(__ATOMIC_ACQUIRE);
			if (__atomic_load_n(&c->host_seq, __ATOMIC_RELAXED) == q) {
				*hseq = q;
				printf("clip-in %u: ", n);
				for (uint32_t i = 0; i < n && i < 200; i++)
					printf(tmp[i] >= 0x20 && tmp[i] < 0x7f && tmp[i] != '\\' ? "%c" : "\\x%02x", tmp[i]);
				printf("\n");
			}
		}
	}
	int on = (int)__atomic_load_n(&c->enabled, __ATOMIC_ACQUIRE);
	if (on && !*was_on)
		*write_at = t + 10;
	*was_on = on;
	if (t == *write_at) {
		uint32_t g = c->guest_seq;
		__atomic_store_n(&c->guest_seq, g | 1u, __ATOMIC_RELAXED);
		__atomic_thread_fence(__ATOMIC_RELEASE);
		memcpy(b + c->size, CLIP_GUEST_TEXT, sizeof(CLIP_GUEST_TEXT) - 1);
		c->guest_len = sizeof(CLIP_GUEST_TEXT) - 1;
		__atomic_store_n(&c->guest_seq, (g | 1u) + 1u, __ATOMIC_RELEASE);
		printf("clip-out %zu\n", sizeof(CLIP_GUEST_TEXT) - 1);
	}
}

static void msleep(int ms)
{
	struct timespec ts = { ms / 1000, (long)(ms % 1000) * 1000000 };
	nanosleep(&ts, NULL);
}

static void fill(uint32_t *fb, uint32_t spx, int x0, int y0, int w, int h, uint32_t v)
{
	for (int y = y0; y < y0 + h; y++)
		for (int x = x0; x < x0 + w; x++)
			fb[(size_t)y * spx + x] = v;
}

static int policy(const char *out)
{
	char dir[300], sock[340];
	struct umdisp_vnc *v = NULL;
	snprintf(dir, sizeof(dir), "%s/vncpol-XXXXXX", out);
	if (!mkdtemp(dir))
		return 2;
	chmod(dir, 0755);
	snprintf(sock, sizeof(sock), "%s/view.sock", dir);
	int r = umdisp_vnc_open(sock, &v);
	CHECK(r == -EPERM, "0755 directory must be refused (got %d)", r);
	chmod(dir, 0700);
	r = umdisp_vnc_open(sock, &v);
	CHECK(r == 0, "0700 directory must work (got %d)", r);
	struct stat st;
	CHECK(stat(sock, &st) == 0 && S_ISSOCK(st.st_mode) && (st.st_mode & 0777) == 0600, "socket mode %o",
	      (unsigned)(st.st_mode & 0777));
	struct umdisp_vnc *v2 = NULL;
	int r2 = umdisp_vnc_open(sock, &v2);
	CHECK(r2 == -EADDRINUSE, "an existing path must be refused (got %d)", r2);
	umdisp_vnc_close(v);
	snprintf(sock, sizeof(sock), "%s/nodir/view.sock", dir);
	CHECK(umdisp_vnc_open(sock, &v2) == -ENOENT, "missing directory");
	printf("%s: vnc socket policy (0700 dir, 0600 socket, no reuse)\n", fails ? "FAIL" : "PASS");
	return fails != 0;
}

int main(int argc, char **argv)
{
	if (argc < 3) {
		fprintf(stderr, "usage: test_vnc OUTDIR SECONDS | --policy\n");
		return 2;
	}
	const char *out = argv[1];
	mkdir(out, 0755);
	if (!strcmp(argv[2], "--policy"))
		return policy(out);
	int secs = atoi(argv[2]);
	int fd = memfd_create("test-ram", 0);
	if (fd < 0 || ftruncate(fd, (off_t)RAM_SIZE))
		return 2;
	ram = mmap(NULL, RAM_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	if (ram == MAP_FAILED)
		return 2;
	char run[256], sock[300];
	snprintf(run, sizeof(run), "%s/vnc-XXXXXX", out);
	if (!mkdtemp(run))   /* mode 0700 */
		return 2;
	snprintf(sock, sizeof(sock), "%s/view.sock", run);

	struct umin_dev *in = NULL;
	struct umdev_env ie = { .shm = ram + IN_OFF, .shm_size = umin_shm_size(256), .shm_pa = RAM_BASE + IN_OFF,
	                        .pa_to_hva = p2h, .ram_fd = fd, .ram_phys_base = RAM_BASE, .ram_size = RAM_SIZE,
	                        .raise_irq = noirq };
	CHECK(umin_create(&ie, 256, 1, &in) == 0, "umin_create");
	struct umin_shm *is = (struct umin_shm *)(ram + IN_OFF);
	struct umin_event *iev = (struct umin_event *)(void *)((uint8_t *)is + is->ev_offset);

	enum { W = 640, H = 400 };
	struct umdisp_config dc;
	memset(&dc, 0, sizeof(dc));
	dc.nmodes = 1;
	dc.modes[0] = (struct umdisp_mode){ W, H, 60000, UMDISP_MODE_PREFERRED };
	dc.vsync_thread = 1;
	dc.vnc_path = sock;
	dc.input = in;
	dc.perf_log_ms = 2000;
	int rsz = argc > 3 && !strcmp(argv[3], "resize");
	int norsz = argc > 3 && !strcmp(argv[3], "noresize");
	dc.resize = rsz;
	if (rsz)                     /* a second static mode: a size the host already has is reused, not added again */
		dc.modes[dc.nmodes++] = (struct umdisp_mode){ 800, 600, 60000, 0 };
	dc.resize_max_w = 1280;
	dc.resize_max_h = 800;
	dc.resize_wait_ms = 10000;   /* check-resize's timeout cases */
	uint64_t dsz = umdisp_shm_size(&dc);
	struct umdev_env de = { .shm = ram + SHM_OFF, .shm_size = dsz, .shm_pa = RAM_BASE + SHM_OFF, .pa_to_hva = p2h,
	                        .ram_fd = fd, .ram_phys_base = RAM_BASE, .ram_size = RAM_SIZE, .raise_irq = noirq };
	struct umdisp_dev *d = NULL;
	CHECK(umdisp_create(&de, &dc, &d) == 0, "umdisp_create");
	if (!d)
		return 1;
	umdisp_set_input(d, in);
	struct umdisp_shm *s = (struct umdisp_shm *)(ram + SHM_OFF);
	uint32_t *fb = (uint32_t *)(void *)((uint8_t *)s + s->fb_offset);
	uint32_t spx = s->planes[0].stride / 4;
	fill(fb, spx, 0, 0, W, H, 0x00203040);
	fill(fb, spx, 0, 0, W, 40, 0x00c0c0c0);                 /* menu bar */
	for (int i = 0; i < 8; i++)                             /* colour bars: r, g, b, ... */
		fill(fb, spx, 40 + i * 70, 300, 60, 60, (i & 1 ? 0xff0000 : 0) | (i & 2 ? 0x00ff00 : 0) | (i & 4 ? 0x0000ff : 0));
	uint32_t rnd = 12345;
	for (int y = 200; y < 280; y++)                         /* gradient (many colours), noise, "text" (2 colours) */
		for (int x = 0; x < W; x++) {
			rnd = rnd * 1103515245u + 12345u;
			uint32_t v = x < 300 ? (uint32_t)(x * 255 / 300) << 16 | (uint32_t)((y - 200) * 3) << 8 | 0x40
			           : x < 420 ? rnd >> 8 & 0xffffff
			           : (((x / 3) ^ (y / 5)) & 1) ? 0x00101010 : 0x00f0f0f0;
			fb[(size_t)y * spx + x] = v;
		}
	uint32_t *cur = (uint32_t *)(void *)((uint8_t *)s + s->cursor_offset);
	for (int y = 0; y < 16; y++)
		for (int x = 0; x < 16; x++)
			cur[y * UMDISP_CURSOR_MAX + x] = x <= y ? 0xff000000u | (x == y || x == 0 ? 0xffffff : 0) : 0;
	struct umdisp_plane *c = &s->planes[UMDISP_PLANE_CURSOR];
	c->width = 16; c->height = 16; c->x = 100; c->y = 100; c->format = UMDISP_FMT_ARGB8888; c->enable = 1;
	__atomic_fetch_add(&c->req_gen, 1, __ATOMIC_RELEASE);
	printf("serving %s for %d s\n", sock, secs);
	fflush(stdout);

	/* "guest": a square moving every 100 ms, the cursor following ABS input, events printed */
	int keys = 0, buttons = 0, abs = 0, scrolls = 0;
	char typed[256];
	size_t nt = 0;
	int clip = argc > 3 && !strcmp(argv[3], "clip");
	int still = clip || rsz || norsz || (argc > 3 && !strcmp(argv[3], "still"));
	int clip_was_on = 0, clip_write_at = -1;
	uint32_t clip_hseq = 0;
	int revert_at = -1;
	uint32_t revert_to = 0;
	printf("clipboard: %s (offset %#x, %u B per direction)\n", s->clip.size ? "on" : "off", s->clip.offset, s->clip.size);
	printf("modes: %u, max %ux%u, fb %u B, host_flags %#x\n", s->nmodes, s->max_width, s->max_height, s->fb_size,
	       s->host_flags);
	for (int t = 0; t < secs * 10; t++) {
		int x = 40 + (still ? 0 : (t * 8) % (W - 120));
		fill(fb, spx, 0, 120, W, 64, 0x00203040);
		fill(fb, spx, x, 120, 64, 64, 0x00ffcc00);
		uint32_t head = __atomic_load_n(&is->head, __ATOMIC_ACQUIRE);
		while (is->tail != head) {
			struct umin_event e = iev[is->tail & (is->nevents - 1)];
			switch (e.type) {
			case UMIN_EV_KEY:
				keys++;
				printf("key %#x %s\n", e.code, e.value ? "down" : "up");
				if (e.value && nt + 1 < sizeof(typed))
					typed[nt++] = (char)('A' + (e.code & 0x3f) % 26);
				break;
			case UMIN_EV_BUTTON: buttons++; printf("button %u %d\n", e.code, e.value); break;
			case UMIN_EV_ABS:
				abs++;
				c->x = e.x; c->y = e.y;
				__atomic_fetch_add(&c->req_gen, 1, __ATOMIC_RELEASE);
				break;
			case UMIN_EV_SCROLL: scrolls++; printf("scroll %d %d\n", e.x, e.y); break;
			case UMIN_EV_RESET: printf("reset\n"); break;
			default: break;
			}
			__atomic_store_n(&is->tail, is->tail + 1, __ATOMIC_RELEASE);
		}
		__atomic_fetch_add(&s->planes[0].req_gen, 0, __ATOMIC_RELEASE);
		if (clip)
			clip_guest(s, t, &clip_was_on, &clip_write_at, &clip_hseq);
		if (rsz && t == revert_at) {
			struct umdisp_mode m = s->modes[revert_to];
			struct umdisp_plane *pp = &s->planes[0];
			pp->width = m.width; pp->height = m.height; pp->stride = m.width * 4;
			spx = m.width;
			fill(fb, spx, 0, 0, m.width, m.height, 0x00406080);
			s->cur_mode = revert_to;
			__atomic_fetch_add(&s->mode_gen, 1, __ATOMIC_RELEASE);
			__atomic_fetch_add(&pp->req_gen, 1, __ATOMIC_RELEASE);
			printf("guest: back to %ux%u\n", m.width, m.height);
		}
		if (rsz && (__atomic_load_n(&s->irq_status, __ATOMIC_ACQUIRE) & UMDISP_IRQ_HOTPLUG)) {
			__atomic_fetch_and(&s->irq_status, ~UMDISP_IRQ_HOTPLUG, __ATOMIC_ACQ_REL);
			uint32_t pm = 0;
			for (uint32_t i = 0; i < s->nmodes && i < UMDISP_MAX_MODES; i++)
				if (s->modes[i].flags & UMDISP_MODE_PREFERRED)
					pm = i;
			struct umdisp_mode m = s->modes[pm];
			if (m.width == 1000) {
				printf("guest: keeps %ux%u, refuses %ux%u\n", s->planes[0].width, s->planes[0].height, m.width, m.height);
			} else {
				struct umdisp_plane *pp = &s->planes[0];
				if (m.width == 1104) {
					revert_at = t + 15;
					revert_to = s->cur_mode;
				}
				pp->width = m.width; pp->height = m.height; pp->stride = m.width * 4;
				spx = m.width;
				fill(fb, spx, 0, 0, m.width, m.height, 0x00406080);
				s->cur_mode = pm;
				__atomic_fetch_add(&s->mode_gen, 1, __ATOMIC_RELEASE);
				__atomic_fetch_add(&pp->req_gen, 1, __ATOMIC_RELEASE);
				printf("guest: mode %ux%u (modes[%u] of %u)\n", m.width, m.height, pm, s->nmodes);
			}
		}
		fflush(stdout);
		msleep(100);
	}
	struct umdisp_perf p;
	umdisp_perf_get(d, &p);
	printf("events: keys %d buttons %d abs %d scrolls %d; dropped %u\n", keys, buttons, abs, scrolls, is->dropped);
	printf("display: vblanks %llu consumed %llu damage %llu px cpu %llu us/consumed\n", (unsigned long long)p.vblanks,
	       (unsigned long long)p.consumed, (unsigned long long)p.damage_px,
	       (unsigned long long)(p.consumed ? p.cpu_ns / p.consumed / 1000 : 0));
	umdisp_set_input(d, NULL);
	umdisp_destroy(d);
	umin_destroy(in);
	return fails != 0;
}
