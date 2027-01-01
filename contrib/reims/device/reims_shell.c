/* reims-shell: a device program for xnu-um's PCI slot (docs/pci-slot.md, proto=vfio-user) around reims-vgpu's C API
 * (reims_vgpu.h). It is linked with reims-vgpu's static library and runs as its own process; see ../README.md for
 * the licences of the linked program.
 *
 * The slot starts it with fd 4 the vfio-user stream socket (no path, no listening socket), fd 0 /dev/null, 1-2
 * stderr, a fixed environment and a minimal root (host/dev/pci/umpci_host.c). usage:
 *   reims-shell [WxH[/S][+K=V...]]
 * WxH the display's mode (default 1280x720), /S pictures every S seconds (below), +K=V the settings (below). The
 * slot hands it one argument, its --pci-slot arg= value (at most 127 bytes, no comma), so everything rides on it.
 *
 * The device it shows is reims' graphics device 1234:5247 as reims_vgpu.h lays it out:
 *   BAR0 4 KiB registers, trapped: 32-bit reads -> rvg_graphics_device_mmio_read, writes ->
 *        rvg_graphics_device_mmio_write_taking, below RVG_GRAPHICS_MSIX_OFFSET; the MSI-X table and PBA above it
 *        are the slot's (the client emulates them). One ioeventfd: DOORBELL, 4 bytes, value
 *        RVG_GRAPHICS_DOORBELL_CONTROL, whose signal is handed on as that write.
 *   BAR2 the device's region (rvg_graphics_device_region, 1 GiB), mappable: the library's own memfd, found by its
 *        contents (find_region_fd), with the library's seals (SHRINK needed, no WRITE) and F_SEAL_SEAL added here
 *        (the slot needs it). No fd found: the program does not start (a 1 GiB BAR cannot be trapped).
 *   BAR4 the doorbell pages, trapped: 32-bit writes -> rvg_graphics_device_doorbell_write, reads 0. (The kext built
 *        by ../build-kext.sh rings through its doorbell call only, so this BAR is not written in practice.)
 *   MSI-X, 1 vector: raise_interrupt -> vfu_irq (any library thread; vfu_server.c locks the eventfds).
 * Not given: guest RAM (the slot never gives it: no memory map), the Shared pool, BAR5 scanouts, a window
 * (headless, mode WxH).
 *
 * The screen for the host (the slot's pic=1, include/um/picture.h): fd 5 is then the slot's picture memory, fd 6 the
 * eventfd that wakes the host. A thread asks what display 0 shows (rvg_graphics_device_display_source, no GPU work):
 * for the guest's scanout it names its place in BAR2, and the host reads the pixels there in place (no draw, no
 * copy); for a presented surface, while the host has a viewer (its looking flag), it draws each new one
 * (rvg_graphics_device_display_frame_at) at most every 16 ms, copies it into a buffer of three the host does not
 * read, publishes it and wakes the host. The cursor is its own plane, from the library's cursor callbacks
 * (cursor_glyph, cursor_show, cursor_move): the image premultiplied into one of two slots (its top-left 64x64 at
 * most), the position, the hot spot and whether it shows. Without fd 5: one line, no copies.
 *
 * Lines on stderr: one for the host devices in the root (render node, udmabuf, /dev/dxg), one for each Vulkan driver
 * the process loaded, and every 30 s and at the end "reims-shell: counts: frames N reads N writes N doorbells N
 * raises N" (frames: display 0's frame count moving; reads/writes: trapped BAR0 accesses; doorbells: BAR0 DOORBELL
 * writes, their ioeventfd signals and BAR4 writes; raises: MSIs). The library logs at "warn" (REIMS_VGPU_LOG).
 *
 * /cache (the slot's cache=, off by default; the device's only writable folder):
 *   - Mesa's shader cache in /cache/mesa, made 0700 if missing, at most 1 GiB (MESA_SHADER_CACHE_MAX_SIZE; Mesa
 *     evicts past it). Mesa keys every entry by its driver's build, so another driver misses, never takes wrong code.
 *   - With /S: display 0's picture as /cache/display0.ppm (P6, RGB), written as display0.ppm.new and renamed, at most
 *     every S seconds (5..600) when the display showed a new frame, and once at the end. It holds the guest's screen.
 *   Without /cache: no shader cache and no pictures, one line each says so.
 *
 * Settings (+K=V, each off unless given, each at most once; a bad one refuses the start):
 *   arena=N    1..64     mallopt(M_ARENA_MAX, N): glibc's arenas, which hold the C/C++ code's memory (the Vulkan
 *                        driver, LLVM, Mesa)
 *   trim_mb=N  0..1024   mallopt(M_TRIM_THRESHOLD, N MiB)
 *   lp=N       0..16     LP_NUM_THREADS=N: lavapipe's rasterizer threads (0: on the submitting thread)
 *   hz=N       10..240   the display's refresh (the library's headless_refresh_mhz, lib patch 0006): the guest's
 *                        vblanks come N times a second (default 60)
 *   gperf=F    nopt, no_quad_lod, brilinear or rho_approx: GALLIVM_PERF=F (lavapipe's LLVM settings)
 *   icd=PATH   VK_DRIVER_FILES=PATH: the Vulkan loader takes only the driver this loader file names, for example one
 *              in the folder the slot binds with drv=. An absolute path of a regular file ending in .json.
 *   arch=A     arm64 or x86_64 (default x86_64): the guest's architecture, which reims' answers follow where an Apple
 *              silicon Mac's and an Intel Mac's differ. x86_64 for macOS 26.
 * All are applied before the library's create, so before any thread of the library or of the driver.
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <errno.h>
#include <fcntl.h>
#include <link.h>
#include <malloc.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/vfs.h>
#include <time.h>
#include <unistd.h>
#include "reims_vgpu.h"
#include "vfu_server.h"
#include "picture.h"

#ifndef TMPFS_MAGIC
#define TMPFS_MAGIC 0x01021994
#endif
#define SHELL_SOCK_FD   4
#define SHELL_REV       0x01u
#define SHELL_PBA_OFF   3072u           /* after the 1-vector table at RVG_GRAPHICS_MSIX_OFFSET */
#define SHELL_FD_SCAN   4096            /* the slot's RLIMIT_NOFILE with gpu=1 */
#define SHELL_COUNT_S   30

