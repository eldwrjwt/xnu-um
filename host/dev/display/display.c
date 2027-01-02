/*
 * Host display backend: vsync tick, plane latching, composition (primary + cursor), sinks
 * (headless PNG dump on content change, or SDL2 window).
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#define _GNU_SOURCE
#include "umdisplay.h"
#include "umshare.h"
#include "um_falloc.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/uio.h>
#include <unistd.h>
#include <time.h>

#define ALIGN_UP(x, a) (((x) + (uint64_t)(a) - 1) & ~((uint64_t)(a) - 1))

_Static_assert(sizeof(struct umdisp_damage) == 18 * 8, "dev_display.h 1.1 must keep the 1.0 shm layout");
_Static_assert(offsetof(struct umdisp_shm, clip) == 1000 && sizeof(struct umdisp_shm) == 1096,
               "dev_display.h 1.2 must keep the 1.1 shm layout");

/* damage tiles (host-side change detection when the guest does not report damage) */
#define TILE 64u
#define STRIP 8u                    /* rows per hashed strip: write tracking rehashes only the strips it saw written */
#define NSTRIP (TILE / STRIP)
#define DIRTY_PNG   1u
#define DIRTY_SHARE 2u
#define DIRTY_STAT  4u   /* cfg.damage_stat (measurement only) */
#define DIRTY_VNC   8u   /* RFB viewer (vnc.c) */
#define DIRTY_UHP   16u  /* UHP host (uhp.c) */
#define DIRTY_ALL   (DIRTY_PNG | DIRTY_SHARE | DIRTY_STAT | DIRTY_VNC | DIRTY_UHP)
#define LAT_RING    64u
#define LAT_NSTEP   7u           /* lat=1: the steps of struct lat_done, in lat_names order */
#define LAT_POLL_NS 1000000ull   /* lat=1: input0's tail is looked at this often */
#define LAT_MAX     (1u << 16)   /* lat=1: samples kept */
#define LAT_LOG_NS  10000000000ull
#define LOOK_FOR_NS 250000000ull  /* lookms: how long after an input the scanout is looked at between vblanks */

struct umdisp_dev {
	struct umdev_env env;
	struct umdisp_config cfg;
	struct umdisp_shm *shm;
	pthread_mutex_t lock;
	pthread_t thread;
	int thread_running;
	_Atomic int stop;
	uint32_t *frame;           /* composed XRGB8888 (allocated only when the planes need composing) */
	uint32_t fw, fh;
	const uint32_t *view;      /* last frame: d->frame, or the guest fb itself (zero-copy scanout) */
	uint64_t next_png_ns;      /* vsync thread: next PNG change check (cfg.png_interval_ms) */
	uint64_t ncomposed, nzerocopy; /* statistics */
	uint32_t path_key;         /* last scanout path + mode, to log path changes once (scanout_path()) */
	struct umin_dev *input;    /* gets the absolute-pointer range on mode changes (d->lock) */
	uint64_t frames_written;
	struct umdisp_sdl *sdl;
	/* P0 accounting and damage */
	struct umdisp_perf perf;
	uint64_t next_perf_ns;
	uint64_t *tile_hash;       /* content hash per STRIP-row strip of each TILE x TILE tile ([tile][strip]) */
	uint8_t *tile_dirty;       /* DIRTY_* bits per tile, cleared by each consumer */
	uint32_t ntx, nty;
	int tiles_valid;
	uint32_t clean_scans;      /* consecutive hash scans that found nothing (idle backoff) */
	uint32_t band;             /* next band of the idle round-robin scan */
	uint8_t *trk_rows;         /* tracked mode: tile strips with a written byte this frame ([tile][strip], as tile_hash) */
	uint32_t trk_marks;        /* tracked mode: strips marked this frame */
	uint64_t trk_safety_ns;    /* tracked mode: next slow safety band */
	uint32_t trk_band;
	int trk_on;                /* the runtime tracks the VRAM window (env.track_pages accepted it) */
	uint64_t src_key;          /* primary source identity (pointer, size, stride, format, req_gen) */
	uint64_t cur_key_png, cur_key_share, cur_key_stat; /* cursor state each consumer last saw */
	/* live scanout share */
	struct umdisp_share *share;
	int share_live;
	uint64_t share_seq;
	uint64_t lat_seq[LAT_RING], lat_vb[LAT_RING];
	uint8_t *ram_hva;          /* host VA of guest RAM fd offset 0 (px_off), NULL if no fd */
	uint64_t punched;          /* framebuffer bytes given back to the host at create */
	/* boot timeline: host CLOCK_MONOTONIC at umdisp_create (host start), events logged once */
	uint64_t t0_ns;
	uint32_t ev_done;
	/* zero-copy view of the last multi-segment PAGES source: its segments remapped into one host VA run (pages_remap),
	   reused while the page list is unchanged */
	struct umdisp_seg *pv_sg;
	uint32_t pv_n;
	uint64_t pv_need, pv_len;
	uint8_t *pv_va;
	uint32_t pv_gen;           /* changes with every rebuilt view (never 0): umshare seg_gen */
	uint32_t share_seg_gen;    /* list the current viewer has (0: none) */
	struct umshare_seg *share_segs; /* UMSHARE_MAX_SEGS, allocated on first use */
	/* RFB viewer (vnc.c) */
	struct umdisp_vnc *vnc;
	int vnc_ready, vnc_full, vnc_cpseudo; /* this vblank: the client takes an update; send all; draws its cursor */
	uint64_t cur_key_vnc;
	uint32_t vnc_cur_gen, vnc_cur_w, vnc_cur_h;
	uint64_t vnc_cur_hash;
	struct umdisp_rect vnc_cur_rect;      /* blended cursor the client has (no Cursor pseudo-encoding) */
	int vnc_cur_drawn;
	uint64_t vnc_next_ns;                 /* rate cap (cfg.vnc_interval_ms): no RFB pixel work before this */
	/* UHP host (uhp.c) */
	struct umdisp_uhp *uhp;
	uint64_t uhp_src_key, uhp_cur_key;    /* the source, and the cursor drawn into it (1: none), last sent */
	struct umdisp_rect uhp_cur_rect;      /* where that cursor is */
	/* clipboard (dev_display.h 1.2): only with a viewer (shm->clip.size != 0) */
	uint32_t clip_guest_seq;              /* guest_seq of the last guest text taken */
	uint64_t clip_to_guest, clip_to_guest_bytes, clip_to_client, clip_to_client_bytes, clip_retries, clip_bad;
	/* resize: the viewer's SetDesktopSize becomes the guest's preferred mode. Two dynamic slots after the static
	   modes, alternating, so the slot the guest is in never changes under it */
	int rs_on;
	uint32_t rs_nstatic;
	uint32_t rs_slot;                     /* 1 + the offered modes[] index the guest has not taken yet (0: none) */
	uint64_t rs_offer_ns;
	uint64_t rs_offers, rs_taken;
	/* picture memory (cfg.pic_map, picture.h): the device's frames and cursor are the picture */
	struct umpic_hdr *pic;
	uint32_t pic_cur;                     /* the buffer held and taken, or UMPIC_NONE */
	struct umpic_buf pic_desc;            /* its description, copied once when taken */
	int pic_ok;                           /* pic_desc passed the checks: there is a picture */
	int pic_dirty;                        /* a buffer was taken since the last damage scan */
	int pic_wait;                         /* this tick: a newer buffer waits for the share viewer's ACK */
	uint32_t pic_w, pic_h;                /* the display's size: the last good frame's (before it: the mode's) */
	uint32_t pic_cseq;                    /* the cursor sequence count last taken */
	struct { uint32_t show, slot, w, h, gen, hot_x, hot_y; int32_t x, y; } pic_cursor; /* checked copy */
	uint64_t pic_share_seq, pic_share_acked, pic_share_ns; /* the share viewer reads a buffer until it ACKs */
	uint64_t pic_frames, pic_bad, pic_retries, pic_cursor_bad;
	/* the source (picture.h src): a checked copy; REGION reads the memory BAR through our own read-only mapping */
	uint32_t pic_sseq;                    /* the source sequence count last taken */
	struct { uint32_t src, w, h, stride; uint64_t off; } pic_src;
	int pic_src_new;                      /* the source changed since the last frame */
	const uint8_t *pic_bar;               /* the memory BAR, PROT_READ, pic_bar_len bytes, or NULL */
	uint64_t pic_bar_len, pic_bar_off;    /* its length; its offset in the fd the share viewer gets */
	int pic_efd;                          /* the device's wake eventfd, or -1 */
	uint32_t pic_share_fd;                /* the picture memory's fd in the share: 1 next to the BAR's, else 0 */
	uint64_t pic_src_bad, pic_wakes, pic_region_frames;
	/* frames (cfg.frames, picture.h UMPIC_SRC_SURF), under d->lock. Each entry is copied once from the ring and only
	   the checked copy is used. flight: the one sent, or to be sent, to the viewer (the picture); pend: the newest
	   after it, not sent; front: with no flight, the last frame the viewer let go of, kept as the picture (a later
	   viewer, VNC and PNG read it). front and flight are never held together: at most UMPIC_MAXOUT frames.
	   sent: the last frames sent, for the viewer's SHOWN, which can come after the frame's FREE */
	struct frm {
		struct umpic_frame e;
		int have, shown, late;
		uint64_t share_seq, since, sent_ns;   /* its share FRAME (0: not sent); when it became flight; sent */
	} frm_front, frm_flight, frm_pend, frm_sent[4];
	uint64_t frm_n;                       /* ring entries taken: the next one has seq frm_n + 1 */
	uint32_t frm_done_n;                  /* done entries written (our own count, not the shared done_head) */
	uint32_t frm_nsent;                   /* frames noted in frm_sent */
	uint32_t frm_logged;                  /* refused entries logged so far (at most FRM_LOG lines) */
	int frm_hefd;                         /* the eventfd that wakes the device after done entries, or -1 */
	int frm_wake;                         /* done entries written since the last wake */
	/* lat=1 (cfg.lat): input -> shown, in steps. A changed share frame takes the first input since the last one:
	   its viewer send time, our receive, its push into input0, the guest's take (lat thread: input0's tail seen
	   every LAT_POLL_NS), the vblank that saw the change (and the scan before it), then the viewer's ACK. The
	   change is one of the picture; for a move without a button held, the pointer's moving is one too */
	struct lat_open { uint64_t seq, send, recv, push, take, change, prev; uint32_t kind, pointer; } lat_open[LAT_RING];
	struct lat_done { uint64_t v[LAT_NSTEP]; uint32_t kind, pointer; } *lat_done;
	struct lat_pend { int have; uint64_t send, recv; uint32_t idx, kind; } lat_pend;   /* the input followed */
	uint32_t lat_n, lat_cap, lat_logged;
	uint64_t lat_prev_scan, lat_next_ns;
	int lat_cur_on;                       /* the pointer's hot spot in the last share frame */
	int32_t lat_cx, lat_cy;
	/* lookms (cfg.look_ms), vsync thread only: looks until look_until, the next at look_next; pend: a look saw a
	   change not sent yet; scanned: the hashes are of the scanout as it is now (the emit need not hash again) */
	uint64_t look_until, look_next, look_inputs;
	int look_pend, look_scanned;
	/* frame done (dev_display.h 1.4). The guest's ring only adds 1 to the eventfd fd_efd: it runs on a guest
	   thread (in fast mode in a guest process), which must not wait for d->lock, held by a tick for a whole scan.
	   The rest is the vsync thread's, under d->lock: it reads the count, notes when it saw the first ring in
	   fd_ring_ns (0: none waits) and looks once, not before fd_next (UMDISP_FRAMEDONE_GAP_MS after the end of its
	   last look, so a slow scan never runs back to back). fd_viewer: our own copy of UMDISP_HOST_VIEWER (the
	   shared page is the guest's to write too; only this copy counts) */
	int fd_viewer, fd_efd;
	int fd_look_sent;                     /* a look sent a frame since the last vblank */
	uint64_t fd_ring_ns, fd_next;
	/* vbphase (cfg.vb_phase_ms), vsync thread only: the guest's vblanks as the device published them, checked */
	uint32_t ref_seq;
	uint64_t ref_time, ref_period;
	pthread_mutex_t lat_lock;             /* lat_in and the lat thread's use of it */
	struct umin_dev *lat_in;
	pthread_t lat_thr;
	int lat_running;
};

/* the cursor as the sinks draw it: the guest's cursor plane, or the picture memory's cursor */
struct curv {
	int on;
	int32_t x, y;                         /* the image's top-left on the screen */
	uint32_t w, h, gen;                   /* w, h <= UMDISP_CURSOR_MAX */
	uint32_t hot_x, hot_y;                /* the hot spot inside the image (< w, < h; 0 when hidden) */
	const uint8_t *img;                   /* premultiplied ARGB8888, UMDISP_CURSOR_MAX * 4 bytes a row */
	uint64_t off;                         /* the image's offset in the fd the share viewer has */
};
_Static_assert(UMPIC_CURSOR_MAX == UMDISP_CURSOR_MAX && UMPIC_FMT_XRGB8888 == UMDISP_FMT_XRGB8888,
               "picture.h and dev_display.h agree on the cursor and the pixel format");


