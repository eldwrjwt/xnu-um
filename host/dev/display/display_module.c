/*
 * Glue between the display/input backends and host/core (UM_HOST_MODULE, um_dev_register).
 *
 *   --display [sink=headless|sdl][,png=<dir>][,pngmax=<n>][,pngms=<ms>][,modes=1280x800:1920x1080[@<hz>]][,refresh=<hz>|auto][,fbs=<n>][,punch=0][,idlescan=<n>]
 *             [,input=<script file>][,share=<unix socket path>][,sharerw=1][,vnc=<unix socket path>][,vncms=<ms>][,clip=0][,resize=0][,resizemax=<w>x<h>][,resizewait=<s>][,uhp=<unix socket path>][,perfms=<ms>][,off=1]
 *             [,pic=1]
 *
 * share=PATH: live zero-copy scanout for a local viewer (share.c, umshare.h, umview.c): a filesystem AF_UNIX
 * socket (mode 0600 in a directory of ours with mode 0700, same uid only; never a network socket). The path must not
 * exist. The viewer's keyboard and pointer go to input0 (share v3; umview --window). perfms=N logs the
 * per-frame cost counters (bytes copied / scanned / encoded, CPU time, latency) every N ms.
 *
 * Scanout is zero-copy when the guest's primary plane is a plain packed fb (UMFramebuffer): the sink reads guest VRAM
 * (RAM memfd pages) directly. Headless without png= does no pixel work at all; png= checks for a changed frame
 * every pngms (default 500 ms).
 *
 * vnc=PATH: interactive RFB 3.8 (VNC) viewer on a filesystem AF_UNIX socket (vnc.c): the directory must be ours
 * with mode 0700, the socket is mode 0600, peers of another uid are refused, and there is no TCP listener. Keyboard
 * and pointer go to input0. Remote use: ssh -L 127.0.0.1:5900:/abs/path/view.sock host, then a VNC client on
 * localhost:5900 (run-macos.sh VIEW=1 prints the line). vncms=N: at most one update per N ms (default 33, -1: every
 * vblank); pointer and keyboard are never delayed. Encodings: ZRLE (zlib from the system libz.so.1, dlopen'ed;
 * pick it in the client for ssh-tunnelled use), Hextile, Raw. Any client keyboard layout types into the guest's US
 * layout by keysym (Latin-1 and the euro sign via Option keys). XNU_UM_VNC_ZLEVEL=1..9: zlib level (default 6).
 * Clipboard (dev_display.h 1.2): with vnc=, UTF-8 text goes both ways between the client (ClientCutText /
 * ServerCutText, Latin-1, or the Extended Clipboard pseudo-encoding, UTF-8) and the guest's clipboard agent
 * (drivers/UMDisplay/clip), at most 1 MiB per direction, only while a client is connected. clip=0: none.
 * Resize: with vnc=, a client's SetDesktopSize (ExtendedDesktopSize) becomes the guest's preferred mode, up to
 * resizemax (default 2560x1600, which also sizes the framebuffer: address space, touched only as far as the mode in
 * use). On by default with vnc= (resize=0 turns it off); off, the modes and the framebuffer stay as configured. The guest's
 * follower (drivers/UMDisplay/clip/umresize) switches to the new mode; resizewait (default 30 s, 1..120) is how long
 * a request waits for that before the client gets status 2.
 * Refresh: refresh=HZ (10..240) for every mode without its own @HZ; default 60 Hz. refresh=auto: with vnc= as
 * the only live sink (no share=, uhp= or sdl), 1000/vncms Hz, capped at 60 (30 Hz with the default vncms=33), because the
 * viewer never gets more updates than that and WindowServer's software compositor works per refresh.
 * lookms=N (1..16, default 0 = off): with pic=1 and the guest's scanout shown, for 250 ms after a share viewer's
 * input the scanout is also hashed every N ms between the vblanks; a change is sent once a look finds the drawing
 * stopped (the next look sees nothing new), not half drawn. Its cost is in the "umdisplay: look" line.
 * vbphase=MS (1..16, default 0 = off): with pic=1 and a device that publishes the guest's vblanks (picture.h ref_*,
 * reims-shell), the host's vblank (its look at the picture) comes MS ms after each of the guest's, at the guest's
 * rate, instead of on its own grid, whose phase against the guest's is chance. Without those fields: its own grid.
 * frames=1 (default 0 = off): with pic=1 the host offers the device its frame ring (picture.h UMPIC_SRC_SURF): each
 * complete frame, a surface in the memory BAR or the picture memory, is sent to the share viewer at once from there
 * and answered with SHOWN (the viewer's present returned) and FREE (everyone let go of it). A device without it, or
 * with it off, is as before.
 * uhp=PATH: a host program that speaks UHP (OSPrism's Unified Host Protocol, v1-draft rev 4; uhp.c) shows the picture
 * and sends keyboard and pointer: a filesystem AF_UNIX socket with the rules of vnc= and share=. Changed pixels are
 * copied into the host's shared buffers at the vblank. The size stays the guest's. Default: off.
 * XNU_UM_VNC_AB=1 (measurement): log per connection what Hextile, Raw and ZRLE at level 1 would have sent for a ZRLE
 * client's damage.
 *
 * pic=1: the picture is the PCI slot's device's (--pci-slot ...,pic=1; include/um/picture.h): its frames and its
 * cursor go to vnc=, share= and png= in place of the guest framebuffer, and display0 tells the guest it has no
 * display connected (UMFramebuffer offline), so the device's display is the guest's only one. The display's size
 * and the pointer's range follow the device's frames; resize= is off. The in-process SDL sink still shows the
 * guest framebuffer. Without a slot picture (no pic=1 there, or no slot): one line, and the guest framebuffer.
 *
 * input=FILE replays a scripted keyboard/pointer session into input0 once the guest opens it (inscript.c; a file,
 * nothing listens).
 *
 * lat=1 (measurement, default 0): the time from a share viewer's input to the first changed frame it shows, split
 * into steps (viewer -> host, host -> input0, input0 -> the guest takes it, the guest's answer -> a change seen at a
 * vblank, -> shown), logged as "umdisplay: lat" lines (all inputs and per kind) every 10 s and when the viewer
 * leaves. It polls input0's tail every 1 ms.
 *
 * Registers "display0" (include/um/dev_display.h) and "input0" (include/um/dev_input.h). The backends are
 * created when the kernel opens them (UMFramebuffer: ops->dev_open("display0")). Default sink: headless,
 * without PNG output.
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "runtime.h"
#include "umdisplay.h"

#define UMIN_EVENTS 1024u

static struct umdisp_config g_cfg;
static char g_png_dir[1024];
static char g_share_path[108];
static char g_vnc_path[108];
static char g_uhp_path[108];
static struct umdisp_dev *g_disp;
static struct umin_dev *g_in;
static char g_in_script[1024];
static pthread_t g_script_thr;
static int g_script_running;
static volatile int g_script_stop;
static int g_pic;   /* pic=1: the picture memory of the PCI slot's device is the picture */