static RvgGraphicsDevice *g_dev;
static struct vfu_dev g_vd;
static uint64_t g_reads, g_writes, g_doorbells, g_raises, g_frames, g_frame_count;
static volatile int g_done;

static void count(uint64_t *c)
{
	__atomic_fetch_add(c, 1, __ATOMIC_RELAXED);
}

/* ---- the library's callbacks ---- */
static void cb_raise(void *ctx, uint32_t vector)
{
	(void)ctx;
	count(&g_raises);
	(void)vfu_irq(&g_vd, vector);   /* vector < RVG_GRAPHICS_MSIX_VECTORS; vfu_irq refuses others (counted) */
}

/* ---- BAR callbacks (the server thread) ---- */
static uint64_t bar_read(struct vfu_dev *d, uint32_t bar, uint64_t off, uint32_t size)
{
	(void)d;
	if (bar != RVG_GRAPHICS_PCI_BAR_REGISTERS || size != 4 || (off & 3) || off >= RVG_GRAPHICS_MSIX_OFFSET)
		return 0;               /* BAR4 reads 0; other widths: none */
	count(&g_reads);
	return rvg_graphics_device_mmio_read(g_dev, off);
}

static void bar_write(struct vfu_dev *d, uint32_t bar, uint64_t off, uint32_t size, uint64_t val)
{
	(void)d;
	if (size != 4 || (off & 3))
		return;                 /* the device's registers and doorbells are 32-bit */
	if (bar == RVG_GRAPHICS_PCI_BAR_REGISTERS && off < RVG_GRAPHICS_MSIX_OFFSET) {
		count(off == RVG_GRAPHICS_REG_DOORBELL ? &g_doorbells : &g_writes);
		rvg_graphics_device_mmio_write_taking(g_dev, off, (uint32_t)val);
	} else if (bar == RVG_GRAPHICS_PCI_BAR_DOORBELLS && off < RVG_GRAPHICS_DOORBELLS_SIZE) {
		count(&g_doorbells);
		rvg_graphics_device_doorbell_write(g_dev, off, (uint32_t)val);
	}
}

/* the control doorbell's ioeventfd fired: the write it stands for (value RVG_GRAPHICS_DOORBELL_CONTROL), once */
static void ioev_fire(struct vfu_dev *d, uint32_t i, uint64_t n)
{
	(void)d;
	(void)i;
	(void)n;
	count(&g_doorbells);
	rvg_graphics_device_mmio_write_taking(g_dev, RVG_GRAPHICS_REG_DOORBELL, RVG_GRAPHICS_DOORBELL_CONTROL);
}

static void dev_reset(struct vfu_dev *d)
{
	(void)d;
	rvg_graphics_device_reset(g_dev);
}

/*
 * The region's memfd. The library maps BAR2's memory as a shared mapping of a memfd of its own and keeps that fd open;
 * the C API gives the pointer only. Each open fd that is a tmpfs file of at least the region's size is mapped one page
 * at its last page and compared with the region there through a marker written into the region's last page (zeroed
 * memory nobody uses before the guest starts; put back to zero after). Returns a new fd (F_DUPFD_CLOEXEC), or -1.
 * The library seals it GROW+SHRINK; F_SEAL_SEAL is added here (the slot refuses a memfd whose seals could still
 * change), and the program does not start if that is refused.
 */
static int find_region_fd(void *base, uint64_t size)
{
	const long pg = sysconf(_SC_PAGESIZE);
	volatile uint64_t *mark = (volatile uint64_t *)((uint8_t *)base + size - (uint64_t)pg);
	if (*mark != 0)
		return -1;
	const uint64_t magic = 0x5245494d53534831ull ^ (uint64_t)getpid();
	int found = -1;
	*mark = magic;
	for (int fd = 3; fd < SHELL_FD_SCAN && found < 0; fd++) {
		struct stat st;
		struct statfs sf;
		if (fd == SHELL_SOCK_FD || fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || (uint64_t)st.st_size < size ||
		    fstatfs(fd, &sf) != 0 || sf.f_type != TMPFS_MAGIC)
			continue;
		void *p = mmap(NULL, (size_t)pg, PROT_READ, MAP_SHARED, fd, (off_t)(size - (uint64_t)pg));
		if (p == MAP_FAILED)
			continue;
		if (*(volatile uint64_t *)p == magic)
			found = fd;
		munmap(p, (size_t)pg);
	}
	*mark = 0;
	if (found < 0)
		return -1;
	const int seals = fcntl(found, F_GET_SEALS);
	if (seals < 0 || !(seals & F_SEAL_SHRINK) || (seals & (F_SEAL_WRITE | F_SEAL_FUTURE_WRITE))) {
		fprintf(stderr, "reims-shell: the region's memfd has seals %#x (needs SHRINK, no WRITE): not mappable\n",
		    seals);
		return -1;
	}
	if (!(seals & F_SEAL_SEAL) && fcntl(found, F_ADD_SEALS, F_SEAL_SEAL) != 0) {
		fprintf(stderr, "reims-shell: the region's memfd: F_SEAL_SEAL refused (%s): not mappable\n", strerror(errno));
		return -1;
	}
	return fcntl(found, F_DUPFD_CLOEXEC, 3);
}

/* ---- the picture memory (include/um/picture.h, the slot's pic=1): frames and cursor for the host's viewers ---- */
static uint64_t now_ns(void);
static struct umpic_hdr *g_pic;
static int g_pic_efd = -1;                /* fd 6: the eventfd that wakes the host */
static uint64_t g_region_size;            /* BAR2's size: a scanout must lie inside it */
static uint64_t g_pic_poke_ns;            /* the guest moved its cursor (atomic): frames are likely */
static uint64_t g_pic_frames, g_pic_glyphs, g_pic_glyphs_bad, g_pic_sources;
static struct {
	uint32_t show, have, slot, w, h, gen;
	int32_t hot_x, hot_y, x, y;           /* hot spot in the image; its position on the screen */
} g_cur;                                  /* the display thread's alone (its callbacks run one at a time) */

