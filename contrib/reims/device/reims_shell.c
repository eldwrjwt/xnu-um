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
 * Not given: guest RAM unless the setting ram=1 asks for it (below), the Shared pool, BAR5 scanouts, a window
 * (headless, mode WxH).
 *
 * The screen for the host (the slot's pic=1, include/um/picture.h): fd 5 is then the slot's picture memory, fd 6 the
 * eventfd that wakes the host, fd 7 the one the host wakes us with (its answers and its looking flag's changes). A
 * thread asks what display 0 shows (rvg_graphics_device_display_source, no GPU work) each time the library says it
 * changed (its source_changed callback, lib patch 0009): for the guest's scanout it names its place in BAR2, and the
 * host reads the pixels there in place (no draw, no copy); for a presented surface, while the host has a viewer (its
 * looking flag), it has each new one drawn at most every 16 ms into a buffer of three the host does not read,
 * publishes it and wakes the host. The library draws it there itself (rvg_graphics_device_display_frame_into, lib
 * patch 0008: the GPU's copy lands in the picture memory, fd 5 kept open for it); where the library refuses that
 * memory, one line says so and each frame is drawn into the library's memory (rvg_graphics_device_display_frame_at)
 * and copied. The cursor is its own plane, from the library's cursor callbacks (cursor_glyph, cursor_show,
 * cursor_move): the image premultiplied into one of two slots (its top-left 64x64 at most), the position, the hot
 * spot and whether it shows. The guest's vblanks (the library's refresh callback, lib patch 0006) wake the thread to
 * publish the refresh grid when it changes and once a second. Without fd 5: one line, no frames.
 * With the host's --display frames=1 (picture.h frames_on) presented surfaces go another way (frames_run): the
 * library's presented callback (lib patch 0007) wakes the thread, which has the present drawn into a buffer the host
 * does not hold, names it in the frame ring and wakes the host; the host's SHOWN answers the present to the library
 * (rvg_graphics_device_display_shown). No 16 ms distance on that way.
 * No timer either way: the thread sleeps until a callback, fd 7 or the end wakes it. Only a library built before lib
 * patch 0009 (its create refuses the callbacks' whole table) tells no source changes: the source is then asked every
 * 2 to 50 ms, as the lines at the start say. A slot that gives no fd 7 has the looking flag read every 50 ms, and,
 * with frames, the host's answers every 2 ms while a frame is out.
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
 *   ram=1      guest RAM as the device's memory map, so that reims can offer SURFACE_PAGES (an IOSurface's own guest
 *              pages used by the GPU in place) and SURFACE_CACHE with it. It needs the slot's guestram=1
 *              (docs/pci-slot.md), whose one vfio-user DMA_MAP of guest RAM right after VERSION, read-write, of a
 *              regular file, is taken before the create (vfu_take_dma); the file is mapped
 *              here read-write, never executable, kept until the process exits, and given to the create as
 *              memory_map (one range) and memory_files. THIS PROCESS CAN THEN READ AND WRITE ALL OF THE GUEST'S
 *              MEMORY. Without that map within 30 s, or with a map of another kind, the program does not start.
 *              Without ram=1 a DMA_MAP is answered ENOTSUP. After the create one line gives the two feature words
 *              the device offers and whether SURFACE_PAGES and SURFACE_CACHE are among them.
 *   nocache=1  only with ram=1: the guest reads FEATURES_LO without SURFACE_CACHE (bit 1). The guest driver then asks
 *              no device cache for a surface in place (and, as it ties them to the cache, no deferred blocks), so
 *              the GPU's buffer over a surface is the surface's pages themselves and its writes reach them, not a
 *              cache whose bytes reach the pages only when a CPU lock of the surface asks for them or the block is
 *              let go of. The device itself is unchanged; only the guest's read of that one register is. The
 *              features line names what the guest reads.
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
#include <poll.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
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
/* reims' guest interface (its own headers are not used here): the feature registers in BAR0 and two FEATURES_LO bits */
#define SHELL_REG_FEATURES_LO      8u
#define SHELL_REG_FEATURES_HI      12u
#define SHELL_FEATURE_SURFACE_PAGES (1u << 0)
#define SHELL_FEATURE_SURFACE_CACHE (1u << 1)
#define SHELL_DMA_WAIT_MS          30000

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

static int g_ram = -1, g_nocache = -1;   /* settings ram= and nocache= (-1: not given) */

/* ---- BAR callbacks (the server thread) ---- */
static uint64_t bar_read(struct vfu_dev *d, uint32_t bar, uint64_t off, uint32_t size)
{
	(void)d;
	if (bar != RVG_GRAPHICS_PCI_BAR_REGISTERS || size != 4 || (off & 3) || off >= RVG_GRAPHICS_MSIX_OFFSET)
		return 0;               /* BAR4 reads 0; other widths: none */
	count(&g_reads);
	const uint32_t v = rvg_graphics_device_mmio_read(g_dev, off);
	if (g_nocache == 1 && off == SHELL_REG_FEATURES_LO)
		return v & ~SHELL_FEATURE_SURFACE_CACHE;   /* nocache=1: the guest takes no device cache */
	return v;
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
 * change), and the program does not start if that is refused. Guest RAM's file (ram=1) is never taken for it.
 */
static ino_t g_ram_ino;         /* guest RAM's file (ram=1), 0 = none */
static dev_t g_ram_dev;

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
		    (g_ram_ino && st.st_ino == g_ram_ino && st.st_dev == g_ram_dev) ||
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
static int g_pic_hefd = -1;               /* fd 7: the host wakes us after its done entries and looking changes */
static int g_pic_fd = -1;                 /* fd 5, kept open: the library draws frames into it (lib patch 0008) */
static int g_wake_efd = -1;               /* wakes the picture thread: presents, source changes, the refresh grid, the
                                             end; never closed (a callback may still write it after the release) */
static int g_told;                        /* the library tells source changes (lib patch 0009): no timer */
static uint64_t g_region_size;            /* BAR2's size: a scanout must lie inside it */
static uint64_t g_pic_poke_ns;            /* the guest moved its cursor (atomic): frames are likely */
static uint64_t g_pic_frames, g_pic_glyphs, g_pic_glyphs_bad, g_pic_sources;
static struct {
	uint32_t show, have, slot, w, h, gen;
	int32_t hot_x, hot_y, x, y;           /* hot spot in the image; its position on the screen */
} g_cur;                                  /* the display thread's alone (its callbacks run one at a time) */

/* fd 5, when the slot gave one: mapped if it is the slot's picture memory as picture.h lays it out, and kept open for
   the library's draws into it; closed if it is not */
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
	if (m == MAP_FAILED) {
		close(UMPIC_FD);
		fprintf(stderr, "reims-shell: fd %d is not the picture memory of picture.h version %u: not used\n", UMPIC_FD,
		    UMPIC_VERSION);
		return;
	}
	g_pic = m;
	if (fcntl(UMPIC_FD, F_SETFD, FD_CLOEXEC) == 0)
		g_pic_fd = UMPIC_FD;
	if (fcntl(UMPIC_EVFD, F_GETFD) >= 0)
		g_pic_efd = UMPIC_EVFD;
	if (fcntl(UMPIC_HEVFD, F_GETFD) >= 0)
		g_pic_hefd = UMPIC_HEVFD;
	g_wake_efd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
	fprintf(stderr, "reims-shell: picture memory: the scanout read by the host in BAR2, presented frames drawn into "
	    "%u buffers of at most %ux%u (at most every 16 ms, only while the host has a viewer), the cursor; the host "
	    "%s; with the host's frames=1 each present is drawn when it is shown and named in the frame ring (%s)\n",
	    UMPIC_NBUF, UMPIC_MAX_W, UMPIC_MAX_H,
	    g_pic_efd >= 0 ? "is woken through fd 6" : "looks at its vblank (no fd 6)",
	    g_wake_efd < 0 ? "not here: no eventfd" : g_pic_hefd >= 0 ? "the host's answers wake us through fd 7" :
	    "no fd 7: its answers are looked for every 2 ms while one is awaited");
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
   clocks here. Published when the grid changes, and once a second so the two clocks' drift stays small: the refresh
   callback (cb_refresh) wakes the picture thread for both, and its wake a second on always finds half a second
   passed here. A grid that stops (vblanks off) makes no callback: it is published as stopped at the thread's next
   wake for anything else. */
#define REF_REPUBLISH_NS 1000000000ull
static void ref_publish(uint64_t t)
{
	static uint64_t last_ns, last_period;
	static uint32_t last_on = 2;
	RvgDisplayRefresh r = { .struct_size = sizeof(r) };
	if (rvg_graphics_device_display_refresh(g_dev, 0, &r) != RVG_OK)
		return;
	const uint32_t on = r.vblank_on != 0 && r.host_time_ns != 0;
	if (on == last_on && r.period_ns == last_period && t - last_ns < REF_REPUBLISH_NS / 2)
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

/* ---- frames into the picture memory: display 0 as it is now into a buffer, its rows PIC_STRIDE_ALIGN-aligned ----
 * The library draws it there (rvg_graphics_device_display_frame_into, lib patch 0008): the GPU's copy lands in fd 5's
 * pages, nothing is copied here. The stride is the last frame's width's (the first: the mode's); a wider frame is
 * refused with its size and drawn again once with its own. Where the library refuses the memory itself, one line
 * says so and every frame from then on is drawn into the library's memory (rvg_graphics_device_display_frame_at)
 * and copied. *count as for both (0: the current frame). Each returns 1 drawn (*w, *h, *st), 0 the frame of *count
 * still or none the buffers take, -1 not read; pic_into -2: refused, copy. */
#define PIC_STRIDE_ALIGN 256u            /* rows: as the GPU's import of the buffers wants them */
static uint32_t g_into_w;                 /* the last frame's width (the picture thread's) */
static int g_into_off;                    /* the library refused the picture memory: frames are copied */
static uint64_t g_pic_into, g_pic_cpu;    /* frames drawn into the picture memory; frames copied by the CPU */

static uint32_t pic_stride(uint32_t w)
{
	return (w * 4u + PIC_STRIDE_ALIGN - 1u) / PIC_STRIDE_ALIGN * PIC_STRIDE_ALIGN;
}

static int pic_into(uint64_t off, uint64_t *count, uint32_t *w, uint32_t *h, uint32_t *st)
{
	if (g_into_off || g_pic_fd < 0)
		return -2;
	for (int again = 0; again < 2; again++) {
		const uint32_t s = pic_stride(g_into_w);
		uint64_t c = *count;
		uint32_t fw = 0, fh = 0;
		const RvgStatus r = rvg_graphics_device_display_frame_into(g_dev, 0, &c, g_pic_fd, off, s, UMPIC_BUF_SIZE,
		    &fw, &fh);
		if (r == RVG_OK) {
			*count = c;
			if (fw < 1 || fw > UMPIC_MAX_W || fh < 1 || fh > UMPIC_MAX_H)
				return 0;                     /* 0x0: the frame of *count still, where the host has it */
			g_into_w = fw;
			*w = fw;
			*h = fh;
			*st = s;
			g_pic_into++;
			return 1;
		}
		if (r != RVG_ERR_INVALID_ARGUMENT)
			return -1;                        /* the GPU's error, as frame_at's */
		if (fw == 0 && fh == 0) {
			g_into_off = 1;
			fprintf(stderr, "reims-shell: rvg_graphics_device_display_frame_into refused the picture memory (%s): "
			    "each frame is drawn into the library's memory and copied from now on\n", rvg_status_message(r));
			return -2;
		}
		if (fw > UMPIC_MAX_W || fh > UMPIC_MAX_H || pic_stride(fw) <= s)
			return 0;                         /* larger than the buffers take */
		g_into_w = fw;                        /* wider than the last one: once more with its stride */
	}
	return -1;
}

static int pic_cpu(uint64_t off, uint64_t *count, uint32_t *w, uint32_t *h, uint32_t *st)
{
	RvgDisplayFrame *f = NULL;
	uint8_t *px = NULL;
	uint32_t fw = 0, fh = 0;
	uint64_t c = *count;
	int rc = -1;
	if (rvg_graphics_device_display_frame_at(g_dev, 0, &c, &f, &px, &fw, &fh) == RVG_OK) {
		rc = 0;
		*count = c;
		if (f && px && fw >= 1 && fw <= UMPIC_MAX_W && fh >= 1 && fh <= UMPIC_MAX_H) {
			const uint32_t s = pic_stride(fw);
			uint8_t *o = (uint8_t *)g_pic + off;   /* s * fh fits a buffer */
			if (s == fw * 4u) {
				memcpy(o, px, (size_t)s * fh);
			} else {
				for (uint32_t y = 0; y < fh; y++)
					memcpy(o + (size_t)y * s, px + (size_t)y * fw * 4u, (size_t)fw * 4u);
			}
			*w = fw;
			*h = fh;
			*st = s;
			g_pic_cpu++;
			rc = 1;
		}
	}
	rvg_display_frame_release(f);
	return rc;
}

static int pic_draw(uint64_t off, uint64_t *count, uint32_t *w, uint32_t *h, uint32_t *st)
{
	const int r = pic_into(off, count, w, h, st);
	return r != -2 ? r : pic_cpu(off, count, w, h, st);
}

/* a presented frame: display 0's newest (count 0: the current one) into a buffer neither the newest nor the host's
   (picture.h), then published. 1 drawn, 0 nothing new, -1 no frame */
static int pic_copy(uint64_t *count, uint64_t *seq)
{
	/* the host holds only what latest named: neither changes to another buffer during the draw */
	const uint32_t L = __atomic_load_n(&g_pic->latest, __ATOMIC_SEQ_CST);
	const uint32_t H = __atomic_load_n(&g_pic->hold, __ATOMIC_SEQ_CST);
	uint32_t t = 0, w = 0, h = 0, st = 0;
	while (t == L || t == H)
		t++;                                  /* t < UMPIC_NBUF: at most two of the three are taken */
	const int rc = pic_draw(UMPIC_BUF_OFF + (uint64_t)t * UMPIC_BUF_SIZE, count, &w, &h, &st);
	if (rc == 1) {
		g_pic->buf[t] = (struct umpic_buf){ .width = w, .height = h, .stride = st, .format = UMPIC_FMT_XRGB8888,
			.seq = ++*seq };
		__atomic_store_n(&g_pic->latest, t, __ATOMIC_SEQ_CST);
		g_pic_frames++;
	}
	return rc;
}

#define PIC_MIN_GAP_NS 16666667ull      /* presented frames: at most 60 a second, as a distance, not a grid */
#define PIC_FAST_NS    2000000ull       /* the look while something moves */
#define PIC_IDLE_NS    8000000ull       /* and while nothing did for PIC_ACTIVE_NS */
#define PIC_ACTIVE_NS  500000000ull
#define PIC_AWAY_NS    50000000ull      /* no viewer: only the source is kept current */

/* ---- frames: the host's frames_on (picture.h UMPIC_SRC_SURF) with lib patch 0007's presented callback ----
 * Each present the library shows (cb_presented) wakes the picture thread, which has display 0 as it is then (that
 * present or a later one) drawn into a buffer of the picture memory the host does not hold (pic_draw), names it in
 * the frame ring and wakes the host. The host's SHOWN for it (the viewer's present returned) goes back to the
 * library as that present's answer (display_shown), so the guest's next frame follows the real show. The thread
 * wakes for a present, for the host's fd 7 (its answers and looking changes) and for a source change
 * (cb_source_changed: a scanout set or blanked, the panel, a colour, a mode, a reset, which come with no present; a
 * scanout flip is shown by the host in place). Presents the host does not show one by one are answered in the
 * callback at once: the scanout (the host reads it in place), no viewer, or no frames_on (copies, as before). A
 * present the host never answers is answered by the library one period after its show. A library that tells no
 * source changes has the source asked every PIC_IDLE_NS while a viewer looks and every PIC_AWAY_NS without one. */
#define FRM_NSURF        UMPIC_NBUF      /* surfaces: the picture memory's buffers, one each (page-aligned) */
#define FRM_POLL_NS      2000000ull      /* no fd 7 from the slot: the host's answers are looked for this often
                                            while a frame is out */
#define PIC_NEVER        UINT64_MAX      /* a wait with no timer: until woken */
_Static_assert(FRM_NSURF <= UMPIC_NSURF, "the surfaces have names the host takes");
static uint64_t g_pres_newest;            /* display 0's newest present left to the thread (atomic) */
static uint64_t g_pres_raw;               /* its show time, CLOCK_MONOTONIC_RAW (atomic) */
static uint64_t g_frm_drawn, g_frm_answered, g_frm_at_once, g_frm_refused, g_frm_unshown;

static int frames_mode(void)
{
	return g_pic && g_wake_efd >= 0 && __atomic_load_n(&g_pic->frames_on, __ATOMIC_ACQUIRE) == 1;
}

static void efd_add(int fd)
{
	const uint64_t one = 1;
	if (fd >= 0 && write(fd, &one, sizeof(one)) < 0 && errno != EAGAIN)
		perror("reims-shell: eventfd");
}

static void efd_drain(int fd)
{
	uint64_t v;
	if (fd >= 0 && read(fd, &v, sizeof(v)) < 0 && errno != EAGAIN)
		perror("reims-shell: eventfd");
}

/* the picture thread's wait: until the wake eventfd or fd 7, or ns (PIC_NEVER: no timer) */
static void pic_sleep(uint64_t ns)
{
	struct pollfd pf[2] = { { .fd = g_wake_efd, .events = POLLIN }, { .fd = g_pic_hefd, .events = POLLIN } };
	const struct timespec ts = { (time_t)(ns / 1000000000ull), (long)(ns % 1000000000ull) };
	ppoll(pf, 2, ns == PIC_NEVER ? NULL : &ts, NULL);   /* a negative fd is passed over */
}

/* what display 0 shows changed (lib patch 0009; the display thread, no library lock held): the thread asks again */
static void cb_source_changed(void *ctx, uint32_t display, uint64_t count)
{
	(void)ctx;
	(void)count;
	if (display == 0)
		efd_add(g_wake_efd);
}

/* display 0's refresh (lib patch 0006; its refresh thread, which must not block and may call nothing of the
   library's): the thread is woken to publish the grid when it changed, and once a second (ref_publish) */
static void cb_refresh(void *ctx, uint32_t display, uint64_t count, uint64_t host_time_ns, uint64_t period_ns,
    bool vblank)
{
	static uint64_t last_ns, last_period;   /* display 0's refresh thread's alone */
	static int last_on = -1;
	(void)ctx;
	(void)count;
	if (display != 0 || ((int)vblank == last_on && period_ns == last_period &&
	    host_time_ns - last_ns < REF_REPUBLISH_NS))
		return;
	last_on = vblank;
	last_period = period_ns;
	last_ns = host_time_ns;
	efd_add(g_wake_efd);
}

/* CLOCK_MONOTONIC (the host's) and CLOCK_MONOTONIC_RAW (the library's) times moved across by reading both now */
static uint64_t clock_ns(clockid_t c)
{
	struct timespec ts;
	clock_gettime(c, &ts);
	return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static uint64_t raw_to_mono(uint64_t raw)
{
	const uint64_t r = clock_ns(CLOCK_MONOTONIC_RAW), m = clock_ns(CLOCK_MONOTONIC);
	return r >= raw ? (m > r - raw ? m - (r - raw) : 0) : m + (raw - r);
}

static uint64_t mono_to_raw(uint64_t mono)
{
	const uint64_t r = clock_ns(CLOCK_MONOTONIC_RAW), m = clock_ns(CLOCK_MONOTONIC);
	return m >= mono ? (r > m - mono ? r - (m - mono) : 0) : r + (mono - m);
}

/* a present shown (any library thread, no library lock held; never blocks) */
static void cb_presented(void *ctx, const RvgPresented *p)
{
	(void)ctx;
	RvgGraphicsDevice *dev = __atomic_load_n(&g_dev, __ATOMIC_ACQUIRE);
	if (!dev || !p || p->struct_size < sizeof(*p))
		return;                           /* answered by the library one period after its show */
	const int mine = p->display == 0 && p->iosurface_id != 0 && frames_mode() &&
	                 __atomic_load_n(&g_pic->looking, __ATOMIC_ACQUIRE) != 0;
	if (mine) {
		__atomic_store_n(&g_pres_raw, p->shown_ns, __ATOMIC_RELAXED);
		__atomic_store_n(&g_pres_newest, p->present, __ATOMIC_RELEASE);
	} else {
		rvg_graphics_device_display_shown(dev, p->display, p->present, p->shown_ns);
		__atomic_add_fetch(&g_frm_at_once, 1, __ATOMIC_RELAXED);
	}
	efd_add(g_wake_efd);                  /* what the display shows may have changed too */
}

/* display 0 as it is now into surface k: 1 drawn, 0 no frame, -1 not read */
static int frm_draw(uint32_t k, uint32_t *w, uint32_t *h, uint32_t *st)
{
	uint64_t c = 0;
	return pic_draw(UMPIC_BUF_OFF + (uint64_t)k * UMPIC_BUF_SIZE, &c, w, h, st);
}

/* what display 0 shows: UMPIC_SRC_REGION (its place in BAR2), UMPIC_SRC_SURF (a presented surface) or NONE */
static uint32_t frm_source(uint64_t *off, uint32_t *w, uint32_t *h, uint32_t *st)
{
	RvgDisplaySource ds = { .struct_size = sizeof(ds) };
	*off = 0;
	*w = *h = *st = 0;
	if (rvg_graphics_device_display_source(g_dev, 0, &ds) != RVG_OK)
		return UMPIC_SRC_NONE;
	if (ds.shown == RVG_DISPLAY_SHOWS_SCANOUT && ds.width >= 1 && ds.width <= UMPIC_MAX_W && ds.height >= 1 &&
	    ds.height <= UMPIC_MAX_H && ds.stride >= ds.width * 4u && (ds.stride & 3u) == 0 && (ds.offset & 3u) == 0 &&
	    ds.offset <= g_region_size && (uint64_t)ds.stride * ds.height <= g_region_size - ds.offset) {
		*off = ds.offset;
		*w = ds.width;
		*h = ds.height;
		*st = ds.stride;
		return UMPIC_SRC_REGION;
	}
	return ds.shown == RVG_DISPLAY_SHOWS_FRAME ? UMPIC_SRC_SURF : UMPIC_SRC_NONE;
}

/* the picture thread while the host's frames_on is 1; returns when it is not, or at the end */
static void frames_run(void)
{
	struct umpic_hdr *p = g_pic;
	uint64_t owner[FRM_NSURF] = { 0 };    /* the entry that has surface k out; 0: it is ours */
	struct { uint64_t seq, present; } rec[UMPIC_NDONE];   /* each entry's present, for the host's SHOWN */
	memset(rec, 0, sizeof(rec));
	uint64_t seq = __atomic_load_n(&p->frm_head, __ATOMIC_ACQUIRE);   /* the ring goes on where it is */
	uint32_t done = __atomic_load_n(&p->done_head, __ATOMIC_ACQUIRE);
	uint64_t drawn = 0, answered = 0;     /* the newest present drawn, and answered by us */
	int have = 0, published = 0;
	struct { uint32_t src, w, h, st; uint64_t off; } cur = { UMPIC_SRC_NONE, 0, 0, 0, 0 };
	fprintf(stderr, "reims-shell: frames: the host takes complete frames: each present drawn when shown, answered "
	    "when the host's viewer showed it\n");
	for (;;) {
		efd_drain(g_wake_efd);                /* first: the end and frames_on, read after it, keep their wakes */
		efd_drain(g_pic_hefd);
		if (__atomic_load_n(&g_done, __ATOMIC_ACQUIRE) || !frames_mode())
			break;
		ref_publish(now_ns());
		const int looking = __atomic_load_n(&p->looking, __ATOMIC_ACQUIRE) != 0;
		/* the host's answers: surfaces back, and SHOWN as the present's answer */
		const uint32_t head = __atomic_load_n(&p->done_head, __ATOMIC_ACQUIRE);
		if (head - done > UMPIC_NDONE)
			done = head - UMPIC_NDONE;        /* fallen behind: those are lost (the library answers them) */
		for (; done != head; done++) {
			const struct umpic_done o = p->done[done % UMPIC_NDONE];
			if ((o.flags & (UMPIC_DONE_FREE | UMPIC_DONE_BAD)) && o.surface < FRM_NSURF && owner[o.surface] == o.seq)
				owner[o.surface] = 0;
			if (o.flags & UMPIC_DONE_BAD)
				g_frm_refused++;
			const uint32_t i = (uint32_t)(o.seq % UMPIC_NDONE);
			if ((o.flags & UMPIC_DONE_SHOWN) && rec[i].seq == o.seq && rec[i].present > answered &&
			    rvg_graphics_device_display_shown(g_dev, 0, rec[i].present, mono_to_raw(o.present_ns)) == RVG_OK) {
				answered = rec[i].present;
				g_frm_answered++;
			}
			/* let go of, or refused, with no SHOWN: it will not be shown; its present is answered now */
			if ((o.flags & (UMPIC_DONE_FREE | UMPIC_DONE_BAD)) && rec[i].seq == o.seq && rec[i].present > answered) {
				rvg_graphics_device_display_shown(g_dev, 0, rec[i].present, clock_ns(CLOCK_MONOTONIC_RAW));
				answered = rec[i].present;
				g_frm_unshown++;
			}
		}
		/* what display 0 shows; a change is published first */
		uint64_t off;
		uint32_t w, h, st;
		const uint32_t src = frm_source(&off, &w, &h, &st);
		if (!published || src != cur.src || off != cur.off || w != cur.w || h != cur.h || st != cur.st) {
			cur.src = src;
			cur.off = off;
			cur.w = w;
			cur.h = h;
			cur.st = st;
			src_publish(src, off, w, h, st);
			published = 1;
			have = 0;
		}
		if (!looking)
			have = 0;                         /* the next viewer starts from the display as it is then */
		const uint64_t newest = __atomic_load_n(&g_pres_newest, __ATOMIC_ACQUIRE);
		if ((!looking || src != UMPIC_SRC_SURF) && newest > answered) {   /* left to us, and nobody shows it */
			rvg_graphics_device_display_shown(g_dev, 0, newest, __atomic_load_n(&g_pres_raw, __ATOMIC_RELAXED));
			answered = newest;
		}
		/* a new present (or a viewer's first frame) into a surface the host does not hold */
		int awaiting = 0, unread = 0;
		if (looking && src == UMPIC_SRC_SURF && (!have || newest > drawn)) {
			uint32_t k = 0;
			while (k < FRM_NSURF && owner[k])
				k++;
			if (k == FRM_NSURF) {
				awaiting = 1;                     /* all out: the host's FREE comes through fd 7 */
			} else {
				const uint64_t raw = __atomic_load_n(&g_pres_raw, __ATOMIC_RELAXED);
				uint32_t fw = 0, fh = 0, fst = 0;
				const int r = frm_draw(k, &fw, &fh, &fst);
				if (r == 1) {
					struct umpic_frame *e = &p->frm[seq % UMPIC_NFRM];
					__atomic_store_n(&e->seq, seq + 1, __ATOMIC_RELAXED);
					__atomic_store_n(&e->off, (uint64_t)UMPIC_BUF_OFF + (uint64_t)k * UMPIC_BUF_SIZE, __ATOMIC_RELAXED);
					__atomic_store_n(&e->surface, k, __ATOMIC_RELAXED);
					__atomic_store_n(&e->width, fw, __ATOMIC_RELAXED);
					__atomic_store_n(&e->height, fh, __ATOMIC_RELAXED);
					__atomic_store_n(&e->stride, fst, __ATOMIC_RELAXED);
					__atomic_store_n(&e->format, UMPIC_FMT_XRGB8888, __ATOMIC_RELAXED);
					__atomic_store_n(&e->mem, UMPIC_MEM_PIC, __ATOMIC_RELAXED);
					__atomic_store_n(&e->done_ns, newest > drawn && raw ? raw_to_mono(raw) : 0, __ATOMIC_RELAXED);
					seq++;
					__atomic_store_n(&p->frm_head, (uint32_t)seq, __ATOMIC_RELEASE);
					owner[k] = seq;
					rec[seq % UMPIC_NDONE].seq = seq;
					rec[seq % UMPIC_NDONE].present = newest;
					g_frm_drawn++;
					pic_wake();
				}
				if (r >= 0) {
					have = 1;
					drawn = newest;
				} else {
					unread = 1;
				}
			}
		}
		/* wait for a present, a source change, the refresh grid, the host's answers and looking changes, the end */
		int out = awaiting;
		for (uint32_t k = 0; k < FRM_NSURF; k++)
			out |= owner[k] != 0;
		/* a timer only for a library that tells no source changes (the source, asked above) and a draw to try again */
		uint64_t wait = g_told && !unread ? PIC_NEVER : looking ? PIC_IDLE_NS : PIC_AWAY_NS;
		if (g_pic_hefd < 0)   /* no fd 7: the host's answers read while a frame is out, else the looking flag */
			wait = out ? FRM_POLL_NS : wait < PIC_AWAY_NS ? wait : PIC_AWAY_NS;
		pic_sleep(wait);
	}
}

/*
 * What display 0 shows, asked without GPU work (rvg_graphics_device_display_source):
 *   the guest's scanout: its place in BAR2 goes into the picture memory's source; the host reads the pixels there
 *     itself, in place. Nothing is drawn or copied here.
 *   a presented surface: while the host has a viewer, each new one (the display's count moved) is drawn into a
 *     buffer (pic_draw), at most every PIC_MIN_GAP_NS; the host is woken. A scanout through a colour the guest set is
 *     reported the same way (the library's draw applies the colour); it updates when the count moves, as a presented
 *     surface does, not at the guest's writes.
 *   nothing (blank, panel off): the source says so.
 * Asked when woken: a source change (cb_source_changed; presents move the count too), the host's fd 7 (looking
 * changes), the refresh grid, the end; a frame that waits for the distance, or one the GPU did not read (tried again
 * after PIC_IDLE_NS), sets the one timer. A library that tells
 * no source changes has it asked every PIC_FAST_NS while frames came or the guest's cursor moved in the last
 * PIC_ACTIVE_NS, else every PIC_IDLE_NS; with no viewer every PIC_AWAY_NS.
 */
static void *pic_thread(void *a)
{
	(void)a;
	uint64_t count = 0, seq = 0, ds_count = 0, last_copy = 0, active = 0;
	int have = 0, published = 0;
	struct { uint32_t src, w, h, stride; uint64_t off; } cur = { UMPIC_SRC_NONE, 0, 0, 0, 0 };
	for (;;) {
		efd_drain(g_wake_efd);                  /* first: the end, frames_on and every change read after it keep
		                                           their wakes for the next wait */
		efd_drain(g_pic_hefd);
		if (__atomic_load_n(&g_done, __ATOMIC_ACQUIRE))
			break;
		if (frames_mode()) {
			frames_run();                       /* until the host's frames_on is 0 */
			have = published = 0;               /* then from the display as it is, source first */
			continue;
		}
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
		uint64_t wait = g_told && g_pic_hefd >= 0 ? PIC_NEVER : PIC_AWAY_NS;   /* no fd 7: the looking flag, read */
		if (looking && !g_told) {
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
				if (r < 0 && wait > PIC_IDLE_NS)
					wait = PIC_IDLE_NS;               /* not read (the GPU's error): tried again */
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
		pic_sleep(wait);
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
			} else if (!strcmp(tok, "ram"))
				bad = g_ram >= 0 || opt_num(v, 0, 1, &g_ram);
			else if (!strcmp(tok, "nocache"))
				bad = g_nocache >= 0 || opt_num(v, 0, 1, &g_nocache);
			else
				bad = 1;
			*eq = '=';
		}
		if (bad) {
			fprintf(stderr, "reims-shell: setting %s refused (arena=1..64, trim_mb=0..1024, lp=0..16, hz=10..240, "
			    "gperf=nopt|no_quad_lod|brilinear|rho_approx, icd=/absolute/file.json that exists, "
			    "arch=arm64|x86_64, ram=0|1, nocache=0|1, each once)\n", tok);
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
	    "VK_DRIVER_FILES %s, guest arch %s, refresh %d Hz, guest RAM %s, nocache %s\n", a, t, l,
	    g_gperf ? g_gperf : "off", g_icd[0] ? g_icd : "off", g_arch == RVG_GUEST_ARCH_ARM64 ? "arm64" : "x86_64",
	    g_hz > 0 ? g_hz : 60, g_ram == 1 ? "on" : "off", g_nocache == 1 ? "on" : "off");
	return 0;
}

/* the device with the callbacks' whole table. A library built before lib patch 0009 refuses that size and is given
   the table it knows, with no source_changed: it tells no source changes, so the picture thread asks on a timer */
static RvgStatus dev_create(const RvgGraphicsDeviceConfig *cfg, RvgGraphicsCallbacks *cb)
{
	RvgStatus st = rvg_graphics_device_create(cfg, &g_dev);
	if (st == RVG_ERR_INVALID_ARGUMENT) {
		cb->struct_size = RVG_GRAPHICS_CALLBACKS_SIZE_BEFORE_SOURCE_CHANGED;
		st = rvg_graphics_device_create(cfg, &g_dev);
	}
	g_told = st == RVG_OK && cb->struct_size == sizeof(*cb) && cb->source_changed != NULL;
	if (st == RVG_OK && g_pic)
		fprintf(stderr, "reims-shell: %s\n", g_told ?
		    "the library tells source changes: what display 0 shows is asked only then, with no timer" :
		    "the library tells no source changes (built before lib patch 0009): what display 0 shows is asked every "
		    "2 to 50 ms");
	return st;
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
	/* before the create: the cursor callbacks may come from then on; and before vfu_take_dma: the RAM file may
	   get fd 5, which pic_open would close when the slot gave no picture memory */
	pic_open();
	/* ram=1: the slot's DMA_MAP of guest RAM comes right after VERSION, before the create, which takes it as the
	   device's memory map: the file mapped read-write, never executable, kept mapped until the process exits */
	RvgMemoryRange ram_range = { 0 };
	RvgMemoryRangeFile ram_file = { .fd = -1 };
	const RvgMemoryMap ram_map = { &ram_range, 1 };
	const int with_ram = g_ram == 1;
	if (g_nocache == 1 && !with_ram) {
		fprintf(stderr, "reims-shell: nocache=1 needs ram=1 (without guest RAM there is no cache to leave out): "
		    "not starting\n");
		return 1;
	}
	if (with_ram) {
		struct vfu_dma dm;
		g_vd.sock = SHELL_SOCK_FD;
		const int tr = vfu_take_dma(&g_vd, &dm, SHELL_DMA_WAIT_MS);
		if (tr != 0) {
			fprintf(stderr, "reims-shell: ram=1 but no valid DMA_MAP of guest RAM right after VERSION (%d): "
			    "not starting\n", tr);
			return 1;
		}
		void *p = mmap(NULL, dm.size, PROT_READ | PROT_WRITE, MAP_SHARED, dm.fd, (off_t)dm.offset);
		struct stat rst;
		if (p == MAP_FAILED || fstat(dm.fd, &rst) != 0) {
			perror("reims-shell: mapping guest RAM");
			return 1;
		}
		g_ram_ino = rst.st_ino;
		g_ram_dev = rst.st_dev;
		ram_range = (RvgMemoryRange){ .physical_address = dm.address, .physical_length = dm.size,
			.host_address = p };
		ram_file = (RvgMemoryRangeFile){ .fd = dm.fd, .flags = 0, .offset = dm.offset };
		fprintf(stderr, "reims-shell: guest RAM taken: %llu MiB at %#llx, read-write (this process can read and "
		    "write all of the guest's memory)\n", (unsigned long long)(dm.size >> 20),
		    (unsigned long long)dm.address);
	}
	g_into_w = mw;              /* the first frame's stride: the mode's */
	RvgGraphicsCallbacks cb = { .struct_size = sizeof(cb), .ctx = NULL, .raise_interrupt = cb_raise,
		.cursor_glyph = g_pic ? cb_cursor_glyph : NULL, .cursor_show = g_pic ? cb_cursor_show : NULL,
		.cursor_move = g_pic ? cb_cursor_move : NULL, .refresh = g_pic && g_wake_efd >= 0 ? cb_refresh : NULL,
		.presented = g_pic ? cb_presented : NULL,
		.source_changed = g_pic && g_wake_efd >= 0 ? cb_source_changed : NULL };
	const RvgGraphicsDeviceConfig cfg = {
		.struct_size = sizeof(cfg), .callbacks = &cb, .window = NULL, .memory_map = with_ram ? &ram_map : NULL,
		.memory_files = with_ram ? &ram_file : NULL,
		.guest_arch = g_arch == RVG_GUEST_ARCH_ARM64 ? RVG_GUEST_ARCH_ARM64 : RVG_GUEST_ARCH_X86_64,
		.display_count = 1, .headless_mode_width = (uint16_t)mw, .headless_mode_height = (uint16_t)mh,
		.headless_refresh_mhz = g_hz > 0 ? (uint32_t)g_hz * 1000u : 0,   /* 0: 60 Hz */
	};
	RvgStatus st = dev_create(&cfg, &cb);
	if (st != RVG_OK) {
		fprintf(stderr, "reims-shell: rvg_graphics_device_create: %s (%u): not starting\n", rvg_status_message(st), st);
		return 1;
	}
	drv_line();
	{   /* what the device offers (reims offers SURFACE_PAGES and SURFACE_CACHE together, over guest RAM only) */
		const uint32_t lo = rvg_graphics_device_mmio_read(g_dev, SHELL_REG_FEATURES_LO);
		const uint32_t hi = rvg_graphics_device_mmio_read(g_dev, SHELL_REG_FEATURES_HI);
		fprintf(stderr, "reims-shell: features %#010x %#010x: SURFACE_PAGES %s, SURFACE_CACHE %s%s\n", hi, lo,
		    lo & SHELL_FEATURE_SURFACE_PAGES ? "offered" : "not offered",
		    lo & SHELL_FEATURE_SURFACE_CACHE ? "offered" : "not offered",
		    with_ram ? "" : " (no guest RAM: ram=1)");
		if (g_nocache == 1)
			fprintf(stderr, "reims-shell: nocache=1: the guest reads FEATURES_LO %#010x, without "
			    "SURFACE_CACHE: surfaces in place have no device cache, the GPU draws into their pages\n",
			    lo & ~SHELL_FEATURE_SURFACE_CACHE);
	}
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
	efd_add(g_wake_efd);                    /* the picture thread sleeps with no timer */
	if (have_ct)
		pthread_join(ct, NULL);
	if (have_pt)
		pthread_join(pt, NULL);
	if (g_pic)
		fprintf(stderr, "reims-shell: end: picture memory: %llu presented frames published, %llu source changes, "
		    "%llu cursor images (%llu refused); frames drawn into the picture memory %llu, copied by the CPU %llu\n",
		    (unsigned long long)g_pic_frames, (unsigned long long)g_pic_sources, (unsigned long long)g_pic_glyphs,
		    (unsigned long long)g_pic_glyphs_bad, (unsigned long long)g_pic_into, (unsigned long long)g_pic_cpu);
	if (g_pic)
		fprintf(stderr, "reims-shell: end: frames: %llu presents drawn into the ring, %llu answered by the host's "
		    "SHOWN, %llu answered at once (scanout, no viewer or no frames_on), %llu answered when let go of without "
		    "SHOWN, %llu refused by the host\n", (unsigned long long)g_frm_drawn, (unsigned long long)g_frm_answered,
		    (unsigned long long)__atomic_load_n(&g_frm_at_once, __ATOMIC_RELAXED), (unsigned long long)g_frm_unshown,
		    (unsigned long long)g_frm_refused);
	frame_poll(1);
	print_counts();
	fprintf(stderr, "reims-shell: end: vfu_run %d, irqs_dropped %llu\n", rc, (unsigned long long)g_vd.irqs_dropped);
	if (g_snap_s)
		fprintf(stderr, "reims-shell: end: pictures %llu written, %llu failed\n", (unsigned long long)g_snaps_written,
		    (unsigned long long)g_snaps_failed);
	rvg_write_counts();
	finish(rc == 0 ? 0 : 2);
}