static void *script_main(void *arg)
{
	struct umin_dev *in = arg;
	unsigned n = 0;
	int r = umin_script_run(in, g_in_script, &g_script_stop, &n);
	if (r < 0)
		um_log("input0: script %s: %s", g_in_script, strerror(-r));
	else
		um_log("input0: script %s: %u commands replayed%s", g_in_script, n, r ? " (stopped)" : "");
	return NULL;
}

struct umdisp_dev *umdisp_module_device(void)
{
	return __atomic_load_n(&g_disp, __ATOMIC_ACQUIRE);
}

static void *pa_to_hva(void *ctx, uint64_t pa, uint64_t len)
{
	(void)ctx;
	uint64_t base = um_physmem_base(), size = um_physmem_size();
	if (pa < base || len > size || pa - base > size - len) {
#ifdef UM_HAVE_GPU_WINDOW
		if (um_gpu_pa_in_window(pa, len))
			return um_phys_to_host(pa); /* the window is linear in the physmap too */
#endif
		return NULL;
	}
	return um_phys_to_host(pa);
}

static void raise_irq(void *ctx)
{
	um_dev_irq((uint32_t)(uintptr_t)ctx);
}

/* exact guest-RAM write tracking, if the runtime provides it (userfaultfd async write-protect on the
   task mappings + PAGEMAP_SCAN). Weak: where it is absent, display0 hashes the framebuffer to find changes. */
int um_phys_dirty_pages(uint64_t pa, uint64_t len, void (*cb)(void *arg, uint64_t pa, uint64_t len), void *arg)
	__attribute__((weak));