/* fd 5, when the slot gave one: mapped if it is the slot's picture memory as picture.h lays it out, then closed */
static void pic_open(void)
{
	struct stat st;
	struct statfs sf;
	if (fcntl(UMPIC_FD, F_GETFD) < 0) {
		fprintf(stderr, "reims-shell: no picture memory (the slot's pic=1): the host's viewers get no frames\n");
		return;
	}
	void *m = MAP_FAILED;
	if (fstat(UMPIC_FD, &st) == 0 && S_ISREG(st.st_mode) && (uint64_t)st.st_size == UMPIC_SIZE &&
	    fstatfs(UMPIC_FD, &sf) == 0 && sf.f_type == TMPFS_MAGIC)
		m = mmap(NULL, UMPIC_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, UMPIC_FD, 0);
	const struct umpic_hdr *h = m;
	if (m != MAP_FAILED && (h->magic != UMPIC_MAGIC || h->version != UMPIC_VERSION || h->size != UMPIC_SIZE ||
	    h->nbuf != UMPIC_NBUF || h->buf_off != UMPIC_BUF_OFF || h->buf_size != UMPIC_BUF_SIZE ||
	    h->cursor_off != UMPIC_CURSOR_OFF || h->cursor_size != UMPIC_CURSOR_SIZE)) {
		munmap(m, UMPIC_SIZE);
		m = MAP_FAILED;
	}
	close(UMPIC_FD);
	if (m == MAP_FAILED) {
		fprintf(stderr, "reims-shell: fd %d is not the picture memory of picture.h version %u: not used\n", UMPIC_FD,
		    UMPIC_VERSION);
		return;
	}
	g_pic = m;
	if (fcntl(UMPIC_EVFD, F_GETFD) >= 0)
		g_pic_efd = UMPIC_EVFD;
	fprintf(stderr, "reims-shell: picture memory: the scanout read by the host in BAR2, presented frames copied into "
	    "%u buffers of at most %ux%u (at most every 16 ms, only while the host has a viewer), the cursor; the host "
	    "%s\n", UMPIC_NBUF, UMPIC_MAX_W, UMPIC_MAX_H,
	    g_pic_efd >= 0 ? "is woken through fd 6" : "looks at its vblank (no fd 6)");
}

/* the host takes what changed now, not at its next vblank */
static void pic_wake(void)
{
	const uint64_t one = 1;
	if (g_pic_efd >= 0 && write(g_pic_efd, &one, sizeof(one)) < 0 && errno != EAGAIN)
		g_pic_efd = -1;
}

/* what display 0 shows, under the source's sequence count (odd while writing) */
static void src_publish(uint32_t src, uint64_t off, uint32_t w, uint32_t h, uint32_t stride)
{
	struct umpic_hdr *p = g_pic;
	const uint32_t s = __atomic_load_n(&p->src_seq, __ATOMIC_RELAXED);
	__atomic_store_n(&p->src_seq, s + 1, __ATOMIC_RELAXED);
	__atomic_thread_fence(__ATOMIC_RELEASE);
	__atomic_store_n(&p->src, src, __ATOMIC_RELAXED);
	__atomic_store_n(&p->src_off, off, __ATOMIC_RELAXED);
	__atomic_store_n(&p->src_w, w, __ATOMIC_RELAXED);
	__atomic_store_n(&p->src_h, h, __ATOMIC_RELAXED);
	__atomic_store_n(&p->src_stride, stride, __ATOMIC_RELAXED);
	__atomic_store_n(&p->src_format, UMPIC_FMT_XRGB8888, __ATOMIC_RELAXED);
	__atomic_store_n(&p->src_seq, s + 2, __ATOMIC_RELEASE);
	g_pic_sources++;
	pic_wake();
}

/* the guest's vblanks (rvg_graphics_device_display_refresh, lib patch 0006) for the host, under ref_seq. The
   library's times are CLOCK_MONOTONIC_RAW, the host's CLOCK_MONOTONIC: the time is moved across by reading both
   clocks here. Published when the grid changes, and once a second so the two clocks' drift stays small. */
#define REF_REPUBLISH_NS 1000000000ull
static void ref_publish(uint64_t t)
{
	static uint64_t last_ns, last_period;
	static uint32_t last_on = 2;
	RvgDisplayRefresh r = { .struct_size = sizeof(r) };
	if (rvg_graphics_device_display_refresh(g_dev, 0, &r) != RVG_OK)
		return;
	const uint32_t on = r.vblank_on != 0 && r.host_time_ns != 0;
	if (on == last_on && r.period_ns == last_period && t - last_ns < REF_REPUBLISH_NS)
		return;
	struct timespec a, b;
	clock_gettime(CLOCK_MONOTONIC_RAW, &a);
	clock_gettime(CLOCK_MONOTONIC, &b);
	const uint64_t raw = (uint64_t)a.tv_sec * 1000000000ull + (uint64_t)a.tv_nsec;
	const uint64_t mono = (uint64_t)b.tv_sec * 1000000000ull + (uint64_t)b.tv_nsec;
	const uint64_t back = raw > r.host_time_ns ? raw - r.host_time_ns : 0;   /* how long ago the last tick was */
	const uint64_t when = on && mono > back ? mono - back : 0;
	struct umpic_hdr *p = g_pic;
	const uint32_t s = __atomic_load_n(&p->ref_seq, __ATOMIC_RELAXED);
	__atomic_store_n(&p->ref_seq, s + 1, __ATOMIC_RELAXED);
	__atomic_thread_fence(__ATOMIC_RELEASE);
	__atomic_store_n(&p->ref_on, when ? 1u : 0u, __ATOMIC_RELAXED);
	__atomic_store_n(&p->ref_time_ns, when, __ATOMIC_RELAXED);
	__atomic_store_n(&p->ref_period_ns, when ? r.period_ns : 0, __ATOMIC_RELAXED);
	__atomic_store_n(&p->ref_seq, s + 2, __ATOMIC_RELEASE);
	last_on = on;
	last_period = r.period_ns;
	last_ns = t;
}