static uint64_t now_ns(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

enum { EV_IRQ = 1, EV_MODE = 2, EV_FLIP = 4, EV_PIXELS = 8, EV_CURSOR = 16 };
static void boot_event(struct umdisp_dev *d, uint32_t ev, const char *what)
{
	if (d->ev_done & ev)
		return;
	d->ev_done |= ev;
	uint64_t t = now_ns() - d->t0_ns;
	fprintf(stderr, "umdisplay: boot t+%llu.%03llu s: %s (vblank %llu)\n", (unsigned long long)(t / 1000000000ull),
	        (unsigned long long)(t / 1000000ull % 1000), what, (unsigned long long)d->shm->vblank_count);
}

static void default_modes(struct umdisp_config *c)
{
	static const struct umdisp_mode m[] = {
		{ 1280, 800, 0, UMDISP_MODE_PREFERRED },
		{ 1920, 1080, 0, 0 },
		{ 1024, 768, 0, 0 },
	};
	c->nmodes = 3;
	memcpy(c->modes, m, sizeof(m));
}

static void normalize(struct umdisp_config *c)
{
	if (c->nmodes == 0 || c->nmodes > UMDISP_MAX_MODES)
		default_modes(c);
	if (c->refresh_mhz < 10000 || c->refresh_mhz > 240000)
		c->refresh_mhz = 60000;
	for (uint32_t i = 0; i < c->nmodes; i++)   /* a mode without its own refresh (modes=WxH) gets the default */
		if (c->modes[i].refresh_mhz == 0)
			c->modes[i].refresh_mhz = c->refresh_mhz;
	if (c->idle_scan_div == 0)
		c->idle_scan_div = 4;
	if (c->fb_count == 0)
		c->fb_count = 1;   /* single buffer: what UMFramebuffer and WindowServer's software path use (fbs=2 opts in) */
	if (c->png_max == 0)
		c->png_max = 1000;
	if (c->png_interval_ms == 0)
		c->png_interval_ms = 500;
}

/* the viewer may set the mode: a vnc socket, resize on (the default; resize=0 turns it off), two free
   modes[] slots. Off: no slots, no resizemax framebuffer growth */
static int resize_on(const struct umdisp_config *c)
{
	return c->vnc_path && c->resize && c->nmodes + 2 <= UMDISP_MAX_MODES;
}

static void geometry(const struct umdisp_config *c, uint32_t *maxw, uint32_t *maxh, uint64_t *fb_size)
{
	uint32_t w = 0, h = 0;
	for (uint32_t i = 0; i < c->nmodes; i++) {
		if (c->modes[i].width > w) w = c->modes[i].width;
		if (c->modes[i].height > h) h = c->modes[i].height;
	}
	if (resize_on(c)) {          /* address space only: the pages are touched as far as the mode in use */
		uint32_t rw = c->resize_max_w ? c->resize_max_w : 2560, rh = c->resize_max_h ? c->resize_max_h : 1600;
		if (rw > w) w = rw & ~7u;
		if (rh > h) h = rh & ~1u;
	}
	*maxw = w;
	*maxh = h;
	*fb_size = ALIGN_UP((uint64_t)w * 4 * h, UMDISP_ALIGN);
}

uint64_t umdisp_shm_size(const struct umdisp_config *cfg_in)
{
	struct umdisp_config c = *cfg_in;
	normalize(&c);
	uint32_t w, h;
	uint64_t fb;
	geometry(&c, &w, &h, &fb);
	uint64_t sz = UMDISP_ALIGN;                       /* header */
	sz += fb * c.fb_count;
	sz += ALIGN_UP(UMDISP_CURSOR_MAX * UMDISP_CURSOR_MAX * 4, UMDISP_ALIGN);
	sz += UMDISP_ALIGN;                               /* sg table */
	if (c.vnc_path && !c.no_clip)
		sz += 2ull * UMDISP_CLIP_MAX;                 /* clipboard: host -> guest, guest -> host */
	return sz;
}

/* the memfd and offset behind [pa, pa+len): guest RAM or the GPU window; -1 if neither holds all of it */
static int seg_fd(const struct umdev_env *e, uint64_t pa, uint64_t len, off_t *off)
{
	if (e->ram_fd >= 0 && pa >= e->ram_phys_base && len <= e->ram_size && pa - e->ram_phys_base <= e->ram_size - len) {
		*off = (off_t)(pa - e->ram_phys_base);
		return e->ram_fd;
	}
	if (e->gpu_size && e->gpu_fd >= 0 && pa >= e->gpu_phys_base && len <= e->gpu_size &&
	    pa - e->gpu_phys_base <= e->gpu_size - len) {
		*off = (off_t)(pa - e->gpu_phys_base);
		return e->gpu_fd;
	}
	return -1;
}

static void pages_unmap(struct umdisp_dev *d)
{
	if (d->pv_va)
		munmap(d->pv_va, d->pv_len);
	free(d->pv_sg);
	d->pv_va = NULL;
	d->pv_sg = NULL;
	d->pv_n = 0;
	d->pv_len = d->pv_need = 0;
}

/*
 * Zero-copy view of a page list: reserve one VA run and MAP_FIXED each
 * segment over it, read-only and shared, from the RAM memfd or the GPU memfd, so the sinks read the guest's pages in
 * place. Needs page-aligned pa and lengths (the last used segment may end mid-page). The mapping is kept and reused
 * while the guest's list (count, contents, size) is unchanged: a flip between the same buffers costs one memcmp.
 * NULL: not mappable this way (the caller gathers instead).
 */
static uint8_t *pages_remap(struct umdisp_dev *d, const struct umdisp_seg *sg, uint32_t n, uint64_t need)
{
	if (d->pv_va && d->pv_n == n && d->pv_need == need && !memcmp(d->pv_sg, sg, n * sizeof(*sg))) {
		d->perf.pages_remap_hits++;
		return d->pv_va;
	}
	pages_unmap(d);
	const uint64_t pg = (uint64_t)sysconf(_SC_PAGESIZE);
	const uint64_t len = (need + pg - 1) / pg * pg;
	uint64_t off = 0;
	uint32_t used = 0;
	for (; used < n && off < need; used++) {
		if ((sg[used].pa % pg) || !sg[used].len || (off + sg[used].len < need && (sg[used].len % pg)))
			return NULL;
		off += sg[used].len;
	}
	if (off < need)
		return NULL;
	uint8_t *va = mmap(NULL, len, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
	if (va == MAP_FAILED)
		return NULL;
	off = 0;
	for (uint32_t i = 0; i < used; i++) {
		uint64_t m = sg[i].len < len - off ? sg[i].len : len - off;
		m = (m + pg - 1) / pg * pg;
		off_t fo;
		int fd = seg_fd(&d->env, sg[i].pa, m, &fo);
		if (fd < 0 || mmap(va + off, m, PROT_READ, MAP_SHARED | MAP_FIXED, fd, fo) == MAP_FAILED) {
			munmap(va, len);
			return NULL;
		}
		off += m;
	}
	d->pv_sg = malloc(n * sizeof(*sg));
	if (!d->pv_sg) {
		munmap(va, len);
		return NULL;
	}
	memcpy(d->pv_sg, sg, n * sizeof(*sg));
	d->pv_n = n;
	d->pv_need = need;
	d->pv_len = len;
	d->pv_va = va;
	if (++d->pv_gen == 0)
		d->pv_gen = 1;
	d->perf.pages_remaps++;
	return va;
}

/* the current remapped view's pages as RAM-fd offsets for the share viewer (it only has the RAM fd): 0, or -1 when
   a piece is outside guest RAM (GPU window) or the list is too long; then the frame goes out without pixels */
static int share_seg_list(struct umdisp_dev *d, uint64_t need, uint32_t *n_out)
{
	if (!d->pv_va || d->pv_need < need || d->env.ram_fd < 0)
		return -1;
	if (!d->share_segs && !(d->share_segs = malloc(UMSHARE_MAX_SEGS * sizeof(*d->share_segs))))
		return -1;
	uint64_t off = 0;
	uint32_t n = 0;
	const struct umdev_env *e = &d->env;
	for (uint32_t i = 0; i < d->pv_n && off < need; i++) {
		uint64_t pa = d->pv_sg[i].pa, len = d->pv_sg[i].len < need - off ? d->pv_sg[i].len : need - off;
		if (n == UMSHARE_MAX_SEGS || pa < e->ram_phys_base || len > e->ram_size || pa - e->ram_phys_base > e->ram_size - len)
			return -1;
		d->share_segs[n++] = (struct umshare_seg){ pa - e->ram_phys_base, len };
		off += len;
	}
	*n_out = n;
	return off >= need ? 0 : -1;
}

static void *pages_view(struct umdisp_dev *d, const struct umdisp_plane *p, uint8_t **tmp)
{
	/* map a PAGES source: contiguous host view if possible, else a remapped view, else gather into tmp */
	uint64_t need = (uint64_t)p->stride * p->height;
	struct umdisp_shm *s = d->shm;
	if (p->src + p->sg_count > s->sg_max || p->sg_count == 0 || !d->env.pa_to_hva)
		return NULL;
	struct umdisp_seg *sg = (struct umdisp_seg *)((uint8_t *)d->env.shm + s->sg_offset) + p->src;
	if (p->sg_count == 1) {
		if (sg[0].len < need)
			return NULL;
		return d->env.pa_to_hva(d->env.ctx, sg[0].pa, need);
	}
	uint8_t *v = pages_remap(d, sg, p->sg_count, need);
	if (v)
		return v;
	*tmp = malloc(need);
	if (!*tmp)
		return NULL;
	uint64_t off = 0;
	for (uint32_t i = 0; i < p->sg_count && off < need; i++) {
		uint64_t n = sg[i].len < need - off ? sg[i].len : need - off;
		void *h = d->env.pa_to_hva(d->env.ctx, sg[i].pa, n);
		if (!h) {
			free(*tmp);
			*tmp = NULL;
			return NULL;
		}
		memcpy(*tmp + off, h, n);
		d->perf.copy_bytes += n;
		off += n;
	}
	if (off < need) {
		free(*tmp);
		*tmp = NULL;
		return NULL;
	}
	return *tmp;
}

static inline uint32_t to_xrgb(uint32_t v, uint32_t fmt)
{
	switch (fmt) {
	case UMDISP_FMT_XBGR8888:
		return (v & 0xff00ff00u) | ((v & 0xff) << 16) | ((v >> 16) & 0xff);
	case UMDISP_FMT_XRGB2101010:
		return ((v >> 22) & 0xff) << 16 | ((v >> 12) & 0xff) << 8 | ((v >> 2) & 0xff);
	default:
		return v;
	}
}

static void blit(uint32_t *dst, uint32_t dw, uint32_t dh, const uint8_t *src, uint32_t sw, uint32_t sh,
                 uint32_t stride, uint32_t fmt, int32_t x0, int32_t y0, int blend)
{
	for (uint32_t y = 0; y < sh; y++) {
		int32_t dy = y0 + (int32_t)y;
		if (dy < 0 || (uint32_t)dy >= dh)
			continue;
		const uint32_t *row = (const uint32_t *)(src + (size_t)y * stride);
		for (uint32_t x = 0; x < sw; x++) {
			int32_t dx = x0 + (int32_t)x;
			if (dx < 0 || (uint32_t)dx >= dw)
				continue;
			uint32_t v = to_xrgb(row[x], fmt);
			uint32_t *o = &dst[(size_t)dy * dw + (uint32_t)dx];
			if (!blend) {
				*o = v & 0x00ffffffu;
				continue;
			}
			uint32_t a = v >> 24;          /* premultiplied ARGB */
			uint32_t r = ((v >> 16) & 0xff) + (((*o >> 16) & 0xff) * (255 - a)) / 255;
			uint32_t g = ((v >> 8) & 0xff) + (((*o >> 8) & 0xff) * (255 - a)) / 255;
			uint32_t b = (v & 0xff) + ((*o & 0xff) * (255 - a)) / 255;
			*o = (r > 255 ? 255 : r) << 16 | (g > 255 ? 255 : g) << 8 | (b > 255 ? 255 : b);
		}
	}
}

/* validate a plane's source and return a pointer to its pixels (or NULL). */
static const uint8_t *plane_pixels(struct umdisp_dev *d, const struct umdisp_plane *p, uint8_t **tmp,
                                   uint32_t *w, uint32_t *h, uint32_t *stride, uint32_t *fmt)
{
	struct umdisp_shm *s = d->shm;
	*w = p->width; *h = p->height; *stride = p->stride; *fmt = p->format;
	if (!p->enable || *w == 0 || *h == 0 || *w > 16384 || *h > 16384 || *stride < *w * 4)
		return NULL;
	switch (p->src_kind) {
	case UMDISP_SRC_FB: {
		if (p->src >= s->fb_count || (uint64_t)*stride * *h > s->fb_size)
			return NULL;
		return (const uint8_t *)d->env.shm + s->fb_offset + p->src * s->fb_size;
	}
	case UMDISP_SRC_PAGES:
		return pages_view(d, p, tmp);
	default:
		return NULL;
	}
}

/*
 * The current frame as packed XRGB8888 W x H. Zero-copy when the primary plane alone is the picture: a packed
 * XRGB8888 fb (or PAGES source with a contiguous view) at (0,0) covering the mode, no cursor, no GPU
 * override; then the sink reads the guest's VRAM pages (the RAM memfd shared with the host) directly. Otherwise
 * the planes are composed into d->frame. Called with d->lock held.
 */
static void scanout_path(struct umdisp_dev *d, uint32_t kind, uint32_t W, uint32_t H)
{
	static const char *const what[] = { "", "zero-copy from guest VRAM (fb pages shared with the host)",
	                                    "zero-copy from the GPU-presented image", "composed (planes/cursor/format)" };
	uint32_t key = kind << 28 ^ W << 14 ^ H;
	if (key == d->path_key)
		return;
	d->path_key = key;
	fprintf(stderr, "umdisplay: scanout %ux%u %s\n", W, H, what[kind]);
}

static const uint32_t *compose(struct umdisp_dev *d, uint32_t W, uint32_t H)
{
	struct umdisp_shm *s = d->shm;
	struct umdisp_plane *c = &s->planes[UMDISP_PLANE_CURSOR];
	int cursor = c->enable && c->width <= UMDISP_CURSOR_MAX && c->height <= UMDISP_CURSOR_MAX && c->width && c->height;
	uint8_t *tmp = NULL;
	uint32_t w = 0, h = 0, st = 0, fmt = 0;
	const uint8_t *px = plane_pixels(d, &s->planes[0], &tmp, &w, &h, &st, &fmt);
	if (px && !tmp && !cursor && fmt == UMDISP_FMT_XRGB8888 && w == W && h == H && st == W * 4 &&
	    s->planes[0].x == 0 && s->planes[0].y == 0) {
		d->nzerocopy++;
		scanout_path(d, 1, W, H);
		return d->view = (const uint32_t *)(const void *)px;
	}
	if (!d->frame && !(d->frame = calloc((size_t)W * H, 4))) {
		free(tmp);
		return NULL;
	}
	d->ncomposed++;
	scanout_path(d, 3, W, H);
	memset(d->frame, 0, (size_t)W * H * 4);
	d->perf.copy_bytes += (uint64_t)W * H * 4 * (px ? 2 : 1) + (cursor ? (uint64_t)c->width * c->height * 4 : 0);
	if (px)
		blit(d->frame, W, H, px, w, h, st, fmt, s->planes[0].x, s->planes[0].y, 0);
	free(tmp);
	if (cursor) {
		const uint8_t *cur = (const uint8_t *)d->env.shm + s->cursor_offset;
		blit(d->frame, W, H, cur, c->width, c->height, UMDISP_CURSOR_MAX * 4, UMDISP_FMT_ARGB8888,
		     c->x - (int32_t)c->hot_x, c->y - (int32_t)c->hot_y, 1);
	}
	return d->view = d->frame;
}

static uint64_t thread_cpu_ns(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts);
	return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

/* ---- damage: guest ring (dev_display.h 1.1) or host tile hashes, as per-consumer dirty bits ---- */

static void tiles_mark(struct umdisp_dev *d, int32_t x0, int32_t y0, int32_t x1, int32_t y1, uint8_t bits)
{
	if (x0 < 0) x0 = 0;
	if (y0 < 0) y0 = 0;
	if (x1 > (int32_t)(d->ntx * TILE)) x1 = (int32_t)(d->ntx * TILE);
	if (y1 > (int32_t)(d->nty * TILE)) y1 = (int32_t)(d->nty * TILE);
	for (int32_t ty = y0 / (int32_t)TILE; ty < (y1 + (int32_t)TILE - 1) / (int32_t)TILE && x0 < x1; ty++)
		for (int32_t tx = x0 / (int32_t)TILE; tx < (x1 + (int32_t)TILE - 1) / (int32_t)TILE; tx++)
			d->tile_dirty[(uint32_t)ty * d->ntx + (uint32_t)tx] |= bits;
}

/* a new primary source (flip, mode, format): everything is dirty for every consumer */
static int tiles_reset(struct umdisp_dev *d, uint32_t w, uint32_t h)
{
	uint32_t ntx = (w + TILE - 1) / TILE, nty = (h + TILE - 1) / TILE;
	if (ntx != d->ntx || nty != d->nty || !d->tile_hash) {
		free(d->tile_hash);
		free(d->tile_dirty);
		free(d->trk_rows);
		d->tile_hash = calloc((size_t)ntx * nty * NSTRIP, sizeof(uint64_t));
		d->tile_dirty = calloc((size_t)ntx * nty, 1);
		d->trk_rows = calloc((size_t)ntx * nty * NSTRIP, 1);
		d->ntx = ntx;
		d->nty = nty;
		if (!d->tile_hash || !d->tile_dirty || !d->trk_rows)
			return -1;
	}
	memset(d->tile_dirty, DIRTY_ALL, (size_t)ntx * nty);
	d->tiles_valid = 0;
	return 0;
}

/* hash one STRIP-row strip of a tile in place (reads only): four independent multiply-xor lanes, so the scan runs at
   memory speed, not multiply latency */
static uint64_t strip_hash(const uint8_t *px, uint32_t stride, uint32_t x0, uint32_t x1, uint32_t y0, uint32_t y1)
{
	uint64_t h0 = 0x9e3779b97f4a7c15ull, h1 = h0 + 1, h2 = h0 + 2, h3 = h0 + 3;
	for (uint32_t y = y0; y < y1; y++) {
		const uint64_t *r = (const uint64_t *)(const void *)(px + (size_t)y * stride + (size_t)x0 * 4);
		uint32_t n = (x1 - x0) / 2, i = 0;
		for (; i + 4 <= n; i += 4) {
			h0 = (h0 ^ r[i]) * 0x100000001b3ull;
			h1 = (h1 ^ r[i + 1]) * 0x100000001b3ull;
			h2 = (h2 ^ r[i + 2]) * 0x100000001b3ull;
			h3 = (h3 ^ r[i + 3]) * 0x100000001b3ull;
		}
		for (; i < n; i++)
			h0 = (h0 ^ r[i]) * 0x100000001b3ull;
		if ((x1 - x0) & 1)
			h1 = (h1 ^ ((const uint32_t *)(const void *)r)[(x1 - x0) - 1]) * 0x100000001b3ull;
	}
	return h0 ^ (h1 * 3) ^ (h2 * 5) ^ (h3 * 7);
}

/* host scan: hash each strip of each tile of tile rows [ty_from, ty_to); a changed strip marks its tile dirty for
   every consumer */
static uint32_t tiles_scan(struct umdisp_dev *d, const uint8_t *px, uint32_t w, uint32_t h, uint32_t stride,
                           uint32_t ty_from, uint32_t ty_to)
{
	uint32_t changed = 0;
	for (uint32_t ty = ty_from; ty < ty_to; ty++) {
		uint32_t y0 = ty * TILE, y1 = y0 + TILE < h ? y0 + TILE : h;
		for (uint32_t tx = 0; tx < d->ntx; tx++) {
			uint32_t x0 = tx * TILE, x1 = x0 + TILE < w ? x0 + TILE : w, i = ty * d->ntx + tx, ch = 0;
			for (uint32_t s = 0, sy = y0; sy < y1; s++, sy += STRIP) {
				uint64_t hsh = strip_hash(px, stride, x0, x1, sy, sy + STRIP < y1 ? sy + STRIP : y1);
				uint64_t *hp = &d->tile_hash[(size_t)i * NSTRIP + s];
				ch |= !d->tiles_valid || *hp != hsh;
				*hp = hsh;
			}
			if (ch) {
				d->tile_dirty[i] |= DIRTY_ALL;
				changed++;
			}
		}
	}
	if (ty_from == 0 && ty_to == d->nty)
		d->tiles_valid = 1;
	uint32_t y0 = ty_from * TILE, y1 = ty_to * TILE < h ? ty_to * TILE : h;
	d->perf.scan_bytes += (uint64_t)w * (y1 > y0 ? y1 - y0 : 0) * 4;
	return changed;
}

/*
 * Hash scan with an idle backoff. While the source keeps changing every vblank hashes all of it; after IDLE_AFTER
 * clean scans each vblank hashes one band of 1/idle_scan_div of the tile rows, round robin. That is still exact: a
 * change is found within idle_scan_div vblanks (4: <= 67 ms at 60 Hz), and the first change returns to full scans.
 */
#define IDLE_AFTER 60u
static void tiles_scan_backoff(struct umdisp_dev *d, const uint8_t *px, uint32_t w, uint32_t h, uint32_t stride)
{
	uint32_t k = d->cfg.idle_scan_div, n;
	if (!d->tiles_valid || k <= 1 || d->clean_scans < IDLE_AFTER || d->nty < k) {
		n = tiles_scan(d, px, w, h, stride, 0, d->nty);
	} else {
		uint32_t b = d->band++ % k;
		n = tiles_scan(d, px, w, h, stride, b * d->nty / k, (b + 1) * d->nty / k);
		d->perf.band_scans++;
	}
	if (n && k && d->clean_scans)
		boot_event(d, EV_PIXELS, "first pixels changed after a quiet scan");
	d->clean_scans = n ? 0 : d->clean_scans + 1;
}

/*
 * Exact write tracking from the runtime (env.dirty_pages): the written pages of the source since the last call.
 * The written byte runs name rows (and, within one row, columns); only the STRIP-row strips of the tiles they touch
 * are hashed again, not whole 64-row tile rows, which keeps the
 * per-tile damage exact (a blinking caret is one tile, not a band of the screen) and the hashes current. The tracker
 * sees the writes of user tasks only (WindowServer). The guest kernel's own writes are reported in the damage ring
 * where the driver does so (UMIOMFB's conversions); the rest (video console) are caught by a slow safety pass, one
 * band of 1/SAFETY_DIV of the tile rows every SAFETY_MS.
 */
#define SAFETY_DIV 16u
#define SAFETY_MS 500u
struct dp_ctx { struct umdisp_dev *d; uint64_t pa0; uint32_t w, h, stride; };

/* mark the strips of tiles [tx0, tx1] in strip rows [sr0, sr1] as written */
static void trk_mark(struct umdisp_dev *d, uint64_t sr0, uint64_t sr1, uint32_t tx0, uint32_t tx1)
{
	uint64_t nsr = (uint64_t)d->nty * NSTRIP;
	if (sr1 >= nsr)
		sr1 = nsr - 1;
	if (tx1 >= d->ntx)
		tx1 = d->ntx - 1;
	for (uint64_t sr = sr0; sr <= sr1 && sr < nsr; sr++) {
		uint64_t ty = sr / NSTRIP, s = sr % NSTRIP;
		for (uint32_t tx = tx0; tx <= tx1; tx++) {
			uint8_t *m = &d->trk_rows[(ty * d->ntx + tx) * NSTRIP + s];
			d->trk_marks += !*m;
			*m = 1;
		}
	}
}

/* a written byte run of the source: within one row only its columns, else every column of the rows it touches */
static void dp_run(void *arg, uint64_t pa, uint64_t len)
{
	struct dp_ctx *c = arg;
	if (pa + len <= c->pa0 || !len)
		return;
	uint64_t a = pa > c->pa0 ? pa - c->pa0 : 0, b = pa + len - c->pa0;   /* [a, b) bytes into the source */
	uint64_t ya = a / c->stride, yb = (b - 1) / c->stride;
	c->d->perf.tracked_runs++;
	if (ya >= c->h)
		return;
	if (yb >= c->h)
		yb = c->h - 1;
	uint32_t tx0 = 0, tx1 = c->d->ntx - 1;
	if (ya == yb) {
		uint64_t xa = (a % c->stride) / 4, xb = ((b - 1) % c->stride) / 4;
		if (xa >= c->w)
			return;                       /* row padding past the visible width */
		tx0 = (uint32_t)(xa / TILE);
		tx1 = (uint32_t)((xb < c->w ? xb : c->w - 1) / TILE);
	}
	trk_mark(c->d, ya / STRIP, yb / STRIP, tx0, tx1);
}

static int pages_drain(struct umdisp_dev *d, const uint8_t *px, uint32_t w, uint32_t h, uint32_t stride, uint64_t now)
{
	if (!d->trk_on || !d->env.dirty_pages || !d->ram_hva || px < d->ram_hva ||
	    px + (size_t)stride * h > d->ram_hva + d->env.ram_size)
		return -1;
	struct dp_ctx c = { d, d->env.ram_phys_base + (uint64_t)(px - d->ram_hva), w, h, stride };
	size_t nm = (size_t)d->ntx * d->nty * NSTRIP;
	if (d->trk_marks)
		memset(d->trk_rows, 0, nm);
	d->trk_marks = 0;
	uint64_t t0 = thread_cpu_ns();
	int r = d->env.dirty_pages(d->env.ctx, c.pa0, (uint64_t)stride * h, dp_run, &c);
	d->perf.tracked_ns += thread_cpu_ns() - t0;
	if (r < 0) {
		d->trk_marks = 1;                    /* the next call clears what this one marked */
		return r;
	}
	/* rehash only the written strips: a run of a few rows costs those rows, not 64-row bands */
	for (uint32_t ty = 0; d->trk_marks && ty < d->nty; ty++) {
		uint32_t y0 = ty * TILE, y1 = y0 + TILE < h ? y0 + TILE : h;
		for (uint32_t tx = 0; tx < d->ntx; tx++) {
			uint32_t i = ty * d->ntx + tx, x0 = tx * TILE, x1 = x0 + TILE < w ? x0 + TILE : w, ch = 0;
			const uint8_t *m = &d->trk_rows[(size_t)i * NSTRIP];
			for (uint32_t s = 0, sy = y0; sy < y1; s++, sy += STRIP) {
				if (!m[s])
					continue;
				uint32_t sy1 = sy + STRIP < y1 ? sy + STRIP : y1;
				uint64_t hsh = strip_hash(px, stride, x0, x1, sy, sy1);
				uint64_t *hp = &d->tile_hash[(size_t)i * NSTRIP + s];
				ch |= *hp != hsh;
				*hp = hsh;
				d->perf.scan_bytes += (uint64_t)(x1 - x0) * (sy1 - sy) * 4;
			}
			if (ch)
				d->tile_dirty[i] |= DIRTY_ALL;
		}
	}
	if (now >= d->trk_safety_ns && d->nty) {
		uint32_t k = d->nty < SAFETY_DIV ? d->nty : SAFETY_DIV, b = d->trk_band++ % k;
		tiles_scan(d, px, w, h, stride, b * d->nty / k, (b + 1) * d->nty / k);
		d->trk_safety_ns = now + SAFETY_MS * 1000000ull;
		d->perf.safety_scans++;
	}
	return 0;
}

/* guest damage ring: mark what the guest reported; an overrun means everything */
static void ring_drain(struct umdisp_dev *d, uint32_t w, uint32_t h)
{
	struct umdisp_damage *dm = &d->shm->damage;
	uint32_t tail = dm->tail, head = __atomic_load_n(&dm->head, __ATOMIC_ACQUIRE);
	int all = head - tail > UMDISP_DAMAGE_RING;
	for (uint32_t i = tail; !all && i != head; i++) {
		struct umdisp_rect r = dm->ring[i % UMDISP_DAMAGE_RING];
		tiles_mark(d, r.x0, r.y0, r.x1, r.y1, DIRTY_ALL);
		d->perf.guest_damage_rects++;
	}
	if (!all && __atomic_load_n(&dm->head, __ATOMIC_ACQUIRE) - tail > UMDISP_DAMAGE_RING)
		all = 1;   /* overwritten while we read */
	if (all)
		tiles_mark(d, 0, 0, (int32_t)w, (int32_t)h, DIRTY_ALL);
	__atomic_store_n(&dm->tail, head, __ATOMIC_RELEASE);
}

/*
 * guest damage ring beside scanning or tracking (guest_reports = 0): the rows a report names are hashed again, so
 * a tile is dirty only where its pixels changed; an overrun means every row. The rects are guest data: only their
 * rows are used, clipped to the plane.
 */
static void ring_rescan(struct umdisp_dev *d, const uint8_t *px, uint32_t w, uint32_t h, uint32_t stride)
{
	struct umdisp_damage *dm = &d->shm->damage;
	uint32_t tail = dm->tail, head = __atomic_load_n(&dm->head, __ATOMIC_ACQUIRE);
	int all = head - tail > UMDISP_DAMAGE_RING;
	int64_t y0 = (int64_t)h, y1 = 0;
	for (uint32_t i = tail; !all && i != head; i++) {
		struct umdisp_rect r = dm->ring[i % UMDISP_DAMAGE_RING];
		if (r.y0 < y0)
			y0 = r.y0;
		if (r.y1 > y1)
			y1 = r.y1;
		d->perf.guest_damage_rects++;
	}
	if (!all && __atomic_load_n(&dm->head, __ATOMIC_ACQUIRE) - tail > UMDISP_DAMAGE_RING)
		all = 1;   /* overwritten while we read */
	if (all) {
		y0 = 0;
		y1 = (int64_t)h;
	}
	if (y0 < 0)
		y0 = 0;
	if (y1 > (int64_t)h)
		y1 = (int64_t)h;
	if (y0 < y1) {
		const uint32_t ty0 = (uint32_t)y0 / TILE, ty1 = ((uint32_t)y1 + TILE - 1) / TILE;
		tiles_scan(d, px, w, h, stride, ty0, ty1 < d->nty ? ty1 : d->nty);
	}
	__atomic_store_n(&dm->tail, head, __ATOMIC_RELEASE);
}

/* dirty tiles of one consumer as rects (one run per tile row, merged with the row above when equal), clipped to
   w x h; more than max: one bounding rect. clear: drop the consumer's bits. Returns the count (0: clean). */
static uint32_t tiles_rects(struct umdisp_dev *d, uint8_t bit, uint32_t w, uint32_t h, struct umdisp_rect *out,
                            uint32_t max, int clear, uint64_t *npx)
{
	uint32_t n = 0, over = 0;
	struct umdisp_rect bb = { INT32_MAX, INT32_MAX, 0, 0 };
	for (uint32_t ty = 0; ty < d->nty; ty++) {
		for (uint32_t tx = 0; tx < d->ntx; tx++) {
			if (!(d->tile_dirty[ty * d->ntx + tx] & bit))
				continue;
			uint32_t e = tx;
			while (e + 1 < d->ntx && (d->tile_dirty[ty * d->ntx + e + 1] & bit))
				e++;
			struct umdisp_rect r = { (int32_t)(tx * TILE), (int32_t)(ty * TILE),
			                         (int32_t)((e + 1) * TILE < w ? (e + 1) * TILE : w),
			                         (int32_t)((ty + 1) * TILE < h ? (ty + 1) * TILE : h) };
			if (n && out[n - 1].x0 == r.x0 && out[n - 1].x1 == r.x1 && out[n - 1].y1 == r.y0)
				out[n - 1].y1 = r.y1;
			else if (n < max)
				out[n++] = r;
			else
				over = 1;
			if (r.x0 < bb.x0) bb.x0 = r.x0;
			if (r.y0 < bb.y0) bb.y0 = r.y0;
			if (r.x1 > bb.x1) bb.x1 = r.x1;
			if (r.y1 > bb.y1) bb.y1 = r.y1;
			if (clear)
				for (uint32_t k = tx; k <= e; k++)
					d->tile_dirty[ty * d->ntx + k] &= (uint8_t)~bit;
			tx = e;
		}
	}
	if (over) {
		out[0] = bb;
		n = 1;
	}
	if (npx)
		for (uint32_t i = 0; i < n; i++)
			*npx += (uint64_t)(out[i].x1 - out[i].x0) * (uint64_t)(out[i].y1 - out[i].y0);
	return n;
}

static void tiles_clear(struct umdisp_dev *d, uint8_t bit)
{
	for (uint32_t i = 0; i < d->ntx * d->nty; i++)
		d->tile_dirty[i] &= (uint8_t)~bit;
}

static uint64_t cursor_key(const struct curv *c)
{
	if (!c->on)
		return 1;
	return ((uint64_t)(uint32_t)c->x << 40) ^ ((uint64_t)(uint32_t)c->y << 20) ^ ((uint64_t)c->gen << 1) ^
	       ((uint64_t)c->w << 52) ^ 2;
}

static void cursor_get(struct umdisp_dev *d, struct curv *cv)
{
	if (d->pic) {
		const uint32_t slot = d->pic_cursor.slot < UMPIC_NCURSOR ? d->pic_cursor.slot : 0;
		const uint64_t off = UMPIC_CURSOR_OFF + (uint64_t)slot * UMPIC_CURSOR_SIZE;
		*cv = (struct curv){ .on = d->pic_cursor.show != 0, .x = d->pic_cursor.x, .y = d->pic_cursor.y,
		                     .w = d->pic_cursor.w, .h = d->pic_cursor.h, .gen = d->pic_cursor.gen,
		                     .hot_x = d->pic_cursor.hot_x, .hot_y = d->pic_cursor.hot_y,
		                     .img = (const uint8_t *)d->pic + off, .off = off };
		return;
	}
	const struct umdisp_plane *c = &d->shm->planes[UMDISP_PLANE_CURSOR];
	const uint32_t hx = c->hot_x, hy = c->hot_y, cw = c->width, chh = c->height;   /* each read once */
	*cv = (struct curv){ .on = c->enable && cw <= UMDISP_CURSOR_MAX && chh <= UMDISP_CURSOR_MAX && cw && chh,
	                     .x = c->x - (int32_t)hx, .y = c->y - (int32_t)hy, .w = cw, .h = chh,
	                     .hot_x = hx < cw ? hx : 0, .hot_y = hy < chh ? hy : 0,
	                     .gen = c->req_gen, .img = (const uint8_t *)d->env.shm + d->shm->cursor_offset,
	                     .off = d->env.shm_pa - d->env.ram_phys_base + d->shm->cursor_offset };
	if (!cv->on)
		cv->w = cv->h = cv->hot_x = cv->hot_y = 0;
}

/* ---- headless PNG: rows straight from the source pixels (guest VRAM), cursor blended per row ---- */
struct png_ctx {
	const uint8_t *px;
	uint32_t pw, ph, stride, fmt, W;
	int32_t px0, py0;
	const uint8_t *cur;
	int cursor;
	int32_t cx, cy;
	uint32_t cw, ch;
};

static void png_row(void *ctx, uint32_t y, uint8_t *rgb)
{
	const struct png_ctx *c = ctx;
	memset(rgb, 0, (size_t)c->W * 3);
	int32_t sy = (int32_t)y - c->py0;
	if (c->px && sy >= 0 && (uint32_t)sy < c->ph) {
		const uint32_t *row = (const uint32_t *)(const void *)(c->px + (size_t)sy * c->stride);
		int32_t xa = c->px0 > 0 ? c->px0 : 0, xb = c->px0 + (int32_t)c->pw;
		if (xb > (int32_t)c->W) xb = (int32_t)c->W;
		for (int32_t x = xa; x < xb; x++) {
			uint32_t v = to_xrgb(row[x - c->px0], c->fmt);
			uint8_t *o = rgb + (size_t)x * 3;
			o[0] = (uint8_t)(v >> 16); o[1] = (uint8_t)(v >> 8); o[2] = (uint8_t)v;
		}
	}
	int32_t cy = (int32_t)y - c->cy;
	if (c->cursor && cy >= 0 && (uint32_t)cy < c->ch) {
		const uint32_t *row = (const uint32_t *)(const void *)(c->cur + (size_t)cy * UMDISP_CURSOR_MAX * 4);
		for (uint32_t i = 0; i < c->cw; i++) {
			int32_t x = c->cx + (int32_t)i;
			if (x < 0 || x >= (int32_t)c->W)
				continue;
			uint32_t v = row[i], a = v >> 24;   /* premultiplied ARGB */
			uint8_t *o = rgb + (size_t)x * 3;
			uint32_t r = ((v >> 16) & 0xff) + o[0] * (255 - a) / 255;
			uint32_t g = ((v >> 8) & 0xff) + o[1] * (255 - a) / 255;
			uint32_t b = (v & 0xff) + o[2] * (255 - a) / 255;
			o[0] = (uint8_t)(r > 255 ? 255 : r); o[1] = (uint8_t)(g > 255 ? 255 : g); o[2] = (uint8_t)(b > 255 ? 255 : b);
		}
	}
}

/* ---- RFB viewer: XRGB runs straight from the source pixels, cursor blended when the client cannot draw it ---- */
static void vnc_row(void *ctx, uint32_t y, uint32_t x, uint32_t n, uint32_t *out)
{
	const struct png_ctx *c = ctx;
	memset(out, 0, (size_t)n * 4);
	int32_t sy = (int32_t)y - c->py0;
	if (c->px && sy >= 0 && (uint32_t)sy < c->ph) {
		const uint32_t *row = (const uint32_t *)(const void *)(c->px + (size_t)sy * c->stride);
		int32_t xa = c->px0 > (int32_t)x ? c->px0 : (int32_t)x, xb = c->px0 + (int32_t)c->pw;
		if (xb > (int32_t)(x + n)) xb = (int32_t)(x + n);
		if (c->fmt == UMDISP_FMT_XRGB8888 || c->fmt == UMDISP_FMT_ARGB8888) {
			if (xb > xa)
				memcpy(out + (xa - (int32_t)x), row + (xa - c->px0), (size_t)(xb - xa) * 4);
		} else {
			for (int32_t i = xa; i < xb; i++)
				out[i - (int32_t)x] = to_xrgb(row[i - c->px0], c->fmt);
		}
	}
	int32_t cy = (int32_t)y - c->cy;
	if (c->cursor && cy >= 0 && (uint32_t)cy < c->ch) {
		const uint32_t *row = (const uint32_t *)(const void *)(c->cur + (size_t)cy * UMDISP_CURSOR_MAX * 4);
		for (uint32_t i = 0; i < c->cw; i++) {
			int32_t sx = c->cx + (int32_t)i;
			if (sx < (int32_t)x || sx >= (int32_t)(x + n))
				continue;
			uint32_t v = row[i], a = v >> 24, o = out[sx - (int32_t)x];   /* premultiplied ARGB */
			uint32_t r = ((v >> 16) & 0xff) + ((o >> 16) & 0xff) * (255 - a) / 255;
			uint32_t g = ((v >> 8) & 0xff) + ((o >> 8) & 0xff) * (255 - a) / 255;
			uint32_t b = (v & 0xff) + (o & 0xff) * (255 - a) / 255;
			out[sx - (int32_t)x] = (r > 255 ? 255 : r) << 16 | (g > 255 ? 255 : g) << 8 | (b > 255 ? 255 : b);
		}
	}
}

/* cursor image identity for the RFB Cursor pseudo-encoding: hashed only when the plane was rewritten */
static uint64_t vnc_cursor_hash(struct umdisp_dev *d, const struct curv *c)
{
	if (!c->on)
		return 1;
	if (c->gen != d->vnc_cur_gen || c->w != d->vnc_cur_w || c->h != d->vnc_cur_h || !d->vnc_cur_hash) {
		const uint32_t *img = (const uint32_t *)(const void *)c->img;
		uint64_t h = 0xcbf29ce484222325ull ^ ((uint64_t)c->w << 32 | c->h);
		for (uint32_t y = 0; y < c->h; y++)
			for (uint32_t x = 0; x < c->w; x++)
				h = (h ^ img[(size_t)y * UMDISP_CURSOR_MAX + x]) * 0x100000001b3ull;
		d->vnc_cur_hash = h > 1 ? h : 2;
		d->vnc_cur_gen = c->gen;
		d->vnc_cur_w = c->w;
		d->vnc_cur_h = c->h;
	}
	return d->vnc_cur_hash;
}

static void vnc_emit(struct umdisp_dev *d, const uint8_t *px, uint32_t w, uint32_t h, uint32_t st, uint32_t fmt,
                     int32_t x0, int32_t y0, uint32_t W, uint32_t H, const struct curv *c, uint64_t ck)
{
	int32_t cx = c->x, cy = c->y;
	int cursor = c->on;
	int blend = cursor && !d->vnc_cpseudo;
	if (!d->vnc_cpseudo && ck != d->cur_key_vnc) {   /* blended cursor moved: old and new place are damage */
		if (d->vnc_cur_drawn)
			tiles_mark(d, d->vnc_cur_rect.x0 - x0, d->vnc_cur_rect.y0 - y0, d->vnc_cur_rect.x1 - x0,
			           d->vnc_cur_rect.y1 - y0, DIRTY_VNC);
		if (blend)
			tiles_mark(d, cx - x0, cy - y0, cx + (int32_t)c->w - x0, cy + (int32_t)c->h - y0, DIRTY_VNC);
	}
	struct umdisp_rect r[UMDISP_VNC_MAX_RECTS];
	uint32_t n;
	if (d->vnc_full) {
		r[0] = (struct umdisp_rect){ 0, 0, (int32_t)W, (int32_t)H };
		n = 1;
	} else {
		n = tiles_rects(d, DIRTY_VNC, px ? w : 1, px ? h : 1, r, UMDISP_VNC_MAX_RECTS, 0, NULL);
		for (uint32_t i = 0; i < n; i++) {
			r[i].x0 += x0; r[i].x1 += x0;
			r[i].y0 += y0; r[i].y1 += y0;
		}
	}
	struct png_ctx pc = { .px = px, .pw = w, .ph = h, .stride = st, .fmt = fmt, .W = W, .px0 = x0, .py0 = y0,
	                      .cur = c->img, .cursor = blend,
	                      .cx = cx, .cy = cy, .cw = c->w, .ch = c->h };
	struct umdisp_vnc_src src = { .W = W, .H = H, .row = vnc_row, .ctx = &pc, .cursor_on = cursor,
	                              .cur = (const uint32_t *)(const void *)pc.cur, .cstride = UMDISP_CURSOR_MAX,
	                              .cw = c->w, .ch = c->h, .cx = cx, .cy = cy,
	                              .cur_hash = d->vnc_cpseudo ? vnc_cursor_hash(d, c) : 1 };
	/* the cap also spaces the damage checks themselves (the tile scan is most of an attached viewer's cost when the
	   host has no write tracking): look again one interval later, update sent or not */
	int32_t ms = d->cfg.vnc_interval_ms ? d->cfg.vnc_interval_ms : 33;
	d->vnc_next_ns = ms > 0 ? now_ns() + (uint64_t)ms * 1000000ull : 0;
	if (umdisp_vnc_update(d->vnc, &src, r, n)) {
		tiles_clear(d, DIRTY_VNC);
		d->cur_key_vnc = ck;
		d->vnc_cur_drawn = blend;
		d->vnc_cur_rect = (struct umdisp_rect){ cx, cy, cx + (int32_t)c->w, cy + (int32_t)c->h };
		for (uint32_t i = 0; i < n; i++)
			d->perf.damage_px += (uint64_t)(r[i].x1 - r[i].x0) * (uint64_t)(r[i].y1 - r[i].y0);
	}
}

/* the UHP host: changed tiles into one of its buffers, the cursor as its plane or blended. What could not be sent (no
   free buffer, a full socket) stays dirty and goes with the next vblank; nothing here waits for the host */
static void uhp_emit(struct umdisp_dev *d, const uint8_t *px, uint32_t w, uint32_t h, uint32_t st, uint32_t fmt,
                     int32_t x0, int32_t y0, uint32_t W, uint32_t H, const struct curv *c, uint64_t ck)
{
	const int plane = umdisp_uhp_plane(d->uhp, c->w, c->h), blend = c->on && !plane;
	const struct umdisp_rect cr = { c->x, c->y, c->x + (int32_t)c->w, c->y + (int32_t)c->h };
	const uint64_t key = blend ? ck : 1;
	if (key != d->uhp_cur_key) {   /* blended cursor moved: old and new place are damage */
		const struct umdisp_rect o = d->uhp_cur_rect;
		if (d->uhp_cur_key > 1)
			tiles_mark(d, o.x0 - x0, o.y0 - y0, o.x1 - x0, o.y1 - y0, DIRTY_UHP);
		if (blend)
			tiles_mark(d, cr.x0 - x0, cr.y0 - y0, cr.x1 - x0, cr.y1 - y0, DIRTY_UHP);
	}
	struct umdisp_rect r[UMDISP_VNC_MAX_RECTS];
	const uint32_t n = tiles_rects(d, DIRTY_UHP, px ? w : 1, px ? h : 1, r, UMDISP_VNC_MAX_RECTS, 0, NULL);
	for (uint32_t i = 0; i < n; i++) {
		r[i].x0 += x0; r[i].x1 += x0;
		r[i].y0 += y0; r[i].y1 += y0;
	}
	struct png_ctx pc = { .px = px, .pw = w, .ph = h, .stride = st, .fmt = fmt, .W = W, .px0 = x0, .py0 = y0,
	                      .cur = c->img, .cursor = blend, .cx = c->x, .cy = c->y, .cw = c->w, .ch = c->h };
	struct umdisp_vnc_src src = { .W = W, .H = H, .row = vnc_row, .ctx = &pc, .cursor_on = c->on,
	                              .cur = (const uint32_t *)(const void *)c->img, .cstride = UMDISP_CURSOR_MAX,
	                              .cw = c->w, .ch = c->h, .cx = c->x, .cy = c->y, .hx = (int32_t)c->hot_x,
	                              .hy = (int32_t)c->hot_y, .cur_hash = plane ? vnc_cursor_hash(d, c) : 1 };
	/* another source (also one that left, or moved on the screen): what was around it changed too */
	if (umdisp_uhp_update(d->uhp, &src, r, n, d->uhp_src_key != d->src_key, plane, &d->perf.copy_bytes)) {
		tiles_clear(d, DIRTY_UHP);
		d->uhp_src_key = d->src_key;
		d->uhp_cur_key = key;
		d->uhp_cur_rect = cr;
	}
}

/* ---- lat=1: input -> shown, in steps (measurement; d->lock held) ---- */
#define LAT_NA UINT64_MAX
static const char *const lat_names[LAT_NSTEP] = {
	"viewer sent -> host got it",
	"host got it -> in input0",
	"in input0 -> the guest took it",
	"the guest took it -> a change seen",
	"  of which since the scan before (the guest's write lies in here)",
	"change seen -> viewer shown",
	"input -> viewer shown (all)",
};

static const char *const lat_kinds[UMDISP_LAT_NKIND] = { "key", "button", "move", "drag", "wheel" };

/* a changed share frame seq, scanned at t_latch (pointer: only the pointer moved): the input followed (one at a time)
   gets it as its answer once the guest has taken that input; a change before that is not its answer. Only a move
   without a button held takes the pointer's moving as its answer */
static void lat_frame(struct umdisp_dev *d, uint64_t seq, uint64_t t_latch, int pointer)
{
	struct lat_pend *p = &d->lat_pend;
	if (!p->have && !umdisp_share_lat_take(d->share, &p->send, &p->recv, &p->idx, &p->kind))
		return;
	p->have = 1;
	if (pointer && p->kind != UMDISP_LAT_MOVE)
		return;
	uint64_t push = 0, take = 0;
	if (!d->input || !umin_lat_get(d->input, p->idx, &push, &take)) {
		p->have = 0;                         /* no longer in input0's record: lost */
		return;
	}
	if (!take || take > t_latch) {
		d->perf.lat_unrelated++;
		return;
	}
	d->lat_open[seq % LAT_RING] = (struct lat_open){ seq, p->send, p->recv, push, take, t_latch, d->lat_prev_scan,
	                                                 p->kind, (uint32_t)pointer };
	p->have = 0;
}

/* the viewer's ACK of seq: shown at done_ns, or passed over (its change is shown with the next frame, seq + 1) */
static void lat_shown(struct umdisp_dev *d, uint64_t seq, uint64_t done_ns, int passed)
{
	struct lat_open *o = &d->lat_open[seq % LAT_RING];
	if (o->seq != seq || !seq || done_ns < o->change)
		return;
	if (passed) {
		struct lat_open *n = &d->lat_open[(seq + 1) % LAT_RING];
		*n = *o;
		n->seq = seq + 1;
		o->seq = 0;
		return;
	}
	struct lat_done s;
	const int sent = o->send && o->recv >= o->send;
	s.v[0] = sent ? o->recv - o->send : LAT_NA;
	s.v[1] = o->push >= o->recv ? o->push - o->recv : 0;
	s.v[2] = o->take >= o->push ? o->take - o->push : 0;
	s.v[3] = o->change - o->take;
	s.v[4] = o->prev && o->change >= o->prev ? o->change - o->prev : LAT_NA;
	s.v[5] = done_ns - o->change;
	s.v[6] = done_ns >= (sent ? o->send : o->recv) ? done_ns - (sent ? o->send : o->recv) : LAT_NA;
	s.kind = o->kind;
	s.pointer = o->pointer;
	o->seq = 0;
	if (d->lat_n == d->lat_cap) {
		const uint32_t nc = d->lat_cap ? d->lat_cap * 2 : 1024;
		struct lat_done *nv = nc <= LAT_MAX ? realloc(d->lat_done, (size_t)nc * sizeof(*nv)) : NULL;
		if (!nv)
			return;
		d->lat_done = nv;
		d->lat_cap = nc;
	}
	d->lat_done[d->lat_n++] = s;
	d->perf.lat_samples++;
	d->perf.lat_by_pointer += s.pointer;
}

static int cmp_u64(const void *a, const void *b)
{
	const uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
	return x < y ? -1 : x > y;
}

/* the steps of the samples of one class (-1: all; else kind * 2 + answered by the pointer) */
static void lat_block(struct umdisp_dev *d, int cls, uint64_t *v)
{
	uint32_t ns = 0;
	for (uint32_t i = 0; i < d->lat_n; i++)
		ns += cls < 0 || (int)(d->lat_done[i].kind * 2 + d->lat_done[i].pointer) == cls;
	if (!ns)
		return;
	if (cls < 0)
		fprintf(stderr, "umdisplay: lat  all inputs: %u samples\n", ns);
	else
		fprintf(stderr, "umdisplay: lat  %s, answered by %s: %u samples\n", lat_kinds[cls / 2],
		        cls % 2 ? "the pointer alone" : "the picture", ns);
	for (uint32_t k = 0; k < LAT_NSTEP; k++) {
		uint32_t n = 0;
		for (uint32_t i = 0; i < d->lat_n; i++)
			if ((cls < 0 || (int)(d->lat_done[i].kind * 2 + d->lat_done[i].pointer) == cls) &&
			    d->lat_done[i].v[k] != LAT_NA)
				v[n++] = d->lat_done[i].v[k];
		if (!n) {
			fprintf(stderr, "umdisplay: lat   %-66s none\n", lat_names[k]);
			continue;
		}
		qsort(v, n, sizeof(*v), cmp_u64);
		const uint32_t m = n - 1;
		fprintf(stderr, "umdisplay: lat   %-66s p50 %7.1f  p90 %7.1f  p99 %7.1f  max %7.1f ms (%u)\n", lat_names[k],
		        (double)v[m / 2] / 1e6, (double)v[(uint64_t)m * 90 / 100] / 1e6,
		        (double)v[(uint64_t)m * 99 / 100] / 1e6, (double)v[m] / 1e6, n);
	}
}

static void lat_report(struct umdisp_dev *d, const char *when)
{
	fprintf(stderr, "umdisplay: lat (%s): %u samples of input -> shown (%llu of them moves answered by the pointer "
	        "alone); %llu changed frames came before the guest took the input (not its answer)\n", when, d->lat_n,
	        (unsigned long long)d->perf.lat_by_pointer, (unsigned long long)d->perf.lat_unrelated);
	uint64_t *v = d->lat_n ? malloc((size_t)d->lat_n * sizeof(*v)) : NULL;
	for (int cls = -1; v && cls < 2 * UMDISP_LAT_NKIND; cls++)
		lat_block(d, cls, v);
	free(v);
	d->lat_logged = d->lat_n;
}

/* lat=1: input0's tail, looked at every LAT_POLL_NS */
static void *lat_main(void *arg)
{
	struct umdisp_dev *d = arg;
	pthread_setname_np(pthread_self(), "umdisp-lat");
	const struct timespec ts = { 0, (long)LAT_POLL_NS };
	while (!atomic_load(&d->stop)) {
		pthread_mutex_lock(&d->lat_lock);
		if (d->lat_in)
			umin_lat_poll(d->lat_in, now_ns());
		pthread_mutex_unlock(&d->lat_lock);
		nanosleep(&ts, NULL);
	}
	return NULL;
}

static void lat_set_input(struct umdisp_dev *d, struct umin_dev *in)
{
	if (!d->cfg.lat)
		return;
	pthread_mutex_lock(&d->lat_lock);
	if (in && umin_lat_enable(in))
		in = NULL;                           /* no memory: no record */
	d->lat_in = in;
	pthread_mutex_unlock(&d->lat_lock);
}

/* ---- share: ACK -> latency ---- */
static void frm_shown(struct umdisp_dev *d, const struct umshare_shown *s);

static void on_ack(void *ctx, const struct umshare_ack *a)
{
	struct umdisp_dev *d = ctx;
	if (a->type == UMSHARE_SHOWN) {          /* the time only: the ACK before it let go of the pixels */
		struct umshare_shown s;
		memcpy(&s, a, sizeof(s));
		if (d->cfg.frames && d->pic)
			frm_shown(d, &s);
		return;
	}
	if (a->seq > d->pic_share_acked && a->seq <= d->share_seq)
		d->pic_share_acked = a->seq;   /* the viewer is done with every frame up to this one */
	uint32_t i = (uint32_t)(a->seq % LAT_RING);
	if (d->lat_seq[i] != a->seq || a->done_ns < d->lat_vb[i])
		return;
	uint64_t l = a->done_ns - d->lat_vb[i];
	d->perf.lat_n++;
	d->perf.lat_sum_ns += l;
	if (l > d->perf.lat_max_ns)
		d->perf.lat_max_ns = l;
	d->perf.viewer_upload_bytes += a->upload_bytes;
	d->perf.viewer_cpu_ns += a->cpu_ns;
	if (d->cfg.lat)
		lat_shown(d, a->seq, a->done_ns, (a->flags & UMSHARE_ACK_PASSED) != 0);
}

/* ---- picture memory (picture.h): everything the device wrote is checked here before any sink uses it ---- */
#define PIC_SHARE_WAIT_NS 500000000ull   /* a share viewer that has not ACKed for this long no longer holds a buffer */
#define PIC_TRIES 4u

static int pic_desc_ok(const struct umpic_buf *b)
{
	return b->width >= 1 && b->width <= UMPIC_MAX_W && b->height >= 1 && b->height <= UMPIC_MAX_H &&
	       b->stride >= b->width * 4u && (b->stride & 3u) == 0 && (uint64_t)b->stride * b->height <= UMPIC_BUF_SIZE &&
	       b->format == UMPIC_FMT_XRGB8888;
}

/* the cursor fields when the device is not writing them (an even count, the same before and after), checked */
static void pic_cursor_take(struct umdisp_dev *d)
{
	struct umpic_hdr *h = d->pic;
	uint32_t s1 = __atomic_load_n(&h->cur_seq, __ATOMIC_ACQUIRE);
	if ((s1 & 1u) || s1 == d->pic_cseq)
		return;
	uint32_t show = __atomic_load_n(&h->cur_show, __ATOMIC_RELAXED);
	uint32_t slot = __atomic_load_n(&h->cur_slot, __ATOMIC_RELAXED);
	uint32_t w = __atomic_load_n(&h->cur_w, __ATOMIC_RELAXED), ch = __atomic_load_n(&h->cur_h, __ATOMIC_RELAXED);
	int32_t x = __atomic_load_n(&h->cur_x, __ATOMIC_RELAXED), y = __atomic_load_n(&h->cur_y, __ATOMIC_RELAXED);
	uint32_t gen = __atomic_load_n(&h->cur_gen, __ATOMIC_RELAXED);
	uint32_t hx = __atomic_load_n(&h->cur_hot_x, __ATOMIC_RELAXED), hy = __atomic_load_n(&h->cur_hot_y,
	                                                                                  __ATOMIC_RELAXED);
	__atomic_thread_fence(__ATOMIC_ACQUIRE);
	if (__atomic_load_n(&h->cur_seq, __ATOMIC_RELAXED) != s1)
		return;                          /* written meanwhile: the next tick takes it */
	d->pic_cseq = s1;
	const int32_t lim = (int32_t)UMPIC_CURSOR_MAX;
	if (show > 1 || (show && (slot >= UMPIC_NCURSOR || w < 1 || w > UMPIC_CURSOR_MAX || ch < 1 ||
	    ch > UMPIC_CURSOR_MAX || x < -lim || x > (int32_t)UMPIC_MAX_W || y < -lim || y > (int32_t)UMPIC_MAX_H))) {
		d->pic_cursor_bad++;
		show = 0;
	}
	if (!show) {
		slot = w = ch = 0;
		x = y = 0;
	}
	d->pic_cursor.show = show;
	d->pic_cursor.slot = slot;
	d->pic_cursor.w = w;
	d->pic_cursor.h = ch;
	d->pic_cursor.x = x;
	d->pic_cursor.y = y;
	d->pic_cursor.gen = gen;
	d->pic_cursor.hot_x = hx < w ? hx : 0;   /* outside the image: the top-left */
	d->pic_cursor.hot_y = hy < ch ? hy : 0;
}

/* the source fields when the device is not writing them, checked: a scanout must lie inside the memory BAR. A
   wrong one counts as pic_src_bad and shows nothing (UMPIC_SRC_NONE) */
static void pic_src_take(struct umdisp_dev *d)
{
	struct umpic_hdr *h = d->pic;
	uint32_t s1 = __atomic_load_n(&h->src_seq, __ATOMIC_ACQUIRE);
	if ((s1 & 1u) || s1 == d->pic_sseq)
		return;
	uint32_t src = __atomic_load_n(&h->src, __ATOMIC_RELAXED);
	uint64_t off = __atomic_load_n(&h->src_off, __ATOMIC_RELAXED);
	uint32_t w = __atomic_load_n(&h->src_w, __ATOMIC_RELAXED), ht = __atomic_load_n(&h->src_h, __ATOMIC_RELAXED);
	uint32_t st = __atomic_load_n(&h->src_stride, __ATOMIC_RELAXED);
	uint32_t fmt = __atomic_load_n(&h->src_format, __ATOMIC_RELAXED);
	__atomic_thread_fence(__ATOMIC_ACQUIRE);
	if (__atomic_load_n(&h->src_seq, __ATOMIC_RELAXED) != s1)
		return;
	d->pic_sseq = s1;
	int ok = src == UMPIC_SRC_NONE || src == UMPIC_SRC_BUF ||
	         (src == UMPIC_SRC_SURF && d->cfg.frames);   /* frames: only when offered (frames_on) */
	if (src == UMPIC_SRC_REGION)
		ok = d->pic_bar && w >= 1 && w <= UMPIC_MAX_W && ht >= 1 && ht <= UMPIC_MAX_H && st >= w * 4u &&
		     (st & 3u) == 0 && fmt == UMPIC_FMT_XRGB8888 && (off & 3u) == 0 && off <= d->pic_bar_len &&
		     (uint64_t)st * ht <= d->pic_bar_len - off;
	if (!ok) {
		d->pic_src_bad++;
		src = UMPIC_SRC_NONE;
	}
	if (src != UMPIC_SRC_REGION)
		w = ht = st = 0, off = 0;
	if (src != d->pic_src.src || off != d->pic_src.off || w != d->pic_src.w || ht != d->pic_src.h ||
	    st != d->pic_src.stride) {
		d->pic_src.src = src;
		d->pic_src.off = off;
		d->pic_src.w = w;
		d->pic_src.h = ht;
		d->pic_src.stride = st;
		d->pic_src_new = 1;
		if (src == UMPIC_SRC_REGION) {
			d->pic_w = w;
			d->pic_h = ht;
		} else if (src == UMPIC_SRC_BUF && d->pic_ok) {
			d->pic_w = d->pic_desc.width;
			d->pic_h = d->pic_desc.height;
		}
	}
}

/* there is a picture to show: the scanout, a good buffer held, or a frame being sent or kept */
static int pic_have(const struct umdisp_dev *d)
{
	return d->pic_src.src == UMPIC_SRC_REGION || (d->pic_src.src == UMPIC_SRC_BUF && d->pic_ok) ||
	       (d->pic_src.src == UMPIC_SRC_SURF && (d->frm_flight.have || d->frm_front.have));
}

static void frm_tick(struct umdisp_dev *d, uint64_t now);

/*
 * Each tick: take the newest whole buffer (picture.h: hold = latest, then latest again), unless the share viewer may
 * still read the buffer held now (its frame not ACKed yet, for at most PIC_SHARE_WAIT_NS). The description is copied
 * once and checked; a buffer that fails shows nothing new (the last good picture stays). Then the cursor.
 */
static void pic_tick(struct umdisp_dev *d, uint64_t now)
{
	struct umpic_hdr *h = d->pic;
	uint32_t L = __atomic_load_n(&h->latest, __ATOMIC_SEQ_CST);
	int busy = d->share_live && d->pic_cur != UMPIC_NONE && d->pic_share_acked < d->pic_share_seq &&
	           now - d->pic_share_ns < PIC_SHARE_WAIT_NS;
	/* a newer buffer waits for the share viewer's ACK: no share frame from the old one meanwhile (a moving cursor
	   would otherwise keep the old buffer held, frame after frame) */
	d->pic_wait = busy && L < UMPIC_NBUF && L != d->pic_cur;
	if (L < UMPIC_NBUF && L != d->pic_cur && !busy) {
		uint32_t tries = 0;
		for (;;) {
			__atomic_store_n(&h->hold, L, __ATOMIC_SEQ_CST);
			uint32_t L2 = __atomic_load_n(&h->latest, __ATOMIC_SEQ_CST);
			if (L2 == L)
				break;
			d->pic_retries++;
			if (++tries == PIC_TRIES || L2 >= UMPIC_NBUF) {
				L = UMPIC_NONE;          /* the device keeps publishing under us: no buffer this tick */
				break;
			}
			L = L2;
		}
		if (L == UMPIC_NONE) {
			/* the old buffer is no longer held: nothing reads it until a buffer is taken */
			d->pic_cur = UMPIC_NONE;
			d->pic_ok = 0;
		} else {
			/* each field read once (atomic loads: the compiler may not read the device's memory again), then only
			   the copy is checked and used */
			struct umpic_buf b;
			b.width = __atomic_load_n(&h->buf[L].width, __ATOMIC_RELAXED);
			b.height = __atomic_load_n(&h->buf[L].height, __ATOMIC_RELAXED);
			b.stride = __atomic_load_n(&h->buf[L].stride, __ATOMIC_RELAXED);
			b.format = __atomic_load_n(&h->buf[L].format, __ATOMIC_RELAXED);
			b.seq = __atomic_load_n(&h->buf[L].seq, __ATOMIC_RELAXED);
			d->pic_cur = L;
			d->pic_desc = b;
			d->pic_ok = pic_desc_ok(&b);
			d->pic_dirty = 1;
			if (d->pic_ok) {
				if (d->pic_src.src != UMPIC_SRC_REGION) {
					d->pic_w = b.width;
					d->pic_h = b.height;
				}
				if (!d->pic_frames++)
					boot_event(d, EV_PIXELS, "first frame from the picture memory");
			} else {
				d->pic_bad++;
			}
		}
	}
	pic_src_take(d);
	if (d->cfg.frames)
		frm_tick(d, now);
	pic_cursor_take(d);
}

/* ---- frames (cfg.frames, picture.h UMPIC_SRC_SURF): complete frames, read in place, answered in the done ring ---- */
#define FRM_LOG 8u                        /* refused entries logged, one line each; later ones are only counted */
#define FRM_WAKE_GAP_NS 250000ull         /* with frames: at most one wake of the vsync thread this often */
#define FRM_PERIOD_MIN_NS 2000000ull      /* a viewer's refresh period taken: 500 Hz .. */
#define FRM_PERIOD_MAX_NS 100000000ull    /* .. 10 Hz */

/* the frame that is the picture now: the one being sent, else the one kept, else NULL */
static struct frm *frm_cur(struct umdisp_dev *d)
{
	return d->frm_flight.have ? &d->frm_flight : d->frm_front.have ? &d->frm_front : NULL;
}

/* one done entry for the device (picture.h: the entry, then done_head, release) */
static void frm_done(struct umdisp_dev *d, const struct frm *f, uint32_t flags, uint64_t present_ns)
{
	struct umpic_hdr *h = d->pic;
	const uint32_t n = d->frm_done_n++;
	struct umpic_done *o = &h->done[n % UMPIC_NDONE];
	__atomic_store_n(&o->seq, f->e.seq, __ATOMIC_RELAXED);
	__atomic_store_n(&o->surface, f->e.surface, __ATOMIC_RELAXED);
	__atomic_store_n(&o->flags, flags, __ATOMIC_RELAXED);
	__atomic_store_n(&o->present_ns, present_ns, __ATOMIC_RELAXED);
	__atomic_store_n(&o->sent_ns, f->sent_ns, __ATOMIC_RELAXED);
	__atomic_store_n(&h->done_head, n + 1, __ATOMIC_RELEASE);
	d->frm_wake = 1;
}

/* the host and its viewers let go of f: FREE, and f is no longer held. LATE: the viewer never let go of it (its
   500 ms ran out), so it may still read the surface the device now draws into: this one frame may tear there */
static void frm_release(struct umdisp_dev *d, struct frm *f)
{
	if (!f->have)
		return;
	const uint32_t fl = UMPIC_DONE_FREE | (f->sent_ns ? 0u : UMPIC_DONE_DROPPED) | (f->late ? UMPIC_DONE_LATE : 0u);
	d->perf.frm_dropped += !f->sent_ns;
	frm_done(d, f, fl, 0);
	memset(f, 0, sizeof(*f));
}

/* f is the picture now: its size is the picture's, and all of it is new to every sink (no damage from the device
   yet, so a frame dropped before it loses nothing) */
static void frm_is_picture(struct umdisp_dev *d, const struct frm *f)
{
	d->pic_w = f->e.width;
	d->pic_h = f->e.height;
	d->pic_dirty = 1;
}

/* f becomes the picture kept; the one kept before is let go */
static void frm_keep(struct umdisp_dev *d, struct frm *f)
{
	frm_release(d, &d->frm_front);
	d->frm_front = *f;
	memset(f, 0, sizeof(*f));
}

/* f is sent next and is the picture; the one kept before is read by nothing now and is let go */
static void frm_fly(struct umdisp_dev *d, const struct frm *f, uint64_t now)
{
	frm_release(d, &d->frm_front);
	d->frm_flight = *f;
	d->frm_flight.since = now;
	frm_is_picture(d, &d->frm_flight);
}

/* the copy of one entry: a reason it is refused, or NULL. Every sum is of values bounded first, in 64 bits */
static const char *frm_check(const struct umdisp_dev *d, const struct umpic_frame *e)
{
	if (e->seq != d->frm_n + 1)
		return "seq out of order";
	if (e->surface >= UMPIC_NSURF)
		return "surface name out of range";
	if (e->width < 1 || e->width > UMPIC_MAX_W || e->height < 1 || e->height > UMPIC_MAX_H)
		return "size out of range";
	if (e->stride < e->width * 4u || (e->stride & 3u) || e->format != UMPIC_FMT_XRGB8888)
		return "stride or format";
	const uint64_t bytes = (uint64_t)e->stride * e->height;   /* < 2^45: stride < 2^32, height <= UMPIC_MAX_H */
	if (e->mem == UMPIC_MEM_BAR) {
		if (!d->pic_bar || (e->off & 3u) || e->off > d->pic_bar_len || bytes > d->pic_bar_len - e->off)
			return "not inside the memory BAR";
	} else if (e->mem == UMPIC_MEM_PIC) {
		if ((e->off & 3u) || e->off < UMPIC_BUF_OFF || e->off > UMPIC_SIZE || bytes > UMPIC_SIZE - e->off)
			return "not inside the picture memory's buffers";
	} else {
		return "memory kind";
	}
	const struct frm *held[3] = { &d->frm_front, &d->frm_flight, &d->frm_pend };
	for (int i = 0; i < 3; i++)
		if (held[i]->have && held[i]->e.surface == e->surface)
			return "its surface is still held";
	return NULL;
}

/* with no share viewer to say when it showed a frame (VNC and PNG read the picture at their own times, or nothing
   does), a frame is shown when it becomes the picture: SHOWN now, once. The device waits for SHOWN before it
   answers the guest's present, so a frame nobody will report must not wait. The time is read here: the tick's
   time may lie before the device wrote the entry */
static void frm_shown_here(struct umdisp_dev *d, struct frm *f)
{
	if (!f->have || f->shown)
		return;
	f->shown = 1;
	d->perf.frm_shown_here++;
	frm_done(d, f, UMPIC_DONE_SHOWN, now_ns());
}

/* a good frame: with no viewer it is kept at once (the one before is let go); else it is sent next (the one kept is
   let go), or waits behind the one being sent (replacing an older one waiting, which is dropped) */
static void frm_put(struct umdisp_dev *d, const struct umpic_frame *e, uint64_t now)
{
	struct frm f = { .e = *e, .have = 1, .since = now };
	d->perf.frm_taken++;
	if (!d->share_live) {
		frm_keep(d, &f);
		frm_is_picture(d, &d->frm_front);
		frm_shown_here(d, &d->frm_front);
	} else if (!d->frm_flight.have) {
		frm_fly(d, &f, now);
	} else {
		frm_release(d, &d->frm_pend);
		d->frm_pend = f;
	}
}

/* the ring's new entries, each copied once, then checked; a refused one gets a BAD entry and is never read */
static void frm_take(struct umdisp_dev *d, uint64_t now)
{
	struct umpic_hdr *h = d->pic;
	uint32_t head = __atomic_load_n(&h->frm_head, __ATOMIC_ACQUIRE);
	uint32_t avail = head - (uint32_t)d->frm_n;
	if (avail > 0x80000000u) {            /* frm_head went back: a device that started again */
		fprintf(stderr, "umdisplay: frames: the device's frame ring went back (head %u, %llu taken): from 0\n",
		        head, (unsigned long long)d->frm_n);
		d->frm_n = 0;
		/* the frames of the device before are dropped without done entries (their numbers are the new device's
		   now), and the last picture with them */
		memset(&d->frm_front, 0, sizeof(d->frm_front));
		memset(&d->frm_flight, 0, sizeof(d->frm_flight));
		memset(&d->frm_pend, 0, sizeof(d->frm_pend));
		memset(d->frm_sent, 0, sizeof(d->frm_sent));
		avail = head;
	}
	if (avail > UMPIC_NFRM) {             /* more than the ring holds: the oldest were written over */
		if (d->frm_logged < FRM_LOG) {
			d->frm_logged++;
			fprintf(stderr, "umdisplay: frames: %u entries at once (the ring holds %u): the oldest are skipped\n",
			        avail, UMPIC_NFRM);
		}
		d->perf.frm_bad += avail - UMPIC_NFRM;
		d->frm_n += avail - UMPIC_NFRM;
		avail = UMPIC_NFRM;
	}
	for (uint32_t k = 0; k < avail; k++) {
		const struct umpic_frame *s = &h->frm[(uint32_t)d->frm_n % UMPIC_NFRM];
		struct umpic_frame e;
		e.seq = __atomic_load_n(&s->seq, __ATOMIC_RELAXED);
		e.off = __atomic_load_n(&s->off, __ATOMIC_RELAXED);
		e.surface = __atomic_load_n(&s->surface, __ATOMIC_RELAXED);
		e.width = __atomic_load_n(&s->width, __ATOMIC_RELAXED);
		e.height = __atomic_load_n(&s->height, __ATOMIC_RELAXED);
		e.stride = __atomic_load_n(&s->stride, __ATOMIC_RELAXED);
		e.format = __atomic_load_n(&s->format, __ATOMIC_RELAXED);
		e.mem = __atomic_load_n(&s->mem, __ATOMIC_RELAXED);
		e.done_ns = __atomic_load_n(&s->done_ns, __ATOMIC_RELAXED);
		__atomic_thread_fence(__ATOMIC_ACQUIRE);
		/* the slot is written again only after NFRM more entries: if the head got that far meanwhile, the copy
		   may be of a mix */
		const uint32_t head2 = __atomic_load_n(&h->frm_head, __ATOMIC_ACQUIRE);
		const char *why = head2 - (uint32_t)d->frm_n > UMPIC_NFRM ? "written over while read" : frm_check(d, &e);
		if (why) {
			d->perf.frm_bad++;
			if (d->frm_logged < FRM_LOG) {
				d->frm_logged++;
				fprintf(stderr, "umdisplay: frames: entry %llu refused (%s), not read%s\n",
				        (unsigned long long)(d->frm_n + 1), why,
				        d->frm_logged == FRM_LOG ? "; later ones only counted" : "");
			}
			const struct frm bad = { .e = { .seq = d->frm_n + 1, .surface = e.surface } };
			frm_done(d, &bad, UMPIC_DONE_BAD, 0);
		} else {
			frm_put(d, &e, now);
		}
		d->frm_n++;
	}
}

/* the viewer's side: the frame being sent is let go of when the viewer ACKed it (or a later frame), when the viewer
   left (it holds nothing), or after PIC_SHARE_WAIT_NS (late: see frm_release); it is then the picture kept, and
   the one waiting is sent next. No viewer: all of them settle at once, the newest kept */
static void frm_settle(struct umdisp_dev *d, uint64_t now)
{
	for (;;) {
		if (!d->frm_flight.have && d->frm_pend.have) {
			frm_fly(d, &d->frm_pend, now);
			memset(&d->frm_pend, 0, sizeof(d->frm_pend));
		}
		struct frm *f = &d->frm_flight;
		if (!f->have)
			return;
		const int acked = f->share_seq && d->pic_share_acked >= f->share_seq;
		const int late = !acked && d->share_live && now - f->since >= PIC_SHARE_WAIT_NS;
		if (!acked && !late && d->share_live)
			return;
		if (late && f->share_seq) {   /* sent and never let go of; a frame never sent cannot be read */
			f->late = 1;
			d->perf.frm_late++;
		}
		if (!d->share_live)           /* the viewer left: nobody else will say it was shown */
			frm_shown_here(d, f);
		frm_keep(d, f);
	}
}

/* every frame let go (the source is no longer frames, or the display closes) */
static void frm_reset(struct umdisp_dev *d)
{
	if (d->frm_flight.have && d->frm_flight.share_seq && d->pic_share_acked < d->frm_flight.share_seq)
		d->frm_flight.late = 1;           /* the viewer may still read it */
	frm_release(d, &d->frm_pend);
	frm_release(d, &d->frm_flight);
	frm_release(d, &d->frm_front);
}

/* the device's wake after done entries (never blocks: the eventfd is non-blocking, a full count is a wake already) */
static void frm_wake_dev(struct umdisp_dev *d)
{
	if (!d->frm_wake)
		return;
	d->frm_wake = 0;
	if (d->frm_hefd >= 0) {
		const uint64_t one = 1;
		if (write(d->frm_hefd, &one, sizeof(one)) < 0 && errno != EAGAIN)
			d->frm_hefd = -1;
	}
}

/* each tick and wake, with d->lock: settle, take the ring, settle again (a frame may be kept at once), wake */
static void frm_tick(struct umdisp_dev *d, uint64_t now)
{
	if (d->pic_src.src != UMPIC_SRC_SURF) {
		frm_reset(d);
	} else {
		frm_settle(d, now);
		frm_take(d, now);
		frm_settle(d, now);
	}
	frm_wake_dev(d);
}

/* a frame's first share FRAME went out: noted for the viewer's SHOWN */
static void frm_note_sent(struct umdisp_dev *d, const struct frm *f)
{
	const uint32_t n = sizeof(d->frm_sent) / sizeof(d->frm_sent[0]);
	d->frm_sent[d->frm_nsent++ % n] = *f;
}

/* the viewer's SHOWN for its FRAME seq: the frame that was the picture in that FRAME (the last one sent at or before
   it) was shown then, once; a FRAME the viewer passed over gets no SHOWN, its frame is shown with a later one. The
   times are the viewer's: they are checked to lie after the send and not ahead of now */
static void frm_shown(struct umdisp_dev *d, const struct umshare_shown *s)
{
	const uint64_t now = now_ns();
	if (s->period_ns >= FRM_PERIOD_MIN_NS && s->period_ns <= FRM_PERIOD_MAX_NS)
		__atomic_store_n(&d->pic->view_period_ns, s->period_ns, __ATOMIC_RELAXED);
	struct frm *f = NULL;
	for (size_t i = 0; i < sizeof(d->frm_sent) / sizeof(d->frm_sent[0]); i++) {
		struct frm *c = &d->frm_sent[i];
		if (c->have && c->share_seq <= s->seq && (!f || c->share_seq > f->share_seq))
			f = c;
	}
	if (!f || f->shown || s->present_ns < f->sent_ns || s->present_ns > now)
		return;
	f->shown = 1;
	d->perf.frm_shown++;
	if (f->e.done_ns && f->e.done_ns <= s->present_ns) {
		const uint64_t l = s->present_ns - f->e.done_ns;
		d->perf.frm_present_n++;
		d->perf.frm_present_sum_ns += l;
		if (l > d->perf.frm_present_max_ns)
			d->perf.frm_present_max_ns = l;
	}
	frm_done(d, f, UMPIC_DONE_SHOWN, s->present_ns);
	frm_wake_dev(d);
}

/* the source's pixels (the scanout in the memory BAR, the held buffer, or the frame that is the picture), or NULL */
static const uint8_t *pic_pixels(struct umdisp_dev *d, uint32_t *w, uint32_t *h, uint32_t *st, uint32_t *fmt)
{
	if (d->pic_src.src == UMPIC_SRC_SURF) {
		const struct frm *f = frm_cur(d);
		if (!f || (f->e.mem == UMPIC_MEM_BAR && !d->pic_bar))
			return NULL;
		*w = f->e.width;
		*h = f->e.height;
		*st = f->e.stride;
		*fmt = UMDISP_FMT_XRGB8888;
		return f->e.mem == UMPIC_MEM_BAR ? d->pic_bar + f->e.off : (const uint8_t *)d->pic + f->e.off;
	}
	if (d->pic_src.src == UMPIC_SRC_REGION) {
		*w = d->pic_src.w;
		*h = d->pic_src.h;
		*st = d->pic_src.stride;
		*fmt = UMDISP_FMT_XRGB8888;
		return d->pic_bar + d->pic_src.off;
	}
	if (d->pic_src.src != UMPIC_SRC_BUF || !d->pic_ok || d->pic_cur >= UMPIC_NBUF)
		return NULL;
	*w = d->pic_desc.width;
	*h = d->pic_desc.height;
	*st = d->pic_desc.stride;
	*fmt = UMDISP_FMT_XRGB8888;
	return (const uint8_t *)d->pic + UMPIC_BUF_OFF + (uint64_t)d->pic_cur * UMPIC_BUF_SIZE;
}

/* host-resident pages of the display0 window (page cache of the RAM memfd), in KiB */
static uint64_t shm_resident_kb(struct umdisp_dev *d)
{
	long pg = sysconf(_SC_PAGESIZE);
	size_t n = (d->env.shm_size + (uint64_t)pg - 1) / (uint64_t)pg;
	unsigned char *v = malloc(n);
	uint64_t r = 0;
	if (v && mincore(d->env.shm, d->env.shm_size, v) == 0)
		for (size_t i = 0; i < n; i++)
			r += v[i] & 1;
	free(v);
	return r * (uint64_t)pg / 1024;
}

/* framebuffer pages past the visible mode: how many are resident, and how many of those hold non-zero bytes (a
   zero-filled resident page came from a read fault or a clear, not from drawing) */
static void beyond_visible(struct umdisp_dev *d, uint64_t *res_kb, uint64_t *nz_kb)
{
	struct umdisp_shm *s = d->shm;
	const struct umdisp_plane *p = &s->planes[0];
	long pg = sysconf(_SC_PAGESIZE);
	uint64_t used = p->src_kind == UMDISP_SRC_FB ? (uint64_t)p->stride * p->height : 0;
	uint64_t a = (used + (uint64_t)pg - 1) / (uint64_t)pg * (uint64_t)pg, end = (uint64_t)s->fb_size * s->fb_count;
	*res_kb = *nz_kb = 0;
	if (!used || a >= end)
		return;
	const uint8_t *base = (const uint8_t *)d->env.shm + s->fb_offset;
	size_t n = (end - a) / (uint64_t)pg;
	unsigned char *v = malloc(n);
	if (v && mincore((void *)(base + a), end - a, v) == 0)
		for (size_t i = 0; i < n; i++) {
			if (!(v[i] & 1))
				continue;
			*res_kb += (uint64_t)pg / 1024;
			const uint64_t *q = (const uint64_t *)(const void *)(base + a + i * (uint64_t)pg);
			for (long k = 0; k < pg / 8; k++)
				if (q[k]) {
					*nz_kb += (uint64_t)pg / 1024;
					break;
				}
		}
	free(v);
}

/* tracker counters (runtime; absent in tests) */
void um_phys_track_stats(uint64_t out[8]) __attribute__((weak));

static void perf_log(struct umdisp_dev *d, const char *when)
{
	const struct umdisp_perf *p = &d->perf;
	uint64_t bres, bnz;
	beyond_visible(d, &bres, &bnz);
	fprintf(stderr, "umdisplay: memory %s: display0 window %llu KiB (fbs %u x %u KiB), resident %llu KiB; damage source: "
	        "%llu tracked frames (%llu runs), %llu frames' worth scanned (%llu idle band scans); past the visible mode: "
	        "%llu KiB resident, %llu KiB non-zero\n", when, (unsigned long long)(d->env.shm_size / 1024),
	        d->shm->fb_count, d->shm->fb_size / 1024, (unsigned long long)shm_resident_kb(d),
	        (unsigned long long)p->tracked_frames, (unsigned long long)p->tracked_runs,
	        (unsigned long long)(p->scan_bytes / (d->shm->fb_size ? d->shm->fb_size : 1)),
	        (unsigned long long)p->band_scans, (unsigned long long)bres, (unsigned long long)bnz);
	if (d->trk_on) {
		uint64_t t[8] = { 0 };
		if (um_phys_track_stats)
			um_phys_track_stats(t);
		fprintf(stderr, "umdisplay: tracking %s: %llu tracked frames, tracker cpu %llu us (%llu us per call), %llu safety "
		        "bands; runtime: %llu calls, %llu run scans, %llu written pages, %llu arms, %llu re-arms, %llu errors, "
		        "%llu overflows\n", when, (unsigned long long)p->tracked_frames, (unsigned long long)(p->tracked_ns / 1000),
		        (unsigned long long)(p->tracked_frames ? p->tracked_ns / 1000 / p->tracked_frames : 0),
		        (unsigned long long)p->safety_scans, (unsigned long long)t[0], (unsigned long long)t[1],
		        (unsigned long long)t[3], (unsigned long long)t[4], (unsigned long long)t[5], (unsigned long long)t[6],
		        (unsigned long long)t[7]);
	}
	uint64_t c = p->consumed ? p->consumed : 1;
	fprintf(stderr, "umdisplay: perf %s: vblanks %llu consumed %llu | per consumed frame: copied %llu B, scanned %llu B, "
	        "encoded %llu B, damage %llu px, cpu %llu us (max %llu us) | share frames %llu (%llu with damage, the "
	        "others the cursor only) busy %llu, viewer upload "
	        "%llu B/frame | latency vblank->viewer done avg %llu us max %llu us (n %llu), vblank->png written avg %llu us "
	        "(n %llu) | guest damage rects %llu\n", when,
	        (unsigned long long)p->vblanks, (unsigned long long)p->consumed, (unsigned long long)(p->copy_bytes / c),
	        (unsigned long long)(p->scan_bytes / c), (unsigned long long)(p->encode_bytes / c),
	        (unsigned long long)(p->damage_px / c), (unsigned long long)(p->cpu_ns / c / 1000),
	        (unsigned long long)(p->cpu_ns_max / 1000), (unsigned long long)p->share_frames,
	        (unsigned long long)p->share_pictures, (unsigned long long)p->share_busy,
	        (unsigned long long)(p->share_frames ? p->viewer_upload_bytes / p->share_frames : 0),
	        (unsigned long long)(p->lat_n ? p->lat_sum_ns / p->lat_n / 1000 : 0),
	        (unsigned long long)(p->lat_max_ns / 1000), (unsigned long long)p->lat_n,
	        (unsigned long long)(p->png_n ? p->png_sum_ns / p->png_n / 1000 : 0), (unsigned long long)p->png_n,
	        (unsigned long long)p->guest_damage_rects);
	struct rusage ru;
	getrusage(RUSAGE_SELF, &ru);
	uint64_t proc_ms = (uint64_t)(ru.ru_utime.tv_sec + ru.ru_stime.tv_sec) * 1000ull +
	                   (uint64_t)(ru.ru_utime.tv_usec + ru.ru_stime.tv_usec) / 1000ull;
	fprintf(stderr, "umdisplay: host t+%llu s: process cpu %llu ms\n", (unsigned long long)((now_ns() - d->t0_ns) / 1000000000ull),
	        (unsigned long long)proc_ms);
	fprintf(stderr, "umdisplay: irq %s: vblanks %llu, interrupts raised %llu (%llu with VSYNC); guest VBL interrupts "
	        "handled %llu, dropped (handler disabled) %llu; irq_mask %#x; vsync thread cpu %llu ms\n", when,
	        (unsigned long long)p->vblanks, (unsigned long long)p->irqs_raised, (unsigned long long)p->vsync_irqs,
	        (unsigned long long)d->shm->guest_vbl_delivered, (unsigned long long)d->shm->guest_vbl_dropped,
	        d->shm->irq_mask, (unsigned long long)(p->vsync_thread_cpu_ns / 1000000));
	if (d->vnc) {
		uint64_t vu, vb, vr, vc;
		uint64_t zi, zo;
		umdisp_vnc_stats(d->vnc, &vu, &vb, &vr, &vc);
		umdisp_vnc_zstats(d->vnc, &zi, &zo);
		fprintf(stderr, "umdisplay: vnc %s: clients %llu, updates %llu, rects %llu, bytes sent %llu; zrle %llu -> %llu "
		        "bytes\n", when, (unsigned long long)vc, (unsigned long long)vu, (unsigned long long)vr,
		        (unsigned long long)vb, (unsigned long long)zi, (unsigned long long)zo);
	}
	if (d->cfg.damage_stat)
		fprintf(stderr, "umdisplay: damage %s: %llu vblanks tracked, %llu with primary damage (%llu px total, %llu px per "
		        "damaged vblank), %llu with a cursor-plane change; scan+track cpu %llu ms\n", when,
		        (unsigned long long)p->stat_frames, (unsigned long long)p->stat_changed, (unsigned long long)p->stat_px,
		        (unsigned long long)(p->stat_changed ? p->stat_px / p->stat_changed : 0),
		        (unsigned long long)p->stat_cursor, (unsigned long long)(p->cpu_ns / 1000000));
	if (d->cfg.look_ms)
		fprintf(stderr, "umdisplay: look %s: every %u ms after input: %llu looks (cpu %llu us each), %llu frames sent "
		        "by a look\n", when, d->cfg.look_ms, (unsigned long long)p->look_scans,
		        (unsigned long long)(p->look_scans ? p->look_cpu_ns / p->look_scans / 1000 : 0),
		        (unsigned long long)p->look_sent);
	if (d->cfg.vb_phase_ms)
		fprintf(stderr, "umdisplay: vbphase %s: %u ms after the guest's vblank: %llu of %llu vblanks placed so "
		        "(the guest's period %llu us)\n", when, d->cfg.vb_phase_ms, (unsigned long long)p->ref_ticks,
		        (unsigned long long)p->vblanks, (unsigned long long)(p->ref_period_ns / 1000));
	if (p->fd_rings || p->fd_ignored || p->fd_flips)
		fprintf(stderr, "umdisplay: framedone %s: %llu rings (%llu more with nobody looking, not looked at), %llu "
		        "looks (cpu %llu us each), %llu with a frame of damage sent, %llu with a frame of the cursor only, "
		        "%llu with VNC due, %llu followed by a vblank that found more damage; ring seen -> sent avg %llu us "
		        "max %llu us; %llu viewer bit changes\n", when,
		        (unsigned long long)p->fd_rings, (unsigned long long)p->fd_ignored, (unsigned long long)p->fd_looks,
		        (unsigned long long)(p->fd_looks ? p->fd_cpu_ns / p->fd_looks / 1000 : 0),
		        (unsigned long long)p->fd_sent, (unsigned long long)p->fd_cursor, (unsigned long long)p->fd_vnc,
		        (unsigned long long)p->fd_more,
		        (unsigned long long)(p->fd_sent ? p->fd_sum_ns / p->fd_sent / 1000 : 0),
		        (unsigned long long)(p->fd_max_ns / 1000), (unsigned long long)p->fd_flips);
	if (d->cfg.frames)
		fprintf(stderr, "umdisplay: frames %s: %llu taken, %llu sent, %llu shown (%llu more with no share viewer), "
		        "%llu dropped, %llu refused, %llu late (may have torn); guest done -> present returned avg %llu us max "
		        "%llu us (%llu)\n", when, (unsigned long long)p->frm_taken, (unsigned long long)p->frm_sent,
		        (unsigned long long)p->frm_shown, (unsigned long long)p->frm_shown_here,
		        (unsigned long long)p->frm_dropped, (unsigned long long)p->frm_bad, (unsigned long long)p->frm_late,
		        (unsigned long long)(p->frm_present_n ? p->frm_present_sum_ns / p->frm_present_n / 1000 : 0),
		        (unsigned long long)(p->frm_present_max_ns / 1000), (unsigned long long)p->frm_present_n);
}

/*
 * Pixel work of one vblank, for the consumers that want this frame. The primary source is read in place (guest
 * VRAM for UMDISP_SRC_FB): the PNG encoder converts row by row, the share viewer gets offsets + damage only.
 * Only the SDL window still composes into d->frame (and SDL copies again into its texture).
 */
static void emit_frame(struct umdisp_dev *d, uint32_t W, uint32_t H, int png_due, uint64_t t_latch)
{
	struct umdisp_shm *s = d->shm;
	struct umdisp_plane *p = &s->planes[0];
	uint64_t cpu0 = thread_cpu_ns();
	struct curv cv;
	cursor_get(d, &cv);
	int cursor = cv.on;
	uint8_t *tmp = NULL;
	uint32_t w = 0, h = 0, st = 0, fmt = 0;
	const uint8_t *px = d->pic ? pic_pixels(d, &w, &h, &st, &fmt) : plane_pixels(d, p, &tmp, &w, &h, &st, &fmt);
	int32_t x0 = d->pic ? 0 : p->x, y0 = d->pic ? 0 : p->y;
	d->perf.consumed++;

	/* damage. The picture memory: its buffers take turns, so the key is the size and not the buffer; only a buffer
	   taken since the last scan is hashed (a held buffer does not change). The scanout in the memory BAR: the guest
	   writes it with no signal, so it is hashed in place on every frame */
	const int region = d->pic && d->pic_src.src == UMPIC_SRC_REGION;
	d->pic_src_new = 0;
	uint64_t key = px ? ((uint64_t)w << 48 ^ (uint64_t)h << 32 ^ (uint64_t)st << 8 ^ fmt) : 0;
	if (px && !d->pic)
		key ^= (uint64_t)(uintptr_t)px ^ (uint64_t)p->req_gen << 20;
	if (px && region)
		key ^= d->pic_src.off ^ 1ull << 63;
	if (key != d->src_key || !d->tile_dirty) {
		d->src_key = key;
		tiles_reset(d, px ? w : 1, px ? h : 1);
		d->look_scanned = 0;
	}
	const int surf = d->pic && d->pic_src.src == UMPIC_SRC_SURF;
	if (px && d->tile_dirty && surf) {
		/* frames: nothing is hashed. A new frame is new everywhere (the device gives no damage yet), so a frame
		   dropped before it loses nothing: the whole of the next one goes out */
		if (d->pic_dirty)
			tiles_mark(d, 0, 0, (int32_t)w, (int32_t)h, DIRTY_ALL);
		d->pic_dirty = 0;
	} else if (px && d->tile_dirty && region) {
		if (!d->look_scanned)             /* a look just hashed it (lookms) */
			tiles_scan(d, px, w, h, st, 0, d->nty);
		d->look_scanned = 0;
		d->pic_region_frames++;
	} else if (px && d->tile_dirty && d->pic) {
		if (d->pic_dirty || !d->tiles_valid)
			tiles_scan(d, px, w, h, st, 0, d->nty);
		d->pic_dirty = 0;
	} else if (px && d->tile_dirty) {
		if (s->damage.guest_reports)
			ring_drain(d, w, h);
		else if (!d->tiles_valid || pages_drain(d, px, w, h, st, t_latch) < 0)
			tiles_scan_backoff(d, px, w, h, st);   /* first frame of a source, or no write tracking: hash in place */
		else
			d->perf.tracked_frames++;
		/* reports beside the tracking: the guest kernel's own writes, which the tracker does not see */
		if (!s->damage.guest_reports && __atomic_load_n(&s->damage.head, __ATOMIC_ACQUIRE) != s->damage.tail)
			ring_rescan(d, px, w, h, st);
	}
	uint64_t ck = cursor_key(&cv);

	if (d->sdl) {
		const uint32_t *fr = compose(d, W, H);
		if (fr) {
			umdisp_sdl_present(d->sdl, fr, W, H);
			d->perf.copy_bytes += (uint64_t)W * H * 4;   /* SDL_UpdateTexture */
		}
	}

	if (d->cfg.damage_stat && d->tile_dirty) {
		struct umdisp_rect r[256];   /* more rects than umshare: the px count stays near exact */
		uint64_t npx = 0;
		uint32_t nd = tiles_rects(d, DIRTY_STAT, px ? w : 1, px ? h : 1, r, 256, 1, &npx);
		d->perf.stat_frames++;
		d->perf.stat_changed += nd != 0;
		d->perf.stat_px += npx;
		if (ck != d->cur_key_stat) {
			d->cur_key_stat = ck;
			d->perf.stat_cursor++;
		}
	}

	if (png_due && d->tile_dirty) {
		struct umdisp_rect r[1];
		uint32_t nd = tiles_rects(d, DIRTY_PNG, px ? w : 1, px ? h : 1, r, 1, 1, NULL);
		if (nd || ck != d->cur_key_png) {
			d->cur_key_png = ck;
			struct png_ctx pc = { .px = px, .pw = w, .ph = h, .stride = st, .fmt = fmt, .W = W, .px0 = x0, .py0 = y0,
			                      .cur = cv.img, .cursor = cursor, .cx = cv.x, .cy = cv.y, .cw = cv.w, .ch = cv.h };
			char path[4096];
			snprintf(path, sizeof(path), "%s/frame-%06llu.png", d->cfg.png_dir, (unsigned long long)d->frames_written);
			uint64_t nb = 0;
			if (umdisp_write_png_rows(path, W, H, png_row, &pc, &nb) == 0) {
				d->frames_written++;
				d->perf.encode_bytes += nb;
				uint64_t l = now_ns() - t_latch;
				d->perf.png_n++;
				d->perf.png_sum_ns += l;
				if (l > d->perf.png_max_ns)
					d->perf.png_max_ns = l;
			}
		}
	}

	if (d->share_live && d->tile_dirty && !d->pic_wait) {   /* pic_wait: the cursor goes with the next buffer */
		struct umshare_frame f;
		memset(&f, 0, sizeof(f));
		uint64_t npx = 0;
		f.ndamage = tiles_rects(d, DIRTY_SHARE, px ? w : 1, px ? h : 1, f.damage, UMSHARE_MAX_DAMAGE, 0, &npx);
		if (f.ndamage || ck != d->cur_key_share) {
			f.type = UMSHARE_FRAME;
			f.seq = ++d->share_seq;
			f.vblank_ns = t_latch;
			f.width = W; f.height = H;
			f.src_w = w; f.src_h = h; f.stride = st; f.format = fmt;
			f.plane_x = x0; f.plane_y = y0;
			f.px_off = UMSHARE_NO_PIXELS;
			uint32_t nseg = 0;
			const struct frm *cf = surf ? frm_cur(d) : NULL;
			if (px && (region || (cf && cf->e.mem == UMPIC_MEM_BAR))) {   /* the memory BAR's fd, the first */
				f.px_off = d->pic_bar_off + (region ? d->pic_src.off : cf->e.off);
			} else if (px && d->pic) {       /* a buffer of the picture memory's fd (a frame there too) */
				f.px_off = (uint64_t)(px - (const uint8_t *)d->pic);
				f.px_fd = d->pic_share_fd;
			} else if (px && !tmp && d->ram_hva && px >= d->ram_hva &&
			           px + (size_t)st * h <= d->ram_hva + d->env.ram_size)
				f.px_off = (uint64_t)(px - d->ram_hva);
			else if (px && !tmp && px == d->pv_va && share_seg_list(d, (uint64_t)st * h, &nseg) == 0) {
				f.px_off = UMSHARE_SEGS;   /* v2: the viewer remaps the same pages itself */
				f.seg_gen = d->pv_gen;
				f.nsegs = d->share_seg_gen == d->pv_gen ? 0 : nseg;
			}
			f.cursor_enable = (uint32_t)cursor;
			f.cursor_w = cv.w; f.cursor_h = cv.h; f.cursor_gen = cv.gen;
			f.cursor_x = cv.x; f.cursor_y = cv.y;
			f.cursor_hot_x = cv.hot_x; f.cursor_hot_y = cv.hot_y;
			f.cursor_off = cv.off;
			f.cursor_fd = d->pic ? d->pic_share_fd : 0;
			f.send_ns = now_ns();
			int r = umdisp_share_send(d->share, &f, f.nsegs ? d->share_segs : NULL);
			if (r == 0) {
				if (f.nsegs)
					d->share_seg_gen = f.seg_gen;
				if (d->pic && px && !region && !surf) {   /* the viewer reads this buffer until it ACKs this frame */
					d->pic_share_seq = f.seq;
					d->pic_share_ns = f.send_ns;
				}
				struct frm *sf = surf ? frm_cur(d) : NULL;   /* the flight, or the one kept to a new viewer */
				if (sf && !sf->share_seq && f.ndamage) {
					sf->share_seq = f.seq;   /* the viewer holds it until it ACKs this frame or a later one */
					sf->sent_ns = f.send_ns;
					d->perf.frm_sent++;
					frm_note_sent(d, sf);
				}
				tiles_clear(d, DIRTY_SHARE);
				d->cur_key_share = ck;
				d->perf.share_frames++;
				d->perf.share_pictures += f.ndamage != 0;
				d->perf.damage_px += npx;
				uint32_t i = (uint32_t)(f.seq % LAT_RING);
				d->lat_seq[i] = f.seq;
				d->lat_vb[i] = t_latch;
				if (d->cfg.lat) {   /* the picture changed, or only the pointer's hot spot moved */
					const int32_t hx = cv.x + (int32_t)cv.hot_x, hy = cv.y + (int32_t)cv.hot_y;
					const int moved = cursor && (!d->lat_cur_on || hx != d->lat_cx || hy != d->lat_cy);
					if (f.ndamage || moved)
						lat_frame(d, f.seq, t_latch, !f.ndamage);
					d->lat_cur_on = cursor;
					d->lat_cx = hx;
					d->lat_cy = hy;
				}
			} else if (r == -EAGAIN) {
				d->perf.share_busy++;   /* damage stays set: it is coalesced into the next frame */
			} else {
				d->share_live = 0;
			}
		}
		d->lat_prev_scan = t_latch;   /* lat=1: a change seen later was written after this scan */
	}
	if (d->vnc_ready && d->tile_dirty)
		vnc_emit(d, px, w, h, st, fmt, x0, y0, W, H, &cv, ck);
	if (d->tile_dirty && umdisp_uhp_connected(d->uhp))
		uhp_emit(d, px, w, h, st, fmt, x0, y0, W, H, &cv, ck);
	free(tmp);
	uint64_t dt = thread_cpu_ns() - cpu0;
	d->perf.cpu_ns += dt;
	if (dt > d->perf.cpu_ns_max)
		d->perf.cpu_ns_max = dt;
}

/*
 * Clipboard (dev_display.h 1.2), each vblank with d->lock held. Host -> guest: client text from vnc.c goes into
 * buffer [0] under the host seqlock. Guest -> host: a new even guest_seq is copied out of buffer [1] and re-checked
 * (a guest write that raced the copy is retried next vblank), then sent to the client. Text is never logged.
 */
static void clip_tick(struct umdisp_dev *d)
{
	struct umdisp_clip *c = &d->shm->clip;
	uint8_t *buf = (uint8_t *)d->shm + c->offset;
	char *in = NULL;
	uint32_t inlen = 0;
	uint32_t on = umdisp_vnc_clip_poll(d->vnc, &in, &inlen) ? 1 : 0;
	if (on != c->enabled) {
		__atomic_store_n(&c->enabled, on, __ATOMIC_RELEASE);
		if (!on)   /* the next client starts from the guest's next change, not from text it never saw */
			d->clip_guest_seq = __atomic_load_n(&c->guest_seq, __ATOMIC_ACQUIRE) & ~1u;
	}
	if (in) {
		if (inlen <= c->size) {
			uint32_t q = c->host_seq;
			__atomic_store_n(&c->host_seq, q | 1u, __ATOMIC_RELAXED);
			__atomic_thread_fence(__ATOMIC_RELEASE);
			memcpy(buf, in, inlen);
			c->host_len = inlen;
			__atomic_store_n(&c->host_seq, (q | 1u) + 1u, __ATOMIC_RELEASE);
			d->clip_to_guest++;
			d->clip_to_guest_bytes += inlen;
		}
		free(in);
	}
	uint32_t g = __atomic_load_n(&c->guest_seq, __ATOMIC_ACQUIRE);
	if (g == d->clip_guest_seq || (g & 1u))
		return;
	uint32_t len = __atomic_load_n(&c->guest_len, __ATOMIC_RELAXED);
	if (len > c->size) {
		d->clip_guest_seq = g;   /* a broken guest write: ignored */
		d->clip_bad++;
		return;
	}
	char *t = malloc(len ? len : 1);
	if (!t)
		return;
	memcpy(t, buf + c->size, len);
	__atomic_thread_fence(__ATOMIC_ACQUIRE);
	if (__atomic_load_n(&c->guest_seq, __ATOMIC_RELAXED) != g) {
		d->clip_retries++;
	} else {
		d->clip_guest_seq = g;
		if (on) {
			umdisp_vnc_clip_send(d->vnc, t, len);
			d->clip_to_client++;
			d->clip_to_client_bytes += len;
		}
	}
	free(t);
}

/* resize: note the guest taking an offered mode, then offer a settled SetDesktopSize as the new preferred mode
   (a static mode of that size, else the dynamic slot the guest is not in), with its EDID, and flag a connect change */
static uint32_t resize_tick(struct umdisp_dev *d, uint32_t W, uint32_t H)
{
	struct umdisp_shm *s = d->shm;
	if (d->rs_slot && s->cur_mode == d->rs_slot - 1) {
		fprintf(stderr, "umdisplay: resize: the guest took mode %u (%ux%u) %llu ms after the offer\n", d->rs_slot - 1,
		        s->modes[d->rs_slot - 1].width, s->modes[d->rs_slot - 1].height,
		        (unsigned long long)((now_ns() - d->rs_offer_ns) / 1000000));
		d->rs_slot = 0;
		d->rs_taken++;
	}
	uint32_t w, h;
	if (!umdisp_vnc_resize_poll(d->vnc, W, H, &w, &h))
		return 0;
	if (w > s->max_width || h > s->max_height || (uint64_t)w * 4 * h > s->fb_size)
		return 0;                 /* umdisp_vnc_resize_poll clamps; the answer times out */
	uint32_t idx = UMDISP_MAX_MODES;
	for (uint32_t i = 0; i < s->nmodes; i++)  /* a static mode or a dynamic slot of that size: no size is listed twice */
		if (s->modes[i].width == w && s->modes[i].height == h)
			idx = i;
	if (idx == UMDISP_MAX_MODES) {
		idx = s->cur_mode == d->rs_nstatic ? d->rs_nstatic + 1 : d->rs_nstatic;
		s->modes[idx].width = w;
		s->modes[idx].height = h;
		s->modes[idx].refresh_mhz = d->cfg.refresh_mhz;   /* a viewer size runs at the display's refresh */
		if (s->nmodes < idx + 1)
			s->nmodes = idx + 1;
	}
	for (uint32_t i = 0; i < s->nmodes; i++)
		s->modes[i].flags &= ~UMDISP_MODE_PREFERRED;
	s->modes[idx].flags |= UMDISP_MODE_PREFERRED;
	if (!d->cfg.width_mm)        /* keep ~110 dpi */
		s->width_mm = w * 254 / 1100;
	if (!d->cfg.height_mm)
		s->height_mm = h * 254 / 1100;
	s->edid_size = (uint32_t)umdisp_edid_build(s->edid, s->modes, s->nmodes, idx, s->width_mm, s->height_mm, "xnu-um");
	d->rs_slot = idx + 1;
	d->rs_offer_ns = now_ns();
	d->rs_offers++;
	fprintf(stderr, "umdisplay: resize: the viewer asked for %ux%u: modes[%u] is preferred now (%u modes), hotplug\n",
	        w, h, idx, s->nmodes);
	return UMDISP_IRQ_HOTPLUG;
}

/* the share viewer's ACKs and input; a viewer that came or went (d->lock held) */
static void share_poll(struct umdisp_dev *d)
{
	if (!d->share)
		return;
	int live = umdisp_share_poll(d->share, on_ack, d);
	const uint64_t nin = umdisp_share_inputs(d->share);
	if (d->cfg.look_ms && nin != d->look_inputs) {   /* lookms: input came, the answer is looked for */
		const uint64_t t = now_ns();
		if (d->look_until <= t)
			d->look_next = t + (uint64_t)d->cfg.look_ms * 1000000ull;
		d->look_until = t + LOOK_FOR_NS;
	}
	d->look_inputs = nin;
	if (live && !d->share_live && d->tile_dirty) {
		memset(d->tile_dirty, DIRTY_ALL, (size_t)d->ntx * d->nty);   /* new viewer: full first frame */
		d->cur_key_share = 0;
		d->share_seg_gen = 0;                                        /* and the segment list again */
	}
	if (live != d->share_live)
		d->pic_share_acked = d->share_seq;   /* a viewer that left holds nothing (no FRAME sent so far), a new one
		                                        nothing yet: a buffer and a frame sent before are free */
	if (d->cfg.lat && d->share_live && !live && d->lat_n) {   /* lat=1: the viewer's samples are all in */
		lat_report(d, "viewer gone");
		perf_log(d, "lat");
	}
	d->share_live = live;
}

static uint32_t fd_viewer_set(struct umdisp_dev *d);
static void fd_vblank(struct umdisp_dev *d, int pre, int sent);

void umdisp_tick(struct umdisp_dev *d)
{
	struct umdisp_shm *s = d->shm;
	uint32_t irq = 0;
	pthread_mutex_lock(&d->lock);

	/* mode change */
	uint32_t mg = __atomic_load_n(&s->mode_gen, __ATOMIC_ACQUIRE);
	if (s->irq_mask)
		boot_event(d, EV_IRQ, "guest driver enabled interrupts (UMFramebuffer up)");
	if (mg != s->mode_done_gen) {
		boot_event(d, EV_MODE, "first mode set");
		uint32_t m = s->cur_mode < s->nmodes ? s->cur_mode : 0;
		s->cur_mode = m;
		__atomic_store_n(&s->mode_done_gen, mg, __ATOMIC_RELEASE);
		/* no UMDISP_IRQ_HOTPLUG: the guest asked for this mode, modes[]/connected did not change.
		 * Flagging it makes IOFramebuffer see a replug per mode set, and WindowServer then loops.
		 * The plane req_gen bump that comes with every mode switch already raises UMDISP_IRQ_FLIP. */
	}
	uint32_t W = s->modes[s->cur_mode < s->nmodes ? s->cur_mode : 0].width;
	uint32_t H = s->modes[s->cur_mode < s->nmodes ? s->cur_mode : 0].height;
	share_poll(d);   /* before pic_tick, so an ACK that came in frees the held buffer on this tick */
	if (d->pic) {   /* the device's picture sets the size, so the pointer's range and the viewers' size follow it */
		pic_tick(d, now_ns());
		W = d->pic_w;
		H = d->pic_h;
	}
	if (W != d->fw || H != d->fh) {
		free(d->frame);
		d->frame = NULL;            /* reallocated by compose() only if composing is needed */
		d->view = NULL;
		d->fw = W; d->fh = H;
		umin_set_abs_range(d->input, W, H);
		umdisp_uhp_size(d->uhp, W, H);
	}

	/* latch planes */
	uint64_t vb = s->vblank_count + 1;
	for (int i = 0; i < UMDISP_NPLANES; i++) {
		struct umdisp_plane *p = &s->planes[i];
		uint32_t rg = __atomic_load_n(&p->req_gen, __ATOMIC_ACQUIRE);
		if (rg != p->done_gen) {
			boot_event(d, i == UMDISP_PLANE_PRIMARY ? EV_FLIP : EV_CURSOR,
			           i == UMDISP_PLANE_PRIMARY ? "first primary plane update" : "first cursor plane update");
			p->latched_vblank = vb;
			__atomic_store_n(&p->done_gen, rg, __ATOMIC_RELEASE);
			irq |= UMDISP_IRQ_FLIP;
		}
	}

	/* emit: pixel work only for a consumer (SDL window, a PNG change check that is due, a share viewer) */
	int png_due = d->cfg.png_dir && d->frames_written < d->cfg.png_max;
	const int uhp = umdisp_uhp_connected(d->uhp);
	uint64_t t_latch = now_ns();
	if (png_due && d->cfg.vsync_thread) {
		png_due = t_latch >= d->next_png_ns;
		if (png_due)
			d->next_png_ns = t_latch + (uint64_t)d->cfg.png_interval_ms * 1000000ull;
	}
	if (d->pic) {   /* the device copies frames only while a viewer is there */
		uint32_t look = d->share_live || umdisp_vnc_connected(d->vnc) || uhp || png_due || d->cfg.damage_stat ||
		                (d->cfg.png_dir && d->frames_written < d->cfg.png_max);
		if (__atomic_load_n(&d->pic->looking, __ATOMIC_RELAXED) != look) {
			__atomic_store_n(&d->pic->looking, look, __ATOMIC_RELEASE);
			d->frm_wake = 1;          /* the device waits on fd 7, not on a timer */
			frm_wake_dev(d);
		}
	}
	if (d->rs_on)
		irq |= resize_tick(d, W, H);
	irq |= fd_viewer_set(d);
	if (d->vnc)   /* rate-capped: changes in between coalesce in the tiles, the guest's frames are never waited on */
		d->vnc_ready = umdisp_vnc_ready(d->vnc, W, H, &d->vnc_full, &d->vnc_cpseudo) &&
		               (t_latch >= d->vnc_next_ns || d->vnc_full);
	if (d->vnc && s->clip.size)
		clip_tick(d);
	d->perf.vblanks++;
	const uint64_t pict0 = d->perf.share_pictures;   /* frames with damage: a cursor-only one is no late write */
	fd_vblank(d, 1, 0);
	if ((d->sdl || png_due || d->share_live || d->vnc_ready || uhp || d->cfg.damage_stat) &&
	    (d->pic ? pic_have(d) : !s->blank))
		emit_frame(d, W, H, png_due, t_latch);
	fd_vblank(d, 0, d->perf.share_pictures != pict0);
	if (d->look_pend) {   /* lookms: the change a look saw went out with this vblank, as without looks */
		d->look_pend = 0;
		d->look_until = 0;
	}
	if (d->cfg.perf_log_ms && t_latch >= d->next_perf_ns) {
		if (d->next_perf_ns)
			perf_log(d, "periodic");
		d->next_perf_ns = t_latch + (uint64_t)d->cfg.perf_log_ms * 1000000ull;
	}
	if (d->cfg.lat && t_latch >= d->lat_next_ns) {
		if (d->lat_next_ns && d->lat_n != d->lat_logged) {   /* with the display's own costs beside it */
			lat_report(d, "so far");
			perf_log(d, "lat");
		}
		d->lat_next_ns = t_latch + LAT_LOG_NS;
	}

	s->vblank_ns = now_ns();
	__atomic_store_n(&s->vblank_count, vb, __ATOMIC_RELEASE);
	irq |= UMDISP_IRQ_VSYNC;
	uint32_t want = irq & __atomic_load_n(&s->irq_mask, __ATOMIC_ACQUIRE);
	__atomic_fetch_or(&s->irq_status, irq, __ATOMIC_ACQ_REL);
	if (want && d->env.raise_irq) {
		d->perf.irqs_raised++;
		d->perf.vsync_irqs += (want & UMDISP_IRQ_VSYNC) != 0;
	}
	if (d->cfg.vsync_thread)
		d->perf.vsync_thread_cpu_ns = thread_cpu_ns();   /* umdisp_tick runs on the vsync thread */
	pthread_mutex_unlock(&d->lock);
	if (want && d->env.raise_irq)
		d->env.raise_irq(d->env.ctx);
}

/*
 * Between two vblanks (the vsync thread): the share viewer's messages and the device's wake are taken as they come,
 * not at the next vblank. Input reaches the guest at once; a buffer the device published (picture.h "wake") or a new
 * source is taken and sent to the share viewer and the SDL window at once. The vblank itself (the guest's interrupt,
 * plane latching, VNC, PNG) keeps its grid.
 */
static void wake_now(struct umdisp_dev *d)
{
	pthread_mutex_lock(&d->lock);
	share_poll(d);
	if (d->pic) {
		uint64_t t = now_ns();
		pic_tick(d, t);
		/* a buffer taken is news only when a buffer is the picture: the scanout in the memory BAR is read at the
		   vblank (vbphase places it) or by a look, never because the viewer or the device sent something */
		const int taken = d->pic_dirty && d->pic_src.src != UMPIC_SRC_REGION;
		if ((taken || d->pic_src_new) && pic_have(d) && d->pic_w == d->fw && d->pic_h == d->fh &&
		    (d->share_live || d->sdl || umdisp_uhp_connected(d->uhp))) {
			const int vr = d->vnc_ready;
			d->vnc_ready = 0;               /* VNC keeps its own rate */
			emit_frame(d, d->fw, d->fh, 0, t);
			d->vnc_ready = vr;
		}
	}
	pthread_mutex_unlock(&d->lock);
}

/*
 * lookms (cfg.look_ms): one look at the guest's scanout between two vblanks, after a viewer's input. The guest's
 * software compositor writes the scanout in place with no signal, so a look can find a frame half drawn, as the
 * vblank's own scan can. A change a look finds is therefore not sent at once: it is sent when the next look finds
 * nothing new (the drawing has stopped), or at the vblank as without looks. Looking ends when that answer is sent,
 * when LOOK_FOR_NS passed without one, or when the picture is not the scanout.
 */
static void look_now(struct umdisp_dev *d)
{
	pthread_mutex_lock(&d->lock);
	const uint64_t c0 = thread_cpu_ns();
	uint32_t w = 0, h = 0, st = 0, fmt = 0;
	const int region = d->pic && d->pic_src.src == UMPIC_SRC_REGION;
	const uint8_t *px = region && d->share_live ? pic_pixels(d, &w, &h, &st, &fmt) : NULL;
	const uint64_t key = px ? ((uint64_t)w << 48 ^ (uint64_t)h << 32 ^ (uint64_t)st << 8 ^ fmt ^ d->pic_src.off ^
	                           1ull << 63) : 0;
	int r = -1;
	if (px && d->tile_dirty && d->tiles_valid && key == d->src_key && d->pic_w == d->fw && d->pic_h == d->fh)
		r = tiles_scan(d, px, w, h, st, 0, d->nty) != 0;
	d->perf.look_scans++;
	if (r < 0) {
		d->look_until = 0;
	} else if (r) {
		d->look_pend = 1;
	} else if (!d->look_pend) {
		d->lat_prev_scan = now_ns();             /* lat=1: nothing new at this look either */
	} else {                   /* settled: sent now, with the hashes as they are */
		const int vr = d->vnc_ready;
		d->vnc_ready = 0;                        /* VNC keeps its own rate */
		d->look_scanned = 1;
		emit_frame(d, d->fw, d->fh, 0, now_ns());
		d->look_scanned = 0;
		d->vnc_ready = vr;
		d->look_pend = 0;
		d->look_until = 0;
		d->perf.look_sent++;
	}
	d->perf.look_cpu_ns += thread_cpu_ns() - c0;
	pthread_mutex_unlock(&d->lock);
}

/*
 * Frame done (dev_display.h 1.4): the guest says a frame is completely drawn in the picture it writes in place (the
 * primary plane, or a device's scanout). The vsync thread looks once at once, as the vblank would, and sends what
 * changed to the share viewer and the SDL window, and to VNC when VNC's own rate lets it. Nothing else of the vblank
 * (the guest's interrupt, plane latching, PNG) moves. A ring while nobody looks, or while the picture comes in
 * frames or buffers, is only counted.
 */
static int fd_scanout(const struct umdisp_dev *d)
{
	return d->pic ? d->pic_src.src == UMPIC_SRC_REGION && pic_have(d) && d->pic_w == d->fw && d->pic_h == d->fh :
	                !d->shm->blank;
}

/* the vsync thread, a ring waiting and its gap over */
static void fd_look(struct umdisp_dev *d)
{
	pthread_mutex_lock(&d->lock);
	const uint64_t rang = d->fd_ring_ns, c0 = thread_cpu_ns(), t = now_ns();
	d->fd_ring_ns = 0;
	d->perf.fd_looks++;
	if (rang && d->fd_viewer && d->fw && d->fh && fd_scanout(d)) {
		const uint64_t sent0 = d->perf.share_frames, pict0 = d->perf.share_pictures;
		const int vr = d->vnc_ready;
		d->vnc_ready = d->vnc && umdisp_vnc_ready(d->vnc, d->fw, d->fh, &d->vnc_full, &d->vnc_cpseudo) &&
		               (t >= d->vnc_next_ns || d->vnc_full);
		d->perf.fd_vnc += d->vnc_ready != 0;
		d->clean_scans = 0;                      /* the guest drew: a whole scan, not the idle backoff's band */
		emit_frame(d, d->fw, d->fh, 0, t);
		d->vnc_ready = vr;
		if (d->perf.share_pictures == pict0) {
			d->perf.fd_cursor += d->perf.share_frames != sent0;   /* the cursor only: not the guest's frame */
		} else {
			const uint64_t l = now_ns() - rang;
			d->fd_look_sent = 1;
			d->perf.fd_sent++;
			d->perf.fd_sum_ns += l;
			d->perf.fd_max_ns = l > d->perf.fd_max_ns ? l : d->perf.fd_max_ns;
		}
	}
	d->perf.fd_cpu_ns += thread_cpu_ns() - c0;
	d->fd_next = now_ns() + UMDISP_FRAMEDONE_GAP_MS * 1000000ull;   /* from the look's end */
	pthread_mutex_unlock(&d->lock);
}

/* the guest's ring, on the guest's thread (in fast mode in a guest process): 1 added to the eventfd, nothing else.
   A full count is a wake already; a failed write leaves the ring to the vblank. No vsync thread (no eventfd): the
   driver's own doorbells and the vblank do it all */
static void fd_ring(const struct umdisp_dev *d)
{
	const int efd = __atomic_load_n(&d->fd_efd, __ATOMIC_ACQUIRE);
	const uint64_t one = 1;
	if (efd >= 0) {
		const ssize_t w = write(efd, &one, sizeof(one));
		(void)w;
	}
}

/* d->lock held, the vsync thread: the rings in the eventfd since the last read, counted. With somebody looking, the
   first one waits for its look, at t (when the host saw it); else they are only counted */
static void fd_take(struct umdisp_dev *d, uint64_t t)
{
	uint64_t v = 0;
	const int efd = __atomic_load_n(&d->fd_efd, __ATOMIC_ACQUIRE);   /* -1 once the display closes */
	if (efd < 0 || read(efd, &v, sizeof(v)) != (ssize_t)sizeof(v) || !v)
		return;
	if (!d->fd_viewer) {
		d->perf.fd_ignored += v;
		return;
	}
	d->perf.fd_rings += v;
	if (!d->fd_ring_ns)
		d->fd_ring_ns = t;
}

/* the vblank, d->lock held, before it reads the picture (pre) and after (sent: it sent a frame with damage; one of
   the cursor only does not count). Every ring read before the picture is answered by the vblank; one after it is
   read next time. After a look that sent damage, a vblank that finds more damage means the ring came before the
   frame was complete, or the next frame was already drawn */
static void fd_vblank(struct umdisp_dev *d, int pre, int sent)
{
	if (pre) {
		fd_take(d, now_ns());
		d->fd_ring_ns = 0;
		return;
	}
	if (d->fd_look_sent && sent)
		d->perf.fd_more++;
	d->fd_look_sent = 0;
}

/* the vblank, d->lock held: UMDISP_HOST_VIEWER follows whether somebody looks at a picture the guest writes in
   place. Rings are judged by our copy when they are read, so one the bit allowed just before it was cleared is
   only counted, and the vblank shows its frame. A change raises UMDISP_IRQ_FLAGS (returned, for this vblank's
   interrupt) */
static uint32_t fd_viewer_set(struct umdisp_dev *d)
{
	const int inplace = d->pic ? d->pic_src.src == UMPIC_SRC_REGION : 1;
	const int on = inplace && (d->share_live || d->sdl || umdisp_vnc_connected(d->vnc) || umdisp_uhp_connected(d->uhp));
	if (on == d->fd_viewer)
		return 0;
	d->fd_viewer = on;
	if (on)
		__atomic_fetch_or(&d->shm->host_flags, UMDISP_HOST_VIEWER, __ATOMIC_RELEASE);
	else
		__atomic_fetch_and(&d->shm->host_flags, ~UMDISP_HOST_VIEWER, __ATOMIC_RELEASE);
	d->perf.fd_flips++;
	return UMDISP_IRQ_FLAGS;
}

/* vbphase: the guest's vblanks as the device published them (picture.h ref_*), when it is not writing them. A
   period outside 240..10 Hz, or a time more than a period ahead or 10 minutes back, is not used: the device's
   values only place the host's own vblank, nothing else. 1 when usable */
#define REF_MIN_NS 4166666ull
#define REF_MAX_NS 100000000ull
static int pic_ref_take(struct umdisp_dev *d, uint64_t now)
{
	const struct umpic_hdr *h = d->pic;
	const uint32_t s1 = __atomic_load_n(&h->ref_seq, __ATOMIC_ACQUIRE);
	if (!(s1 & 1u) && s1 != d->ref_seq) {
		const uint32_t on = __atomic_load_n(&h->ref_on, __ATOMIC_RELAXED);
		const uint64_t t = __atomic_load_n(&h->ref_time_ns, __ATOMIC_RELAXED);
		const uint64_t p = __atomic_load_n(&h->ref_period_ns, __ATOMIC_RELAXED);
		__atomic_thread_fence(__ATOMIC_ACQUIRE);
		if (__atomic_load_n(&h->ref_seq, __ATOMIC_RELAXED) == s1) {
			d->ref_seq = s1;
			const int ok = on == 1 && p >= REF_MIN_NS && p <= REF_MAX_NS && t && t <= now + p &&
			               (t > now || now - t <= 600000000000ull);
			d->ref_time = ok ? t : 0;
			d->ref_period = ok ? p : 0;
		}
	}
	return d->ref_period != 0;
}

/* vbphase: the host's next vblank, MS after one of the guest's and at least half a period after prev */
static uint64_t ref_next(const struct umdisp_dev *d, uint64_t prev)
{
	const uint64_t P = d->ref_period, lo = prev + P / 2;
	const uint64_t base = d->ref_time + (uint64_t)d->cfg.vb_phase_ms * 1000000ull % P;
	return base >= lo ? base - (base - lo) / P * P : base + (lo - base + P - 1) / P * P;
}

static void *vsync_main(void *arg)
{
	struct umdisp_dev *d = arg;
	pthread_setname_np(pthread_self(), "umdisp-vsync");
	uint64_t next = now_ns(), wake_ok = 0;
	const uint64_t gap = (uint64_t)UMPIC_WAKE_GAP_MS * 1000000ull;   /* at most one wake this often */
	while (!atomic_load(&d->stop)) {
		uint32_t m = d->shm->cur_mode < d->shm->nmodes ? d->shm->cur_mode : 0;
		uint32_t mhz = d->shm->modes[m].refresh_mhz ? d->shm->modes[m].refresh_mhz : 60000;
		uint64_t period = 1000000000000ull / mhz;
		if (d->cfg.vb_phase_ms && d->pic && pic_ref_take(d, now_ns())) {
			next = ref_next(d, next);           /* vbphase: MS after the guest's vblank, at its rate */
			period = d->ref_period;
			pthread_mutex_lock(&d->lock);
			d->perf.ref_ticks++;
			d->perf.ref_period_ns = d->ref_period;
			pthread_mutex_unlock(&d->lock);
		} else {
			next += period;
		}
		for (;;) {
			uint64_t t = now_ns();
			if (next <= t) {
				/* IOFramebuffer takes one vblank's time every few seconds and WindowServer counts on
				   from it with the mode's period, so a late wakeup must not move the grid. Late: next
				   stays on the grid; half a period late or more, the vblanks missed are left out. No
				   burst, never less than half a period between two */
				next += (t - next + period / 2) / period * period;
				break;
			}
			const int looking = d->cfg.look_ms && d->look_until > t;   /* lookms: after input, between vblanks */
			if (looking && t >= d->look_next) {
				look_now(d);
				d->look_next = now_ns() + (uint64_t)d->cfg.look_ms * 1000000ull;
				continue;
			}
			struct pollfd pf[3];
			nfds_t n = 0;
			uint64_t until = looking && d->look_next < next ? d->look_next : next;
			/* one load for the poll and the match: umdisp_destroy swaps the eventfd to -1 (closed after the join) */
			const int efd = __atomic_load_n(&d->fd_efd, __ATOMIC_ACQUIRE);
			if (d->fd_ring_ns) {            /* frame done: a ring waits for its look; more only add to the count */
				if (t >= d->fd_next) {
					fd_look(d);
					continue;
				}
				until = d->fd_next < until ? d->fd_next : until;
			} else if (efd >= 0) {
				pf[n++] = (struct pollfd){ .fd = efd, .events = POLLIN };
			}
			if (t >= wake_ok) {
				pthread_mutex_lock(&d->lock);
				const int sfd = umdisp_share_fd(d->share);
				pthread_mutex_unlock(&d->lock);
				if (sfd >= 0)
					pf[n++] = (struct pollfd){ .fd = sfd, .events = POLLIN };
				if (d->pic_efd >= 0)
					pf[n++] = (struct pollfd){ .fd = d->pic_efd, .events = POLLIN };
			} else if (wake_ok < until) {
				until = wake_ok;
			}
			struct timespec ts = { (time_t)((until - t) / 1000000000ull), (long)((until - t) % 1000000000ull) };
			if (!n) {
				nanosleep(&ts, NULL);
				continue;
			}
			if (ppoll(pf, n, &ts, NULL) <= 0)
				continue;
			int other = 0;
			for (nfds_t i = 0; i < n; i++) {
				if (efd >= 0 && pf[i].fd == efd && pf[i].revents) {   /* frame done: the guest's rings */
					pthread_mutex_lock(&d->lock);
					fd_take(d, now_ns());
					pthread_mutex_unlock(&d->lock);
					continue;
				}
				other |= pf[i].revents != 0;
				if (pf[i].fd == d->pic_efd && pf[i].revents) {
					/* never a blocking read: O_NONBLOCK belongs to the open file, which the device shares and can
					   change, and the device can read the count itself between the ppoll and here */
					uint64_t v;
					struct iovec iv = { &v, sizeof(v) };
					if (preadv2(d->pic_efd, &iv, 1, -1, RWF_NOWAIT) < 0 && errno != EAGAIN)
						d->pic_efd = -1;    /* not a working eventfd: the vblank alone from now on */
					d->pic_wakes++;
				}
			}
			if (!other)
				continue;                   /* only a ring: its look comes at the top of the loop */
			wake_now(d);
			wake_ok = now_ns() + (d->cfg.frames ? FRM_WAKE_GAP_NS : gap);   /* frames: a frame waits for no gap */
		}
		umdisp_tick(d);
	}
	return NULL;
}

int umdisp_create(const struct umdev_env *env, const struct umdisp_config *cfg_in, struct umdisp_dev **out)
{
	struct umdisp_config c = *cfg_in;
	normalize(&c);
	if (!env->shm || env->shm_size < umdisp_shm_size(&c))
		return -EINVAL;
	struct umdisp_dev *d = calloc(1, sizeof(*d));
	if (!d)
		return -ENOMEM;
	d->env = *env;
	d->t0_ns = now_ns();
	d->cfg = c;
	d->input = c.input;
	d->shm = env->shm;
	pthread_mutex_init(&d->lock, NULL);
	pthread_mutex_init(&d->lat_lock, NULL);

	uint32_t mw, mh;
	uint64_t fb;
	geometry(&c, &mw, &mh, &fb);
	struct umdisp_shm *s = d->shm;
	memset(s, 0, sizeof(*s));
	s->magic = UMDISP_MAGIC;
	s->version = UMDISP_VERSION;
	s->header_size = sizeof(*s);
	d->pic_efd = -1;
	d->frm_hefd = -1;
	d->fd_efd = -1;
	if (c.pic_map && ((struct umpic_hdr *)c.pic_map)->magic == UMPIC_MAGIC &&
	    ((struct umpic_hdr *)c.pic_map)->size == UMPIC_SIZE && c.pic_fd >= 0) {
		d->pic = c.pic_map;
		d->pic_cur = UMPIC_NONE;
		c.resize = 0;            /* the device's frames keep their size */
		d->cfg.resize = 0;
		d->pic_efd = c.pic_efd > 2 ? c.pic_efd : -1;
		d->frm_hefd = c.pic_hefd > 2 ? c.pic_hefd : -1;
		d->frm_done_n = __atomic_load_n(&d->pic->done_head, __ATOMIC_RELAXED);   /* only a count: goes on from it */
		d->frm_n = __atomic_load_n(&d->pic->frm_head, __ATOMIC_ACQUIRE);          /* entries before us: not ours */
		if (c.frames) {                  /* the device may name frames from now on; one that waits learns it by fd 7 */
			__atomic_store_n(&d->pic->frames_on, 1u, __ATOMIC_RELEASE);
			d->frm_wake = 1;
			frm_wake_dev(d);
		}
		if (c.pic_bar_fd > 2 && c.pic_bar_len) {   /* our own read-only mapping: it outlives the slot's */
			void *b = mmap(NULL, c.pic_bar_len, PROT_READ, MAP_SHARED, c.pic_bar_fd, (off_t)c.pic_bar_off);
			if (b != MAP_FAILED) {
				d->pic_bar = b;
				d->pic_bar_len = c.pic_bar_len;
				d->pic_bar_off = c.pic_bar_off;
			} else {
				fprintf(stderr, "umdisplay: pic: the memory BAR could not be mapped (%s): a scanout there is not "
				        "shown\n", strerror(errno));
			}
		}
		d->pic_share_fd = d->pic_bar ? 1 : 0;
	} else if (c.pic_map) {
		fprintf(stderr, "umdisplay: pic: the picture memory's header is not valid; showing the guest framebuffer\n");
	}
	/* pic: the guest is told no display is connected here, so the device's display is its only one */
	s->connected = d->pic ? 0 : 1;
	s->nmodes = c.nmodes;
	memcpy(s->modes, c.modes, sizeof(s->modes));
	s->max_width = mw;
	s->max_height = mh;
	s->max_stride = mw * 4;
	uint32_t pref = 0;
	for (uint32_t i = 0; i < c.nmodes; i++)
		if (c.modes[i].flags & UMDISP_MODE_PREFERRED)
			pref = i;
	s->cur_mode = pref;
	/* ~110 dpi unless configured: 25.4 mm per inch */
	s->width_mm = c.width_mm ? c.width_mm : (uint32_t)(c.modes[pref].width * 254 / 1100);
	s->height_mm = c.height_mm ? c.height_mm : (uint32_t)(c.modes[pref].height * 254 / 1100);
	s->fb_offset = UMDISP_ALIGN;
	s->fb_size = (uint32_t)fb;
	s->fb_count = c.fb_count;
	s->cursor_offset = (uint32_t)(s->fb_offset + fb * c.fb_count);
	s->cursor_size = UMDISP_CURSOR_MAX * UMDISP_CURSOR_MAX * 4;
	s->sg_offset = (uint32_t)(s->cursor_offset + ALIGN_UP(s->cursor_size, UMDISP_ALIGN));
	s->sg_max = UMDISP_ALIGN / sizeof(struct umdisp_seg);
	if (c.vnc_path && !c.no_clip) {
		s->clip.offset = s->sg_offset + UMDISP_ALIGN;
		s->clip.size = UMDISP_CLIP_MAX;
	}
	snprintf(s->name, sizeof(s->name), "xnu-um display");
	s->edid_size = (uint32_t)umdisp_edid_build(s->edid, s->modes, s->nmodes, pref, s->width_mm, s->height_mm, "xnu-um");
	/* primary plane defaults to fb 0 at the preferred mode: a dumb framebuffer works with no setup */
	struct umdisp_plane *p = &s->planes[0];
	p->enable = 1;
	p->format = UMDISP_FMT_XRGB8888;
	p->width = c.modes[pref].width;
	p->height = c.modes[pref].height;
	p->stride = c.modes[pref].width * 4;
	p->src_kind = UMDISP_SRC_FB;
	p->src = 0;
	d->pic_w = c.modes[pref].width;   /* the display's size until the device's first frame */
	d->pic_h = c.modes[pref].height;
	if (d->pic)
		fprintf(stderr, "umdisplay: pic: the picture is the device's (%ux%u until its first frame): its scanout %s, "
		        "its presented frames from the picture memory, woken by %s; the guest framebuffer is reported "
		        "disconnected\n", d->pic_w, d->pic_h, d->pic_bar ? "read in place in its memory BAR" : "not shown",
		        d->pic_efd >= 0 ? "its eventfd" : "nothing (vblank only)");

	if (c.sink == UMDISP_SINK_SDL) {
		d->sdl = umdisp_sdl_open(c.modes[pref].width, c.modes[pref].height, c.input);
		if (!d->sdl)
			fprintf(stderr, "umdisplay: SDL2 unavailable, using headless sink\n");
	}
	if (env->ram_fd >= 0 && env->pa_to_hva && env->ram_size)
		d->ram_hva = env->pa_to_hva(env->ctx, env->ram_phys_base, env->ram_size);
	/* The runtime zeroes device windows (memset), which makes every framebuffer page resident although nothing has
	   drawn yet. Give them back: a punched memfd range reads as zeros and is only allocated where the guest draws. */
	if (!c.no_punch && env->ram_fd >= 0 && env->shm_pa >= env->ram_phys_base) {
		uint64_t off = env->shm_pa - env->ram_phys_base + s->fb_offset, len = (uint64_t)s->fb_size * s->fb_count;
		if (um_fpunch(env->ram_fd, off, len) == 0)
			d->punched = len;
		/* the clipboard buffers too: pages only where text was written */
		off = env->shm_pa - env->ram_phys_base + s->clip.offset;
		len = 2ull * s->clip.size;
		if (len && um_fpunch(env->ram_fd, off, len) == 0)
			d->punched += len;
	}
	/* the runtime tracks user-task writes to all framebuffers (every task that maps them from now on) */
	d->trk_on = env->dirty_pages && !env->track_pages;
	if (env->dirty_pages && env->track_pages && env->shm_pa) {
		uint64_t pa = env->shm_pa + s->fb_offset, len = (uint64_t)s->fb_size * s->fb_count;
		int r = env->track_pages(env->ctx, pa, len);
		d->trk_on = r == 0;
		fprintf(stderr, "umdisplay: damage: %s\n", r == 0 ? "exact write tracking of the framebuffers by the runtime"
		        ", hash scan of written tile rows only" : "runtime write tracking refused, hash scan");
	}
	if (c.share_path) {
		/* pic: the viewer gets the memory BAR's memfd (the scanout in place; all of the device's region, guest
		   surfaces included) and the picture memfd (buffers, cursor), both read-only (the header's host fields are
		   the host's alone); with no memory BAR the picture memfd alone */
		int r = d->pic && d->pic_bar ? umdisp_share_open(c.share_path, 0, c.pic_bar_fd, c.pic_bar_off + c.pic_bar_len,
		                                                 0, 0, s, c.pic_fd, UMPIC_SIZE, &d->share) :
		        d->pic ? umdisp_share_open(c.share_path, 0, c.pic_fd, UMPIC_SIZE, 0, 0, s, -1, 0, &d->share) :
		        d->ram_hva ? umdisp_share_open(c.share_path, c.share_rw, env->ram_fd, env->ram_size,
		                                       env->shm_pa - env->ram_phys_base, env->shm_size, s, -1, 0, &d->share) :
		        -ENODEV;
		if (r < 0)
			fprintf(stderr, "umdisplay: share %s: %s (live viewer off)\n", c.share_path, strerror(-r));
		else
			fprintf(stderr, "umdisplay: share: local socket %s (mode 0600, same uid only)\n", c.share_path);
		if (d->share && c.input)
			umdisp_share_set_input(d->share, c.input);
	}
	if (c.vnc_path) {
		int r = umdisp_vnc_open(c.vnc_path, &d->vnc);
		if (r < 0)
			fprintf(stderr, "umdisplay: vnc %s: %s (viewer off)\n", c.vnc_path, strerror(-r));
		else
			fprintf(stderr, "umdisplay: vnc: RFB 3.8 on local unix socket %s (mode 0600 in a 0700 dir, same uid "
			        "only; no TCP)\n", c.vnc_path);
		if (d->vnc && c.input)
			umdisp_vnc_set_input(d->vnc, c.input);
		if (d->vnc && s->clip.size)
			umdisp_vnc_clip_enable(d->vnc);
		else
			s->clip.size = 0;      /* no viewer, no clipboard (the guest sees size 0) */
		d->rs_on = d->vnc && resize_on(&c);
		d->rs_nstatic = c.nmodes;
		if (d->rs_on) {
			umdisp_vnc_resize_enable(d->vnc, s->max_width, s->max_height, c.resize_wait_ms);
			s->host_flags |= UMDISP_HOST_RESIZE;   /* 1.3: the guest driver publishes the preferred mode */
			fprintf(stderr, "umdisplay: resize: the viewer may set the mode, up to %ux%u\n", s->max_width,
			        s->max_height);
		}
	}
	if (c.uhp_path) {
		int r = umdisp_uhp_open(c.uhp_path, &d->uhp);
		if (r < 0)
			fprintf(stderr, "umdisplay: uhp %s: %s (host off)\n", c.uhp_path, strerror(-r));
		else
			fprintf(stderr, "umdisplay: uhp: v1-draft rev 4 on local unix socket %s (mode 0600 in a 0700 dir, same uid "
			        "only; no TCP)\n", c.uhp_path);
		umdisp_uhp_set_input(d->uhp, c.input);
	}
	if (c.perf_log_ms)
		perf_log(d, "at create");
	if (c.lat) {
		lat_set_input(d, c.input);
		umdisp_share_set_lat(d->share, 1);
		if (pthread_create(&d->lat_thr, NULL, lat_main, d) == 0)
			d->lat_running = 1;
		fprintf(stderr, "umdisplay: lat=1: input -> shown is split into its steps (\"lat\" lines every %llu s and "
		        "at the end)%s\n", LAT_LOG_NS / 1000000000ull, d->share ? "" : "; no share viewer: nothing to split");
	}
	if (c.vsync_thread) {
		d->fd_efd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);   /* frame done: the guest's rings wake the thread */
		if (pthread_create(&d->thread, NULL, vsync_main, d) != 0) {
			umdisp_destroy(d);
			return -EAGAIN;
		}
		d->thread_running = 1;
	}
	*out = d;
	return 0;
}

void umdisp_notify(struct umdisp_dev *d, uint32_t queue)
{
	if (queue == UMDISP_QUEUE_FRAMEDONE) {   /* the guest's thread: no lock taken here */
		fd_ring(d);
		return;
	}
	if (!d->thread_running)
		umdisp_tick(d);   /* no vsync thread: latch immediately */
}

const uint32_t *umdisp_last_frame(struct umdisp_dev *d, uint32_t *w, uint32_t *h)
{
	pthread_mutex_lock(&d->lock);
	const uint32_t *f = d->fw && d->fh && !d->shm->blank ? compose(d, d->fw, d->fh) : NULL;
	*w = d->fw;
	*h = d->fh;
	pthread_mutex_unlock(&d->lock);
	return f;
}

void umdisp_stats(struct umdisp_dev *d, uint64_t *composed, uint64_t *zerocopy)
{
	*composed = d->ncomposed;
	*zerocopy = d->nzerocopy;
}

void umdisp_perf_get(struct umdisp_dev *d, struct umdisp_perf *p)
{
	pthread_mutex_lock(&d->lock);
	*p = d->perf;
	pthread_mutex_unlock(&d->lock);
}

uint64_t umdisp_frames_written(struct umdisp_dev *d)
{
	return d->frames_written;
}

void umdisp_destroy(struct umdisp_dev *d)
{
	if (!d)
		return;
	/* frame done: later rings write nowhere (one already past this load is the same race as a doorbell on d) */
	const int fd_efd = __atomic_exchange_n(&d->fd_efd, -1, __ATOMIC_ACQ_REL);
	atomic_store(&d->stop, 1);
	if (d->thread_running)
		pthread_join(d->thread, NULL);
	if (d->lat_running)
		pthread_join(d->lat_thr, NULL);
	if (d->cfg.lat) {
		lat_report(d, "final");
		free(d->lat_done);
	}
	pthread_mutex_destroy(&d->lat_lock);
	if (d->sdl)
		umdisp_sdl_close(d->sdl);
	if (d->perf.vblanks)
		perf_log(d, "final");
	if (d->clip_to_guest || d->clip_to_client || d->clip_bad)
		fprintf(stderr, "umdisplay: clipboard: %llu texts to the guest (%llu B), %llu to the client (%llu B), %llu "
		        "retried copies, %llu bad guest lengths\n", (unsigned long long)d->clip_to_guest,
		        (unsigned long long)d->clip_to_guest_bytes, (unsigned long long)d->clip_to_client,
		        (unsigned long long)d->clip_to_client_bytes, (unsigned long long)d->clip_retries,
		        (unsigned long long)d->clip_bad);
	if (d->pic) {   /* nobody looks any more; no more frames taken, the ones held are the device's again */
		__atomic_store_n(&d->pic->looking, 0u, __ATOMIC_RELEASE);
		if (d->cfg.frames) {
			__atomic_store_n(&d->pic->frames_on, 0u, __ATOMIC_RELEASE);
			frm_reset(d);
		}
		d->frm_wake = 1;             /* the device learns both through fd 7 */
		frm_wake_dev(d);
	}
	if (d->pic)
		fprintf(stderr, "umdisplay: pic: %llu frames taken, %llu refused (bad description), %llu retries, %llu bad "
		        "cursors, %llu bad sources, %llu scanout frames read in place, %llu wakes\n",
		        (unsigned long long)d->pic_frames, (unsigned long long)d->pic_bad,
		        (unsigned long long)d->pic_retries, (unsigned long long)d->pic_cursor_bad,
		        (unsigned long long)d->pic_src_bad, (unsigned long long)d->pic_region_frames,
		        (unsigned long long)d->pic_wakes);
	if (d->pic_bar)
		munmap((void *)(uintptr_t)d->pic_bar, d->pic_bar_len);
	if (d->rs_offers)
		fprintf(stderr, "umdisplay: resize: %llu modes offered to the guest, %llu taken\n",
		        (unsigned long long)d->rs_offers, (unsigned long long)d->rs_taken);
	umdisp_share_close(d->share);
	umdisp_vnc_close(d->vnc);
	umdisp_uhp_close(d->uhp);
	free(d->tile_hash);
	free(d->tile_dirty);
	free(d->trk_rows);
	free(d->frame);
	pages_unmap(d);
	free(d->share_segs);
	if (fd_efd >= 0)
		close(fd_efd);
	pthread_mutex_destroy(&d->lock);
	free(d);
}

void umdisp_set_input(struct umdisp_dev *d, struct umin_dev *input)
{
	lat_set_input(d, input);
	pthread_mutex_lock(&d->lock);
	d->input = input;
	if (d->fw && d->fh)
		umin_set_abs_range(input, d->fw, d->fh);
	umdisp_vnc_set_input(d->vnc, input);
	umdisp_share_set_input(d->share, input);
	umdisp_uhp_set_input(d->uhp, input);
	pthread_mutex_unlock(&d->lock);
	if (d->sdl)
		umdisp_sdl_set_input(d->sdl, input);
}