int um_phys_track(uint64_t pa, uint64_t len) __attribute__((weak));

static int dirty_pages(void *ctx, uint64_t pa, uint64_t len, void (*cb)(void *arg, uint64_t pa, uint64_t len), void *arg)
{
	(void)ctx;
	return um_phys_dirty_pages(pa, len, cb, arg);
}

static int track_pages(void *ctx, uint64_t pa, uint64_t len)
{
	(void)ctx;
	return um_phys_track(pa, len);
}

void umdev_env_from_info(struct umdev_env *e, const struct um_dev_info *info)
{
	memset(e, 0, sizeof(*e));
	e->shm = um_phys_to_host(info->shm_pa);
	e->shm_size = info->shm_size;
	e->shm_pa = info->shm_pa;
	e->pa_to_hva = pa_to_hva;
	e->ram_fd = um_physmem_fd();
	e->ram_phys_base = um_physmem_base();
	e->ram_size = um_physmem_size();
	e->raise_irq = raise_irq;
	e->dirty_pages = um_phys_dirty_pages ? dirty_pages : NULL;
	e->track_pages = um_phys_dirty_pages && um_phys_track ? track_pages : NULL;
	e->ctx = (void *)(uintptr_t)info->dev_id;
	e->gpu_fd = -1;
#ifdef UM_HAVE_GPU_WINDOW
	{
		uint64_t gpa, gsz;
		int gfd;
		if (um_gpu_window(&gpa, &gsz, &gfd)) {
			e->gpu_fd = gfd;
			e->gpu_phys_base = gpa;
			e->gpu_size = gsz;
		}
	}
#endif
}

static int64_t darwin_err(int r)
{
	return r < 0 ? um_err(-r) : 0;
}

static int64_t disp_open(void *ctx, struct um_dev_info *info)
{
	(void)ctx;
	if (g_disp)
		return -16; /* EBUSY: one opener (UMFramebuffer) */
	struct umdev_env env;
	umdev_env_from_info(&env, info);
	struct umdisp_config c = g_cfg;
	c.input = g_in;
	if (g_pic) {
		struct um_picture pp;
		if (um_picture_get(&pp) == 0 && pp.size == UMPIC_SIZE) {
			c.pic_map = pp.map;
			c.pic_fd = pp.fd;
			c.pic_efd = pp.efd;
			c.pic_hefd = pp.hefd;
			c.pic_bar_fd = pp.bar_fd;
			c.pic_bar_off = pp.bar_off;
			c.pic_bar_len = pp.bar_len;
		} else {
			um_log("display0: pic=1 but the PCI slot has no picture memory (--pci-slot ...,pic=1): the guest "
			       "framebuffer is shown");
		}
	}
	struct umdisp_dev *d = NULL;
	int r = umdisp_create(&env, &c, &d);
	if (r < 0)
		return darwin_err(r);
	__atomic_store_n(&g_disp, d, __ATOMIC_RELEASE);
	if (um_verbose)
		um_log("display0: shm %#llx+%#llx, irq %u, sink %s", (unsigned long long)info->shm_pa,
		       (unsigned long long)info->shm_size, info->irq_line, c.sink == UMDISP_SINK_SDL ? "sdl" : "headless");
	return 0;
}

static void disp_notify(void *ctx, uint32_t q)
{
	(void)ctx;
	struct umdisp_dev *d = umdisp_module_device();
	if (d)
		umdisp_notify(d, q);
}

static int64_t disp_close(void *ctx)
{
	(void)ctx;
	struct umdisp_dev *d = __atomic_exchange_n(&g_disp, NULL, __ATOMIC_ACQ_REL);
	if (d)
		umdisp_destroy(d);
	return 0;
}

static int64_t in_open(void *ctx, struct um_dev_info *info)
{
	(void)ctx;
	if (g_in)
		return -16;
	struct umdev_env env;
	umdev_env_from_info(&env, info);
	int r = umin_create(&env, UMIN_EVENTS, 1, &g_in);
	if (r < 0)
		return darwin_err(r);
	if (g_disp)
		umdisp_set_input(g_disp, g_in);
	if (g_in_script[0]) {
		g_script_stop = 0;
		g_script_running = pthread_create(&g_script_thr, NULL, script_main, g_in) == 0;
	}
	return 0;
}