/* the cursor fields, under the sequence count (odd while writing) */
static void cur_publish(void)
{
	struct umpic_hdr *p = g_pic;
	const uint32_t s = __atomic_load_n(&p->cur_seq, __ATOMIC_RELAXED);
	__atomic_store_n(&p->cur_seq, s + 1, __ATOMIC_RELAXED);
	__atomic_thread_fence(__ATOMIC_RELEASE);
	const uint32_t show = g_cur.show && g_cur.have;
	__atomic_store_n(&p->cur_show, show, __ATOMIC_RELAXED);
	__atomic_store_n(&p->cur_slot, g_cur.slot, __ATOMIC_RELAXED);
	__atomic_store_n(&p->cur_w, g_cur.w, __ATOMIC_RELAXED);
	__atomic_store_n(&p->cur_h, g_cur.h, __ATOMIC_RELAXED);
	__atomic_store_n(&p->cur_x, g_cur.x - g_cur.hot_x, __ATOMIC_RELAXED);
	__atomic_store_n(&p->cur_y, g_cur.y - g_cur.hot_y, __ATOMIC_RELAXED);
	__atomic_store_n(&p->cur_gen, g_cur.gen, __ATOMIC_RELAXED);
	__atomic_store_n(&p->cur_hot_x, (uint32_t)g_cur.hot_x, __ATOMIC_RELAXED);
	__atomic_store_n(&p->cur_hot_y, (uint32_t)g_cur.hot_y, __ATOMIC_RELAXED);
	__atomic_store_n(&p->cur_seq, s + 2, __ATOMIC_RELEASE);
}

/* the guest's cursor image: straight-alpha RGBA, 1..256 a side, into the slot not shown now as premultiplied B,G,R,A,
   its top-left UMPIC_CURSOR_MAX square at most */
static void cb_cursor_glyph(void *ctx, uint32_t display, const RvgCursorGlyph *g)
{
	(void)ctx;
	if (!g_pic || display != 0 || !g)
		return;
	if (g->struct_size < sizeof(*g) || g->width < 1 || g->width > 256 || g->height < 1 || g->height > 256 ||
	    !g->rgba || g->rgba_length < (size_t)g->width * g->height * 4) {
		g_pic_glyphs_bad++;
		return;
	}
	const uint32_t slot = g_cur.slot ^ 1u, w = g->width < UMPIC_CURSOR_MAX ? g->width : UMPIC_CURSOR_MAX,
	    h = g->height < UMPIC_CURSOR_MAX ? g->height : UMPIC_CURSOR_MAX;
	uint8_t *img = (uint8_t *)g_pic + UMPIC_CURSOR_OFF + (size_t)slot * UMPIC_CURSOR_SIZE;
	for (uint32_t y = 0; y < h; y++) {
		const uint8_t *s = g->rgba + (size_t)y * g->width * 4;
		uint8_t *o = img + (size_t)y * UMPIC_CURSOR_MAX * 4;
		for (uint32_t x = 0; x < w; x++, s += 4, o += 4) {
			const uint32_t a = s[3];
			o[0] = (uint8_t)(s[2] * a / 255);
			o[1] = (uint8_t)(s[1] * a / 255);
			o[2] = (uint8_t)(s[0] * a / 255);
			o[3] = (uint8_t)a;
		}
	}
	g_cur.slot = slot;
	g_cur.w = w;
	g_cur.h = h;
	g_cur.hot_x = g->hot_spot.x;
	g_cur.hot_y = g->hot_spot.y;
	g_cur.have = 1;
	g_cur.gen++;
	g_pic_glyphs++;
	cur_publish();
}

static void cb_cursor_show(void *ctx, uint32_t display, uint8_t show)
{
	(void)ctx;
	if (!g_pic || display != 0)
		return;
	g_cur.show = show != 0;
	cur_publish();
}

static void cb_cursor_move(void *ctx, uint32_t display)
{
	(void)ctx;
	RvgGraphicsDevice *dev = __atomic_load_n(&g_dev, __ATOMIC_ACQUIRE);
	if (!g_pic || display != 0 || !dev)
		return;
	const RvgDisplayCoord c = rvg_graphics_device_cursor_position(dev, 0);
	g_cur.x = c.x;
	g_cur.y = c.y;
	cur_publish();
	__atomic_store_n(&g_pic_poke_ns, now_ns(), __ATOMIC_RELAXED);
}

/* a presented frame: display 0's newest (count 0: the current one) into a buffer neither the newest nor the host's
   (picture.h), then published. 1 copied, 0 nothing new, -1 no frame */
static int pic_copy(uint64_t *count, uint64_t *seq)
{
	RvgDisplayFrame *f = NULL;
	uint8_t *px = NULL;
	uint32_t w = 0, h = 0;
	uint64_t c = *count;
	int rc = -1;
	if (rvg_graphics_device_display_frame_at(g_dev, 0, &c, &f, &px, &w, &h) == RVG_OK) {
		rc = 0;
		if (f && px && w >= 1 && w <= UMPIC_MAX_W && h >= 1 && h <= UMPIC_MAX_H) {
			const uint32_t L = __atomic_load_n(&g_pic->latest, __ATOMIC_SEQ_CST);
			const uint32_t H = __atomic_load_n(&g_pic->hold, __ATOMIC_SEQ_CST);
			uint32_t t = 0;
			while (t == L || t == H)
				t++;                    /* t < UMPIC_NBUF: at most two of the three are taken */
			memcpy((uint8_t *)g_pic + UMPIC_BUF_OFF + (size_t)t * UMPIC_BUF_SIZE, px, (size_t)w * h * 4);
			g_pic->buf[t] = (struct umpic_buf){ .width = w, .height = h, .stride = w * 4,
				.format = UMPIC_FMT_XRGB8888, .seq = ++*seq };
			__atomic_store_n(&g_pic->latest, t, __ATOMIC_SEQ_CST);
			g_pic_frames++;
			rc = 1;
		}
		*count = c;
	}
	rvg_display_frame_release(f);
	return rc;
}

#define PIC_MIN_GAP_NS 16666667ull      /* presented frames: at most 60 a second, as a distance, not a grid */
#define PIC_FAST_NS    2000000ull       /* the look while something moves */
#define PIC_IDLE_NS    8000000ull       /* and while nothing did for PIC_ACTIVE_NS */
#define PIC_ACTIVE_NS  500000000ull
#define PIC_AWAY_NS    50000000ull      /* no viewer: only the source is kept current */

/*
 * What display 0 shows, asked without GPU work (rvg_graphics_device_display_source):
 *   the guest's scanout: its place in BAR2 goes into the picture memory's source; the host reads the pixels there
 *     itself, in place. Nothing is drawn or copied here.
 *   a presented surface: while the host has a viewer, each new one (the display's count moved) is drawn and copied
 *     into a buffer, at most every PIC_MIN_GAP_NS; the host is woken. A scanout through a colour the guest set is
 *     reported the same way (the library's draw applies the colour); it updates when the count moves, as a presented
 *     surface does, not at the guest's writes.
 *   nothing (blank, panel off): the source says so.
 * Looked at every PIC_FAST_NS while frames came or the guest's cursor moved in the last PIC_ACTIVE_NS, else every
 * PIC_IDLE_NS; with no viewer every PIC_AWAY_NS.
 */
static void *pic_thread(void *a)
{
	(void)a;
	uint64_t count = 0, seq = 0, ds_count = 0, last_copy = 0, active = 0;
	int have = 0, published = 0;
	struct { uint32_t src, w, h, stride; uint64_t off; } cur = { UMPIC_SRC_NONE, 0, 0, 0, 0 };
	while (!__atomic_load_n(&g_done, __ATOMIC_ACQUIRE)) {
		const uint64_t t = now_ns();
		const int looking = __atomic_load_n(&g_pic->looking, __ATOMIC_ACQUIRE) != 0;
		ref_publish(t);
		RvgDisplaySource ds = { .struct_size = sizeof(ds) };
		uint32_t src = UMPIC_SRC_NONE, w = 0, h = 0, st = 0;
		uint64_t off = 0;
		if (rvg_graphics_device_display_source(g_dev, 0, &ds) == RVG_OK) {
			if (ds.shown == RVG_DISPLAY_SHOWS_SCANOUT && ds.width >= 1 && ds.width <= UMPIC_MAX_W && ds.height >= 1 &&
			    ds.height <= UMPIC_MAX_H && ds.stride >= ds.width * 4u && (ds.stride & 3u) == 0 &&
			    (ds.offset & 3u) == 0 &&
			    ds.offset <= g_region_size && (uint64_t)ds.stride * ds.height <= g_region_size - ds.offset) {
				src = UMPIC_SRC_REGION;
				w = ds.width;
				h = ds.height;
				st = ds.stride;
				off = ds.offset;
			} else if (ds.shown == RVG_DISPLAY_SHOWS_FRAME) {
				src = UMPIC_SRC_BUF;
			}
		}
		const int changed = !published || src != cur.src || off != cur.off || w != cur.w || h != cur.h ||
		                    st != cur.stride;
		if (changed && src != UMPIC_SRC_BUF)
			have = 0;                   /* a presented surface again starts from the display as it is then */
		if (!looking)
			have = 0;                   /* the next viewer starts from the display as it is then */
		uint64_t wait = PIC_AWAY_NS;
		if (looking) {
			const uint64_t poke = __atomic_load_n(&g_pic_poke_ns, __ATOMIC_RELAXED);
			wait = t - active < PIC_ACTIVE_NS || t - poke < PIC_ACTIVE_NS ? PIC_FAST_NS : PIC_IDLE_NS;
		}
		/* the frame first, then the source that names it: a change to presented frames never shows the buffer the
		   host still holds from before. A change copies at once; otherwise frames keep PIC_MIN_GAP_NS apart */
		int copied = 0;
		if (looking && src == UMPIC_SRC_BUF && (!have || ds.count != ds_count)) {
			if (changed || t - last_copy >= PIC_MIN_GAP_NS) {
				uint64_t c = have ? count : 0;
				const int r = pic_copy(&c, &seq);
				if (r >= 0) {
					count = c;
					ds_count = ds.count;
					have = 1;
				}
				if (r == 1) {
					last_copy = t;
					active = t;
					copied = 1;
				}
			} else if (last_copy + PIC_MIN_GAP_NS - t < wait) {
				wait = last_copy + PIC_MIN_GAP_NS - t;   /* the frame waits only for the distance */
			}
		}
		if (changed) {
			cur.src = src;
			cur.off = off;
			cur.w = w;
			cur.h = h;
			cur.stride = st;
			src_publish(src, off, w, h, st);   /* wakes the host, for the frame too */
			published = 1;
			active = t;
		} else if (copied) {
			pic_wake();
		}
		const struct timespec ts = { 0, (long)wait };
		nanosleep(&ts, NULL);
	}
	return NULL;
}

/* ---- /cache: the shader cache and the pictures ---- */
static int g_have_cache;
static uint32_t g_snap_s;             /* 0 = no pictures */
static uint64_t g_snap_last_ns, g_snaps_written, g_snaps_failed;
static int g_snap_dirty;

static uint64_t now_ns(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
}

static int own_dir(const char *d)
{
	struct stat st;
	return lstat(d, &st) == 0 && S_ISDIR(st.st_mode) && st.st_uid == getuid() && (st.st_mode & 077) == 0;
}

static int cache_setup(void)
{
	struct stat st;
	if (lstat("/cache", &st) != 0) {
		fprintf(stderr, "reims-shell: no /cache (the slot's cache=): no shader cache%s\n",
		    g_snap_s ? " and no pictures" : "");
		g_snap_s = 0;
		return 0;
	}
	if (!own_dir("/cache")) {
		fprintf(stderr, "reims-shell: /cache is not our own 0700 folder: no shader cache and no pictures\n");
		g_snap_s = 0;
		return 0;
	}
	g_have_cache = 1;
	if (mkdir("/cache/mesa", 0700) && errno != EEXIST)
		fprintf(stderr, "reims-shell: shader cache off: mkdir /cache/mesa: %s\n", strerror(errno));
	else if (!own_dir("/cache/mesa"))
		fprintf(stderr, "reims-shell: shader cache off: /cache/mesa is not our own 0700 folder\n");
	else if (setenv("MESA_SHADER_CACHE_DIR", "/cache/mesa", 1) || setenv("MESA_SHADER_CACHE_MAX_SIZE", "1G", 1) ||
	    setenv("MESA_SHADER_CACHE_DISABLE", "false", 1))
		return -1;
	else
		fprintf(stderr, "reims-shell: shader cache on: /cache/mesa (1G at most)\n");
	if (g_snap_s)
		fprintf(stderr, "reims-shell: pictures of display 0 to /cache/display0.ppm at most every %u s and at the end\n",
		    g_snap_s);
	return 0;
}