static void in_notify(void *ctx, uint32_t q)
{
	(void)ctx;
	if (g_in)
		umin_notify(g_in, q);
}

static int64_t in_close(void *ctx)
{
	(void)ctx;
	if (g_script_running) {   /* the script pushes into g_in: stop it before the device goes */
		g_script_stop = 1;
		pthread_join(g_script_thr, NULL);
		g_script_running = 0;
	}
	if (g_disp)
		umdisp_set_input(g_disp, NULL);
	if (g_in)
		umin_destroy(g_in);
	g_in = NULL;
	return 0;
}

/* "1280x800:1920x1080@60" -> modes (first one preferred); a mode without @HZ gets the display's refresh */
static void parse_modes(const char *s)
{
	char buf[256];
	snprintf(buf, sizeof(buf), "%s", s);
	char *save = NULL;
	for (char *t = strtok_r(buf, ":;/ ", &save); t && g_cfg.nmodes < UMDISP_MAX_MODES; t = strtok_r(NULL, ":;/ ", &save)) {
		unsigned w = 0, h = 0;
		if (sscanf(t, "%ux%u", &w, &h) != 2 || w < 320 || h < 200 || w > 8192 || h > 8192)
			continue;
		struct umdisp_mode *m = &g_cfg.modes[g_cfg.nmodes++];
		m->width = w;
		m->height = h;
		const char *at = strchr(t, '@');
		unsigned hz = at ? (unsigned)strtoul(at + 1, NULL, 10) : 0;
		m->refresh_mhz = hz >= 10 && hz <= 240 ? hz * 1000u : 0;   /* 0: the display's refresh (normalize) */
		m->flags = g_cfg.nmodes == 1 ? UMDISP_MODE_PREFERRED : 0;
	}
}