/* px: h rows of w * 4 bytes, B G R A (reims_vgpu.h). 0 or -1 (counted) */
static int snap_write(const uint8_t *px, uint32_t w, uint32_t h)
{
	static const char tmp[] = "/cache/display0.ppm.new", dst[] = "/cache/display0.ppm";
	const size_t row = (size_t)w * 3;
	uint8_t *line = malloc(row);
	int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC | O_NOFOLLOW, 0600);
	int ok = line != NULL && fd >= 0 && dprintf(fd, "P6\n%u %u\n255\n", w, h) > 0;
	for (uint32_t y = 0; ok && y < h; y++) {
		const uint8_t *s = px + (size_t)y * w * 4;
		for (uint32_t x = 0; x < w; x++, s += 4) {
			line[3 * x] = s[2];
			line[3 * x + 1] = s[1];
			line[3 * x + 2] = s[0];
		}
		ok = write(fd, line, row) == (ssize_t)row;
	}
	free(line);
	if (fd >= 0 && close(fd) != 0)
		ok = 0;
	if (ok && rename(tmp, dst) != 0)
		ok = 0;
	if (!ok) {
		g_snaps_failed++;
		return -1;
	}
	g_snaps_written++;
	return 0;
}

/* ---- counts and pictures ---- */
static void frame_poll(int last)
{
	/* the display's count, asked without GPU work; a scanout changes with no count, so it is always due */
	RvgDisplaySource ds = { .struct_size = sizeof(ds) };
	if (rvg_graphics_device_display_source(g_dev, 0, &ds) == RVG_OK) {
		if (ds.count != g_frame_count) {
			g_frames += g_frame_count == 0 ? 1 : ds.count - g_frame_count;
			g_snap_dirty = 1;       /* the display changed since the last picture */
		}
		if (ds.shown == RVG_DISPLAY_SHOWS_SCANOUT)
			g_snap_dirty = 1;
		g_frame_count = ds.count;
	}
	if (!g_snap_s || !g_snap_dirty)
		return;
	RvgDisplayFrame *f = NULL;
	uint8_t *px = NULL;
	uint32_t w = 0, h = 0;
	const uint64_t t = now_ns();
	if (!last && g_snap_last_ns != 0 && t - g_snap_last_ns < (uint64_t)g_snap_s * 1000000000ull)
		return;
	/* the display as it is now (count 0 asks for the current frame); the frame count above is left as it is */
	uint64_t c0 = 0;
	f = NULL;
	px = NULL;
	w = h = 0;
	if (rvg_graphics_device_display_frame_at(g_dev, 0, &c0, &f, &px, &w, &h) == RVG_OK && f != NULL && px != NULL &&
	    w && h && w <= 3840 && h <= 2160 && snap_write(px, w, h) == 0)
		g_snap_dirty = 0;
	rvg_display_frame_release(f);
	g_snap_last_ns = t;
}

/* each loaded object whose file name starts with libvulkan_ (a Vulkan driver), printed until one is seen */
static int g_drv_seen;

static int drv_cb(struct dl_phdr_info *info, size_t size, void *data)
{
	(void)size;
	(void)data;
	const char *n = info->dlpi_name, *b = n ? strrchr(n, '/') : NULL;
	b = b ? b + 1 : n;
	if (b && !strncmp(b, "libvulkan_", 10)) {
		fprintf(stderr, "reims-shell: Vulkan driver loaded: %s\n", n);
		__atomic_store_n(&g_drv_seen, 1, __ATOMIC_RELAXED);
	}
	return 0;
}

static void drv_line(void)
{
	if (!__atomic_load_n(&g_drv_seen, __ATOMIC_RELAXED))
		dl_iterate_phdr(drv_cb, NULL);
}

static void print_counts(void)
{
	drv_line();
	fprintf(stderr, "reims-shell: counts: frames %llu reads %llu writes %llu doorbells %llu raises %llu\n",
	    (unsigned long long)g_frames,
	    (unsigned long long)__atomic_load_n(&g_reads, __ATOMIC_RELAXED),
	    (unsigned long long)__atomic_load_n(&g_writes, __ATOMIC_RELAXED),
	    (unsigned long long)__atomic_load_n(&g_doorbells, __ATOMIC_RELAXED),
	    (unsigned long long)__atomic_load_n(&g_raises, __ATOMIC_RELAXED));
}

static void *counter_thread(void *a)
{
	(void)a;
	unsigned tick = 0;
	while (!__atomic_load_n(&g_done, __ATOMIC_ACQUIRE)) {
		const struct timespec t = { 0, 100000000 };
		nanosleep(&t, NULL);
		if (++tick % 50 == 0)           /* every 5 s: the frame count and a picture where one is due */
			frame_poll(0);
		if (tick % (SHELL_COUNT_S * 10) == 0)
			print_counts();
	}
	return NULL;
}

/* the host devices the slot put into the root: one line, so the log says which Vulkan drivers can run at all */
static void devices_line(void)
{
	char render[64] = "none";
	for (int n = 128; n < 192; n++) {
		char p[40];
		struct stat st;
		snprintf(p, sizeof(p), "/dev/dri/renderD%d", n);
		if (stat(p, &st) == 0 && S_ISCHR(st.st_mode)) {
			snprintf(render, sizeof(render), "%s", p);
			break;
		}
	}
	struct stat st;
	const int udma = stat("/dev/udmabuf", &st) == 0 && S_ISCHR(st.st_mode);
	const int dxg = stat("/dev/dxg", &st) == 0 && S_ISCHR(st.st_mode);
	fprintf(stderr, "reims-shell: render node %s, udmabuf %s, /dev/dxg %s%s\n", render, udma ? "yes" : "none",
	    dxg ? "yes" : "none", strcmp(render, "none") || dxg ? "" :
	    ": only a software Vulkan driver (lavapipe) can run; the device needs neither");
}

/* ---- settings ---- */
static int g_arena = -1, g_trim_mb = -1, g_lp = -1, g_hz = -1;
static const char *g_gperf;
static char g_icd[128];
static int g_arch = -1;