static void display_install(struct um_hostops *ops)
{
	(void)ops;
	const char *o = um_opt_get("display", 0);
	char v[256];
	int refresh_auto = 0;
	memset(&g_cfg, 0, sizeof(g_cfg));
	g_cfg.vsync_thread = 1;
	g_cfg.resize = 1;   /* viewer-driven resize: on by default; resize=0 turns it off */
	g_cfg.sink = UMDISP_SINK_HEADLESS;
	if (o) {
		if (um_opt_kv(o, "off", v, sizeof(v)) && atoi(v))
			return;
		if (um_opt_kv(o, "sink", v, sizeof(v)) && !strcmp(v, "sdl")) {
#ifdef UM_FAST
			fprintf(stderr, "umdisplay: sink=sdl is not possible in the fast mode; use the viewer socket (vnc=PATH)\n");
			exit(2);
#endif
			g_cfg.sink = UMDISP_SINK_SDL;
		}
		if (um_opt_kv(o, "png", g_png_dir, sizeof(g_png_dir)))
			g_cfg.png_dir = g_png_dir;
		if (um_opt_kv(o, "pngmax", v, sizeof(v)))
			g_cfg.png_max = (uint32_t)strtoul(v, NULL, 0);
		um_opt_kv(o, "input", g_in_script, sizeof(g_in_script));
		if (um_opt_kv(o, "pngms", v, sizeof(v)))
			g_cfg.png_interval_ms = (uint32_t)strtoul(v, NULL, 0);
		if (um_opt_kv(o, "fbs", v, sizeof(v)))
			g_cfg.fb_count = (uint32_t)strtoul(v, NULL, 0);
		if (um_opt_kv(o, "share", g_share_path, sizeof(g_share_path)))
			g_cfg.share_path = g_share_path;
		if (um_opt_kv(o, "vnc", g_vnc_path, sizeof(g_vnc_path)))
			g_cfg.vnc_path = g_vnc_path;
		if (um_opt_kv(o, "uhp", g_uhp_path, sizeof(g_uhp_path)))
			g_cfg.uhp_path = g_uhp_path;
		if (um_opt_kv(o, "clip", v, sizeof(v)))
			g_cfg.no_clip = atoi(v) == 0;
		if (um_opt_kv(o, "resize", v, sizeof(v)))
			g_cfg.resize = atoi(v) != 0;
		if (um_opt_kv(o, "resizemax", v, sizeof(v))) {
			unsigned w = 0, h = 0;
			if (sscanf(v, "%ux%u", &w, &h) == 2 && w >= 640 && h >= 480 && w <= 4096 && h <= 2304) {
				g_cfg.resize_max_w = w;
				g_cfg.resize_max_h = h;
			}
		}
		if (um_opt_kv(o, "resizewait", v, sizeof(v))) {
			unsigned s = (unsigned)strtoul(v, NULL, 0);
			if (s >= 1 && s <= 120)
				g_cfg.resize_wait_ms = s * 1000u;
		}
		if (um_opt_kv(o, "vncms", v, sizeof(v)))
			g_cfg.vnc_interval_ms = (int32_t)strtol(v, NULL, 0);
		if (um_opt_kv(o, "sharerw", v, sizeof(v)))
			g_cfg.share_rw = atoi(v) != 0;
		if (um_opt_kv(o, "idlescan", v, sizeof(v)))
			g_cfg.idle_scan_div = (uint32_t)strtoul(v, NULL, 0);
		if (um_opt_kv(o, "punch", v, sizeof(v)))
			g_cfg.no_punch = atoi(v) == 0;
		if (um_opt_kv(o, "damagestat", v, sizeof(v)))
			g_cfg.damage_stat = atoi(v) != 0;
		if (um_opt_kv(o, "lookms", v, sizeof(v))) {
			const unsigned long ms = strtoul(v, NULL, 10);
			g_cfg.look_ms = ms <= 16 ? (uint32_t)ms : 0;
		}
		if (um_opt_kv(o, "vbphase", v, sizeof(v))) {
			const unsigned long ms = strtoul(v, NULL, 10);
			g_cfg.vb_phase_ms = ms <= 16 ? (uint32_t)ms : 0;
		}
		if (um_opt_kv(o, "frames", v, sizeof(v)))
			g_cfg.frames = atoi(v) != 0;
		if (um_opt_kv(o, "lat", v, sizeof(v)))
			g_cfg.lat = atoi(v) != 0;
		if (um_opt_kv(o, "pic", v, sizeof(v)))
			g_pic = atoi(v) != 0;
		if (um_opt_kv(o, "perfms", v, sizeof(v)))
			g_cfg.perf_log_ms = (uint32_t)strtoul(v, NULL, 0);
		/* modes are separated by ':' or '/' because ',' separates options */
		if (um_opt_kv(o, "modes", v, sizeof(v)))
			parse_modes(v);
		if (um_opt_kv(o, "refresh", v, sizeof(v))) {
			unsigned hz = (unsigned)strtoul(v, NULL, 10);
			if (!strcmp(v, "auto"))
				refresh_auto = 1;
			else if (hz >= 10 && hz <= 240)
				g_cfg.refresh_mhz = hz * 1000u;
		}
	}
	/* Opt-in (refresh=auto): with the VNC viewer as the only live sink the display runs at the
	   viewer's update cap (vncms, 30 Hz by default): VNC never delivers more frames than that,
	   and WindowServer's software compositor works per refresh. An SDL, share or UHP viewer keeps 60.
	   */
	if (refresh_auto && !g_cfg.refresh_mhz && g_cfg.vnc_path && !g_cfg.share_path && !g_cfg.uhp_path &&
	    g_cfg.sink != UMDISP_SINK_SDL) {
		int32_t ms = g_cfg.vnc_interval_ms ? g_cfg.vnc_interval_ms : 33;
		uint32_t hz = ms > 0 ? (uint32_t)(1000 / ms) : 60;
		g_cfg.refresh_mhz = (hz < 10 ? 10 : hz > 60 ? 60 : hz) * 1000u;
	}
	um_log("display: refresh %u Hz%s", (g_cfg.refresh_mhz ? g_cfg.refresh_mhz : 60000) / 1000,
	       refresh_auto ? " (refresh=auto)" : "");
	struct um_dev_backend disp = { .name = "display0", .type = UMDISP_DEV_TYPE, .nqueues = 1,
	                               .shm_size = umdisp_shm_size(&g_cfg), .open = disp_open,
	                               .notify = disp_notify, .close = disp_close };
	struct um_dev_backend in = { .name = "input0", .type = UMIN_DEV_TYPE, .nqueues = 1,
	                             .shm_size = umin_shm_size(UMIN_EVENTS), .open = in_open,
	                             .notify = in_notify, .close = in_close };
	if (um_dev_register(&disp) || um_dev_register(&in))
		um_log("display: device registry full");
}
UM_HOST_MODULE(display, 300, display_install);