static int opt_num(const char *v, int lo, int hi, int *out)
{
	int n = 0, k = 0;
	for (; v[k]; k++) {
		if (v[k] < '0' || v[k] > '9' || k >= 4)
			return -1;
		n = n * 10 + (v[k] - '0');
	}
	if (k == 0 || n < lo || n > hi)
		return -1;
	*out = n;
	return 0;
}

/* s: the tokens after the mode, each "+K=V"; s is changed in place. 0, or -1 with the token named */
static int opts_parse(char *s)
{
	static const char *const perf[] = { "nopt", "no_quad_lod", "brilinear", "rho_approx" };
	while (*s) {
		if (*s != '+')
			return -1;
		char *tok = ++s, *end = strchr(s, '+');
		if (end)
			*end = 0;
		char *eq = strchr(tok, '=');
		int bad = eq == NULL;
		if (!bad) {
			*eq = 0;
			const char *v = eq + 1;
			if (!strcmp(tok, "arena"))
				bad = g_arena >= 0 || opt_num(v, 1, 64, &g_arena);
			else if (!strcmp(tok, "trim_mb"))
				bad = g_trim_mb >= 0 || opt_num(v, 0, 1024, &g_trim_mb);
			else if (!strcmp(tok, "lp"))
				bad = g_lp >= 0 || opt_num(v, 0, 16, &g_lp);
			else if (!strcmp(tok, "hz"))
				bad = g_hz >= 0 || opt_num(v, 10, 240, &g_hz);
			else if (!strcmp(tok, "gperf")) {
				bad = g_gperf != NULL;
				for (size_t i = 0; !bad && i < sizeof(perf) / sizeof(perf[0]); i++)
					if (!strcmp(v, perf[i]))
						g_gperf = perf[i];
				bad = bad || g_gperf == NULL;
			} else if (!strcmp(tok, "icd")) {
				const size_t n = strlen(v);
				struct stat ist;
				bad = g_icd[0] || v[0] != '/' || n < 6 || n >= sizeof(g_icd) || strcmp(v + n - 5, ".json") ||
				    stat(v, &ist) || !S_ISREG(ist.st_mode);
				if (!bad)
					snprintf(g_icd, sizeof(g_icd), "%s", v);
			} else if (!strcmp(tok, "arch")) {
				bad = g_arch >= 0;
				if (!bad && !strcmp(v, "arm64"))
					g_arch = RVG_GUEST_ARCH_ARM64;
				else if (!bad && !strcmp(v, "x86_64"))
					g_arch = RVG_GUEST_ARCH_X86_64;
				else
					bad = 1;
			} else
				bad = 1;
			*eq = '=';
		}
		if (bad) {
			fprintf(stderr, "reims-shell: setting %s refused (arena=1..64, trim_mb=0..1024, lp=0..16, hz=10..240, "
			    "gperf=nopt|no_quad_lod|brilinear|rho_approx, icd=/absolute/file.json that exists, "
			    "arch=arm64|x86_64, each once)\n", tok);
			return -1;
		}
		if (!end)
			break;
		*end = '+';
		s = end;
	}
	return 0;
}

static int opts_apply(void)
{
	char b[16];
	if (g_arena >= 0 && mallopt(M_ARENA_MAX, g_arena) != 1)
		return -1;
	if (g_trim_mb >= 0 && mallopt(M_TRIM_THRESHOLD, g_trim_mb << 20) != 1)
		return -1;
	if (g_lp >= 0) {
		snprintf(b, sizeof(b), "%d", g_lp);
		if (setenv("LP_NUM_THREADS", b, 1))
			return -1;
	}
	if (g_gperf && setenv("GALLIVM_PERF", g_gperf, 1))
		return -1;
	if (g_icd[0] && setenv("VK_DRIVER_FILES", g_icd, 1))
		return -1;
	char a[16] = "off", t[16] = "off", l[16] = "off";
	if (g_arena >= 0)
		snprintf(a, sizeof(a), "%d", g_arena);
	if (g_trim_mb >= 0)
		snprintf(t, sizeof(t), "%d MiB", g_trim_mb);
	if (g_lp >= 0)
		snprintf(l, sizeof(l), "%d", g_lp);
	fprintf(stderr, "reims-shell: settings: arena max %s, trim threshold %s, LP_NUM_THREADS %s, GALLIVM_PERF %s, "
	    "VK_DRIVER_FILES %s, guest arch %s, refresh %d Hz\n", a, t, l, g_gperf ? g_gperf : "off",
	    g_icd[0] ? g_icd : "off", g_arch == RVG_GUEST_ARCH_ARM64 ? "arm64" : "x86_64", g_hz > 0 ? g_hz : 60);
	return 0;
}

/* the device's end: release it, then leave as rvg_quiesce_for_exit says (exit when the library's threads are done
   within 5 s, else _exit, which runs no atexit handler or destructor under a library thread still running) */
static _Noreturn void finish(int code)
{
	rvg_graphics_device_release(g_dev);
	if (rvg_quiesce_for_exit(5000))
		exit(code);
	_exit(code);
}

int main(int argc, char **argv)
{
	unsigned mw = 1280, mh = 720, ms = 0;
	umask(077);
	if (argc > 1) {
		static char mode[128];
		if (strlen(argv[1]) >= sizeof(mode) - 1) {
			fprintf(stderr, "reims-shell: arg of %zu bytes refused (the slot cuts at 127)\n", strlen(argv[1]));
			return 1;
		}
		snprintf(mode, sizeof(mode), "%s", argv[1]);
		char *plus = strchr(mode, '+'), opts[128] = "";
		if (plus) {
			snprintf(opts, sizeof(opts), "%s", plus);
			*plus = 0;
		}
		int n = 0, k = 0;
		const int ok = sscanf(mode, "%ux%u%n", &mw, &mh, &n) == 2 &&
		    (mode[n] == 0 || (sscanf(mode + n, "/%u%n", &ms, &k) == 1 && mode[n + k] == 0 && ms >= 5 &&
		    ms <= 600));
		if (!ok || mw < 640 || mw > 3840 || mh < 480 || mh > 2160) {
			fprintf(stderr, "reims-shell: arg %s refused (WxH from 640x480 to 3840x2160, optionally /S with S 5..600 "
			    "seconds between pictures, then +K=V settings)\n", argv[1]);
			return 1;
		}
		if (opts_parse(opts) != 0)
			return 1;
	}
	g_snap_s = ms;
	devices_line();
	if (opts_apply() != 0 || cache_setup() != 0 || setenv("REIMS_VGPU_LOG", "warn", 0)) {
		fprintf(stderr, "reims-shell: a setting could not be applied: not starting\n");
		return 1;
	}
	for (uint32_t i = 0; i < VFU_SRV_MAX_VEC; i++)
		g_vd.irqfd[i] = -1;     /* a raise before vfu_init (during create) is dropped */
	pic_open();                 /* before the create: the cursor callbacks may come from then on */
	const RvgGraphicsCallbacks cb = { .struct_size = sizeof(cb), .ctx = NULL, .raise_interrupt = cb_raise,
		.cursor_glyph = g_pic ? cb_cursor_glyph : NULL, .cursor_show = g_pic ? cb_cursor_show : NULL,
		.cursor_move = g_pic ? cb_cursor_move : NULL };
	const RvgGraphicsDeviceConfig cfg = {
		.struct_size = sizeof(cfg), .callbacks = &cb, .window = NULL, .memory_map = NULL, .memory_files = NULL,
		.guest_arch = g_arch == RVG_GUEST_ARCH_ARM64 ? RVG_GUEST_ARCH_ARM64 : RVG_GUEST_ARCH_X86_64,
		.display_count = 1, .headless_mode_width = (uint16_t)mw, .headless_mode_height = (uint16_t)mh,
		.headless_refresh_mhz = g_hz > 0 ? (uint32_t)g_hz * 1000u : 0,   /* 0: 60 Hz */
	};
	RvgStatus st = rvg_graphics_device_create(&cfg, &g_dev);
	if (st != RVG_OK) {
		fprintf(stderr, "reims-shell: rvg_graphics_device_create: %s (%u): not starting\n", rvg_status_message(st), st);
		return 1;
	}
	drv_line();
	uint64_t rsize = 0;
	void *region = rvg_graphics_device_region(g_dev, &rsize);
	const int rfd = region ? find_region_fd(region, rsize) : -1;
	if (rfd < 0) {
		fprintf(stderr, "reims-shell: no fd for the region (%llu MiB): BAR2 cannot be offered, not starting\n",
		    (unsigned long long)(rsize >> 20));
		finish(1);
	}
	g_region_size = rsize;
	struct vfu_dev *d = &g_vd;
	d->sock = SHELL_SOCK_FD;
	d->vendor = RVG_GRAPHICS_PCI_VENDOR_ID;
	d->device = RVG_GRAPHICS_PCI_DEVICE_ID;
	d->class_rev = ((uint32_t)RVG_GRAPHICS_PCI_CLASS << 16) | SHELL_REV;  /* 0x0380 base/sub, prog-if 0 */
	for (int b = 0; b < 6; b++)
		d->bar[b].fd = -1;
	d->bar[RVG_GRAPHICS_PCI_BAR_REGISTERS] = (struct vfu_bar){ .size = RVG_GRAPHICS_REGISTERS_SIZE, .fd = -1,
		.read = bar_read, .write = bar_write };
	d->bar[RVG_GRAPHICS_PCI_BAR_REGION] = (struct vfu_bar){ .size = rsize, .pci_flags = 0xc, .fd = rfd,
		.fd_offset = 0 };      /* mapped: the slot never sends its accesses as messages */
	d->bar[RVG_GRAPHICS_PCI_BAR_DOORBELLS] = (struct vfu_bar){ .size = RVG_GRAPHICS_DOORBELLS_SIZE, .fd = -1,
		.read = bar_read, .write = bar_write };
	d->msix_vectors = RVG_GRAPHICS_MSIX_VECTORS;
	d->msix_bar = RVG_GRAPHICS_PCI_BAR_REGISTERS;
	d->msix_table_off = RVG_GRAPHICS_MSIX_OFFSET;
	d->msix_pba_off = SHELL_PBA_OFF;
	d->nioev = 1;
	d->ioev[0] = (struct vfu_ioev){ .bar = RVG_GRAPHICS_PCI_BAR_REGISTERS, .off = RVG_GRAPHICS_REG_DOORBELL, .size = 4,
		.datamatch = 1, .data = RVG_GRAPHICS_DOORBELL_CONTROL };
	d->fire = ioev_fire;
	d->reset = dev_reset;
	if (vfu_init(d) != 0) {
		perror("reims-shell: vfu_init");
		finish(1);
	}
	fprintf(stderr, "reims-shell: %04x:%04x, region %llu MiB mapped, headless %ux%u, serving vfio-user on fd %d\n",
	    d->vendor, d->device, (unsigned long long)(rsize >> 20), mw, mh, d->sock);
	pthread_t ct, pt;
	const int have_ct = pthread_create(&ct, NULL, counter_thread, NULL) == 0;
	const int have_pt = g_pic && pthread_create(&pt, NULL, pic_thread, NULL) == 0;
	const int rc = vfu_run(d);              /* until the slot closes its end (0) or the stream breaks */
	__atomic_store_n(&g_done, 1, __ATOMIC_RELEASE);
	if (have_ct)
		pthread_join(ct, NULL);
	if (have_pt)
		pthread_join(pt, NULL);
	if (g_pic)
		fprintf(stderr, "reims-shell: end: picture memory: %llu presented frames copied, %llu source changes, %llu "
		    "cursor images (%llu refused)\n", (unsigned long long)g_pic_frames, (unsigned long long)g_pic_sources,
		    (unsigned long long)g_pic_glyphs, (unsigned long long)g_pic_glyphs_bad);
	frame_poll(1);
	print_counts();
	fprintf(stderr, "reims-shell: end: vfu_run %d, irqs_dropped %llu\n", rc, (unsigned long long)g_vd.irqs_dropped);
	if (g_snap_s)
		fprintf(stderr, "reims-shell: end: pictures %llu written, %llu failed\n", (unsigned long long)g_snaps_written,
		    (unsigned long long)g_snaps_failed);
	rvg_write_counts();
	finish(rc == 0 ? 0 : 2);
}
