/*
 * Host display backend: vsync tick, plane latching, composition (primary + cursor), sinks
 * (headless PNG dump on content change, or SDL2 window).
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#define _GNU_SOURCE
#include "umdisplay.h"
#include "umshare.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/resource.h>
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
#define DIRTY_ALL   (DIRTY_PNG | DIRTY_SHARE | DIRTY_STAT | DIRTY_VNC)
#define LAT_RING    64u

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
	/* external (GPU present) override for the primary plane */
	uint32_t *ext;
	uint32_t ext_w, ext_h;
	uint32_t ext_gen;          /* primary req_gen when the present happened */
	int ext_valid;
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
};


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

/* the memfd and offset behind [pa, pa+len): guest RAM or the P-G8 GPU window; -1 if neither holds all of it */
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
 * Zero-copy view of a page list (DISPLAYPIPE.md section 9, the F1 prerequisite): reserve one VA run and MAP_FIXED each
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
	case UMDISP_SRC_GPU: {
		const void *px;
		if (!d->cfg.resolve_gpu || d->cfg.resolve_gpu(d->cfg.resolve_ctx, p->src, &px, w, h, stride, fmt))
			return NULL;
		return px;
	}
	default:
		return NULL;
	}
}

/*
 * The current frame as packed XRGB8888 W x H. Zero-copy when the primary plane alone is the picture: a packed
 * XRGB8888 fb (or PAGES/GPU source with a contiguous view) at (0,0) covering the mode, no cursor, no GPU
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
	const uint8_t *px = d->ext_valid ? NULL : plane_pixels(d, &s->planes[0], &tmp, &w, &h, &st, &fmt);
	if (px && !tmp && !cursor && fmt == UMDISP_FMT_XRGB8888 && w == W && h == H && st == W * 4 &&
	    s->planes[0].x == 0 && s->planes[0].y == 0) {
		d->nzerocopy++;
		scanout_path(d, 1, W, H);
		return d->view = (const uint32_t *)(const void *)px;
	}
	if (d->ext_valid && d->ext && !cursor && d->ext_w == W && d->ext_h == H) {
		d->nzerocopy++;
		scanout_path(d, 2, W, H);
		return d->view = d->ext;    /* GPU-presented image, already packed XRGB8888 */
	}
	if (!d->frame && !(d->frame = calloc((size_t)W * H, 4))) {
		free(tmp);
		return NULL;
	}
	d->ncomposed++;
	scanout_path(d, 3, W, H);
	memset(d->frame, 0, (size_t)W * H * 4);
	d->perf.copy_bytes += (uint64_t)W * H * 4 * (d->ext_valid || px ? 2 : 1) + (cursor ? (uint64_t)c->width * c->height * 4 : 0);
	if (d->ext_valid)
		blit(d->frame, W, H, (const uint8_t *)d->ext, d->ext_w, d->ext_h, d->ext_w * 4, UMDISP_FMT_XRGB8888, 0, 0, 0);
	else if (px)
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
 * Exact write tracking from the runtime (env.dirty_pages, P-G7): the written pages of the source since the last call.
 * The written byte runs name rows (and, within one row, columns); only the STRIP-row strips of the tiles they touch
 * are hashed again (P-D2; before, whole 64-row tile rows: 2.7x the written bytes in boot214), which keeps the
 * per-tile damage exact (a blinking caret is one tile, not a band of the screen) and the hashes current. The tracker
 * sees the writes of user tasks only (WindowServer); the kernel's own writes (video console) are caught by a slow
 * safety pass, one band of 1/SAFETY_DIV of the tile rows every SAFETY_MS.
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
	/* rehash only the written strips (P-D2): a run of a few rows costs those rows, not 64-row bands */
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

static uint64_t cursor_key(const struct umdisp_plane *c, int on)
{
	if (!on)
		return 1;
	return ((uint64_t)(uint32_t)(c->x - (int32_t)c->hot_x) << 40) ^ ((uint64_t)(uint32_t)(c->y - (int32_t)c->hot_y) << 20) ^
	       ((uint64_t)c->req_gen << 1) ^ ((uint64_t)c->width << 52) ^ 2;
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
static uint64_t vnc_cursor_hash(struct umdisp_dev *d, const struct umdisp_plane *c, int on)
{
	if (!on)
		return 1;
	if (c->req_gen != d->vnc_cur_gen || c->width != d->vnc_cur_w || c->height != d->vnc_cur_h || !d->vnc_cur_hash) {
		const uint32_t *img = (const uint32_t *)(const void *)((const uint8_t *)d->env.shm + d->shm->cursor_offset);
		uint64_t h = 0xcbf29ce484222325ull ^ ((uint64_t)c->width << 32 | c->height);
		for (uint32_t y = 0; y < c->height; y++)
			for (uint32_t x = 0; x < c->width; x++)
				h = (h ^ img[(size_t)y * UMDISP_CURSOR_MAX + x]) * 0x100000001b3ull;
		d->vnc_cur_hash = h > 1 ? h : 2;
		d->vnc_cur_gen = c->req_gen;
		d->vnc_cur_w = c->width;
		d->vnc_cur_h = c->height;
	}
	return d->vnc_cur_hash;
}

static void vnc_emit(struct umdisp_dev *d, const uint8_t *px, uint32_t w, uint32_t h, uint32_t st, uint32_t fmt,
                     int32_t x0, int32_t y0, uint32_t W, uint32_t H, int cursor, uint64_t ck)
{
	struct umdisp_shm *s = d->shm;
	const struct umdisp_plane *c = &s->planes[UMDISP_PLANE_CURSOR];
	int32_t cx = c->x - (int32_t)c->hot_x, cy = c->y - (int32_t)c->hot_y;
	int blend = cursor && !d->vnc_cpseudo;
	if (!d->vnc_cpseudo && ck != d->cur_key_vnc) {   /* blended cursor moved: old and new place are damage */
		if (d->vnc_cur_drawn)
			tiles_mark(d, d->vnc_cur_rect.x0 - x0, d->vnc_cur_rect.y0 - y0, d->vnc_cur_rect.x1 - x0,
			           d->vnc_cur_rect.y1 - y0, DIRTY_VNC);
		if (blend)
			tiles_mark(d, cx - x0, cy - y0, cx + (int32_t)c->width - x0, cy + (int32_t)c->height - y0, DIRTY_VNC);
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
	                      .cur = (const uint8_t *)d->env.shm + s->cursor_offset, .cursor = blend,
	                      .cx = cx, .cy = cy, .cw = c->width, .ch = c->height };
	struct umdisp_vnc_src src = { .W = W, .H = H, .row = vnc_row, .ctx = &pc, .cursor_on = cursor,
	                              .cur = (const uint32_t *)(const void *)pc.cur, .cstride = UMDISP_CURSOR_MAX,
	                              .cw = c->width, .ch = c->height, .cx = cx, .cy = cy,
	                              .cur_hash = d->vnc_cpseudo ? vnc_cursor_hash(d, c, cursor) : 1 };
	/* the cap also spaces the damage checks themselves (the tile scan is most of an attached viewer's cost when the
	   host has no write tracking): look again one interval later, update sent or not */
	int32_t ms = d->cfg.vnc_interval_ms ? d->cfg.vnc_interval_ms : 33;
	d->vnc_next_ns = ms > 0 ? now_ns() + (uint64_t)ms * 1000000ull : 0;
	if (umdisp_vnc_update(d->vnc, &src, r, n)) {
		tiles_clear(d, DIRTY_VNC);
		d->cur_key_vnc = ck;
		d->vnc_cur_drawn = blend;
		d->vnc_cur_rect = (struct umdisp_rect){ cx, cy, cx + (int32_t)c->width, cy + (int32_t)c->height };
		for (uint32_t i = 0; i < n; i++)
			d->perf.damage_px += (uint64_t)(r[i].x1 - r[i].x0) * (uint64_t)(r[i].y1 - r[i].y0);
	}
}

/* ---- share: ACK -> latency ---- */
static void on_ack(void *ctx, const struct umshare_ack *a)
{
	struct umdisp_dev *d = ctx;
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

/* P-G7 tracker counters (runtime; absent in tests) */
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
	        "encoded %llu B, damage %llu px, cpu %llu us (max %llu us) | share frames %llu busy %llu, viewer upload "
	        "%llu B/frame | latency vblank->viewer done avg %llu us max %llu us (n %llu), vblank->png written avg %llu us "
	        "(n %llu) | guest damage rects %llu\n", when,
	        (unsigned long long)p->vblanks, (unsigned long long)p->consumed, (unsigned long long)(p->copy_bytes / c),
	        (unsigned long long)(p->scan_bytes / c), (unsigned long long)(p->encode_bytes / c),
	        (unsigned long long)(p->damage_px / c), (unsigned long long)(p->cpu_ns / c / 1000),
	        (unsigned long long)(p->cpu_ns_max / 1000), (unsigned long long)p->share_frames,
	        (unsigned long long)p->share_busy,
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
}

/*
 * Pixel work of one vblank, for the consumers that want this frame. The primary source is read in place (guest
 * VRAM for UMDISP_SRC_FB): the PNG encoder converts row by row, the share viewer gets offsets + damage only.
 * Only the SDL window still composes into d->frame (and SDL copies again into its texture).
 */
static void emit_frame(struct umdisp_dev *d, uint32_t W, uint32_t H, int png_due, uint64_t t_latch)
{
	struct umdisp_shm *s = d->shm;
	struct umdisp_plane *p = &s->planes[0], *c = &s->planes[UMDISP_PLANE_CURSOR];
	uint64_t cpu0 = thread_cpu_ns();
	int cursor = c->enable && c->width <= UMDISP_CURSOR_MAX && c->height <= UMDISP_CURSOR_MAX && c->width && c->height;
	uint8_t *tmp = NULL;
	uint32_t w = 0, h = 0, st = 0, fmt = 0;
	const uint8_t *px;
	int32_t x0 = p->x, y0 = p->y;
	if (d->ext_valid && d->ext) {
		px = (const uint8_t *)d->ext;
		w = d->ext_w; h = d->ext_h; st = w * 4; fmt = UMDISP_FMT_XRGB8888; x0 = 0; y0 = 0;
	} else {
		px = plane_pixels(d, p, &tmp, &w, &h, &st, &fmt);
	}
	d->perf.consumed++;

	/* damage */
	uint64_t key = px ? ((uint64_t)(uintptr_t)px ^ (uint64_t)w << 48 ^ (uint64_t)h << 32 ^ (uint64_t)st << 8 ^ fmt ^
	                     (uint64_t)p->req_gen << 20) : 0;
	if (key != d->src_key || !d->tile_dirty) {
		d->src_key = key;
		tiles_reset(d, px ? w : 1, px ? h : 1);
	}
	if (px && d->tile_dirty) {
		if (s->damage.guest_reports)
			ring_drain(d, w, h);
		else if (!d->tiles_valid || pages_drain(d, px, w, h, st, t_latch) < 0)
			tiles_scan_backoff(d, px, w, h, st);   /* first frame of a source, or no write tracking: hash in place */
		else
			d->perf.tracked_frames++;
	}
	uint64_t ck = cursor_key(c, cursor);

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
			                      .cur = (const uint8_t *)d->env.shm + s->cursor_offset, .cursor = cursor,
			                      .cx = c->x - (int32_t)c->hot_x, .cy = c->y - (int32_t)c->hot_y,
			                      .cw = c->width, .ch = c->height };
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

	if (d->share_live && d->tile_dirty) {
		struct umshare_frame f;
		memset(&f, 0, sizeof(f));
		uint64_t npx = 0;
		f.ndamage = tiles_rects(d, DIRTY_SHARE, px ? w : 1, px ? h : 1, f.damage, UMSHARE_MAX_DAMAGE, 0, &npx);
		if (f.ndamage || ck != d->cur_key_share) {
			uint64_t shm_off = d->env.shm_pa - d->env.ram_phys_base;
			f.type = UMSHARE_FRAME;
			f.seq = ++d->share_seq;
			f.vblank_ns = t_latch;
			f.width = W; f.height = H;
			f.src_w = w; f.src_h = h; f.stride = st; f.format = fmt;
			f.plane_x = x0; f.plane_y = y0;
			f.px_off = UMSHARE_NO_PIXELS;
			uint32_t nseg = 0;
			if (px && !tmp && d->ram_hva && px >= d->ram_hva && px + (size_t)st * h <= d->ram_hva + d->env.ram_size)
				f.px_off = (uint64_t)(px - d->ram_hva);
			else if (px && !tmp && px == d->pv_va && share_seg_list(d, (uint64_t)st * h, &nseg) == 0) {
				f.px_off = UMSHARE_SEGS;   /* v2: the viewer remaps the same pages itself */
				f.seg_gen = d->pv_gen;
				f.nsegs = d->share_seg_gen == d->pv_gen ? 0 : nseg;
			}
			f.cursor_enable = (uint32_t)cursor;
			f.cursor_w = c->width; f.cursor_h = c->height; f.cursor_gen = c->req_gen;
			f.cursor_x = c->x - (int32_t)c->hot_x; f.cursor_y = c->y - (int32_t)c->hot_y;
			f.cursor_off = shm_off + s->cursor_offset;
			f.send_ns = now_ns();
			int r = umdisp_share_send(d->share, &f, f.nsegs ? d->share_segs : NULL);
			if (r == 0) {
				if (f.nsegs)
					d->share_seg_gen = f.seg_gen;
				tiles_clear(d, DIRTY_SHARE);
				d->cur_key_share = ck;
				d->perf.share_frames++;
				d->perf.damage_px += npx;
				uint32_t i = (uint32_t)(f.seq % LAT_RING);
				d->lat_seq[i] = f.seq;
				d->lat_vb[i] = t_latch;
			} else if (r == -EAGAIN) {
				d->perf.share_busy++;   /* damage stays set: it is coalesced into the next frame */
			} else {
				d->share_live = 0;
			}
		}
	}
	if (d->vnc_ready && d->tile_dirty)
		vnc_emit(d, px, w, h, st, fmt, x0, y0, W, H, cursor, ck);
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
	for (uint32_t i = 0; i < s->nmodes; i++)  /* a static mode or a dynamic slot of that size (boot199 had 1600x900 twice) */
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
		 * Flagging it made IOFramebuffer see a replug per mode set, and WindowServer looped (boot32).
		 * The plane req_gen bump that comes with every mode switch already raises UMDISP_IRQ_FLIP. */
	}
	uint32_t W = s->modes[s->cur_mode < s->nmodes ? s->cur_mode : 0].width;
	uint32_t H = s->modes[s->cur_mode < s->nmodes ? s->cur_mode : 0].height;
	if (W != d->fw || H != d->fh) {
		free(d->frame);
		d->frame = NULL;            /* reallocated by compose() only if composing is needed */
		d->view = NULL;
		d->fw = W; d->fh = H;
		umin_set_abs_range(d->input, W, H);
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
			if (i == UMDISP_PLANE_PRIMARY && d->ext_valid && rg != d->ext_gen)
				d->ext_valid = 0;   /* guest flipped: drop the GPU-presented override */
		}
	}

	/* emit: pixel work only for a consumer (SDL window, a PNG change check that is due, a share viewer) */
	int png_due = d->cfg.png_dir && d->frames_written < d->cfg.png_max;
	uint64_t t_latch = now_ns();
	if (png_due && d->cfg.vsync_thread) {
		png_due = t_latch >= d->next_png_ns;
		if (png_due)
			d->next_png_ns = t_latch + (uint64_t)d->cfg.png_interval_ms * 1000000ull;
	}
	if (d->share) {
		int live = umdisp_share_poll(d->share, on_ack, d);
		if (live && !d->share_live && d->tile_dirty) {
			memset(d->tile_dirty, DIRTY_ALL, (size_t)d->ntx * d->nty);   /* new viewer: full first frame */
			d->cur_key_share = 0;
			d->share_seg_gen = 0;                                        /* and the segment list again */
		}
		d->share_live = live;
	}
	if (d->rs_on)
		irq |= resize_tick(d, W, H);
	if (d->vnc)   /* rate-capped: changes in between coalesce in the tiles, the guest's frames are never waited on */
		d->vnc_ready = umdisp_vnc_ready(d->vnc, W, H, &d->vnc_full, &d->vnc_cpseudo) &&
		               (t_latch >= d->vnc_next_ns || d->vnc_full);
	if (d->vnc && s->clip.size)
		clip_tick(d);
	d->perf.vblanks++;
	if ((d->sdl || png_due || d->share_live || d->vnc_ready || d->cfg.damage_stat) && !s->blank)
		emit_frame(d, W, H, png_due, t_latch);
	if (d->cfg.perf_log_ms && t_latch >= d->next_perf_ns) {
		if (d->next_perf_ns)
			perf_log(d, "periodic");
		d->next_perf_ns = t_latch + (uint64_t)d->cfg.perf_log_ms * 1000000ull;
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

static void *vsync_main(void *arg)
{
	struct umdisp_dev *d = arg;
	pthread_setname_np(pthread_self(), "umdisp-vsync");
	uint64_t next = now_ns();
	while (!atomic_load(&d->stop)) {
		uint32_t m = d->shm->cur_mode < d->shm->nmodes ? d->shm->cur_mode : 0;
		uint32_t mhz = d->shm->modes[m].refresh_mhz ? d->shm->modes[m].refresh_mhz : 60000;
		next += 1000000000000ull / mhz;
		uint64_t t = now_ns();
		if (next > t) {
			struct timespec ts = { (time_t)((next - t) / 1000000000ull), (long)((next - t) % 1000000000ull) };
			nanosleep(&ts, NULL);
		} else {
			next = t;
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

	uint32_t mw, mh;
	uint64_t fb;
	geometry(&c, &mw, &mh, &fb);
	struct umdisp_shm *s = d->shm;
	memset(s, 0, sizeof(*s));
	s->magic = UMDISP_MAGIC;
	s->version = UMDISP_VERSION;
	s->header_size = sizeof(*s);
	s->connected = 1;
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
		if (fallocate(env->ram_fd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, (off_t)off, (off_t)len) == 0)
			d->punched = len;
		/* the clipboard buffers too: pages only where text was written */
		off = env->shm_pa - env->ram_phys_base + s->clip.offset;
		len = 2ull * s->clip.size;
		if (len && fallocate(env->ram_fd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, (off_t)off, (off_t)len) == 0)
			d->punched += len;
	}
	/* P-G7: the runtime tracks user-task writes to all framebuffers (every task that maps them from now on) */
	d->trk_on = env->dirty_pages && !env->track_pages;
	if (env->dirty_pages && env->track_pages && env->shm_pa) {
		uint64_t pa = env->shm_pa + s->fb_offset, len = (uint64_t)s->fb_size * s->fb_count;
		int r = env->track_pages(env->ctx, pa, len);
		d->trk_on = r == 0;
		fprintf(stderr, "umdisplay: damage: %s\n", r == 0 ? "exact write tracking of the framebuffers by the runtime "
		        "(P-G7), hash scan of written tile rows only" : "runtime write tracking refused, hash scan");
	}
	if (c.share_path) {
		int r = d->ram_hva ? umdisp_share_open(c.share_path, c.share_rw, env->ram_fd, env->ram_size,
		                                       env->shm_pa - env->ram_phys_base, env->shm_size, s, &d->share) : -ENODEV;
		if (r < 0)
			fprintf(stderr, "umdisplay: share %s: %s (live viewer off)\n", c.share_path, strerror(-r));
		else
			fprintf(stderr, "umdisplay: share: local socket %s (mode 0600, same uid only)\n", c.share_path);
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
	if (c.perf_log_ms)
		perf_log(d, "at create");
	if (c.vsync_thread) {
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
	(void)queue;
	if (!d->thread_running)
		umdisp_tick(d);   /* no vsync thread: latch immediately */
}

void umdisp_present_external(struct umdisp_dev *d, uint32_t plane, const void *pixels, uint32_t w,
                             uint32_t h, uint32_t stride, uint32_t fmt)
{
	if (plane != UMDISP_PLANE_PRIMARY || w == 0 || h == 0 || w > 16384 || h > 16384)
		return;
	pthread_mutex_lock(&d->lock);
	if (d->ext_w != w || d->ext_h != h) {
		free(d->ext);
		d->ext = malloc((size_t)w * h * 4);
		d->ext_w = w;
		d->ext_h = h;
	}
	if (d->ext) {
		/* the one copy on this path (the GPU image is the caller's and is reused after return); it also
		   converts to packed XRGB8888 with X = 0, so compose() can scan d->ext out without another pass */
		for (uint32_t y = 0; y < h; y++) {
			const uint32_t *src = (const uint32_t *)((const uint8_t *)pixels + (size_t)y * stride);
			uint32_t *dst = d->ext + (size_t)y * w;
			for (uint32_t x = 0; x < w; x++)
				dst[x] = to_xrgb(src[x], fmt) & 0x00ffffffu;
		}
		d->ext_valid = 1;
		d->ext_gen = d->shm->planes[0].req_gen;
		d->perf.copy_bytes += (uint64_t)w * h * 4;
	}
	pthread_mutex_unlock(&d->lock);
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
	atomic_store(&d->stop, 1);
	if (d->thread_running)
		pthread_join(d->thread, NULL);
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
	if (d->rs_offers)
		fprintf(stderr, "umdisplay: resize: %llu modes offered to the guest, %llu taken\n",
		        (unsigned long long)d->rs_offers, (unsigned long long)d->rs_taken);
	umdisp_share_close(d->share);
	umdisp_vnc_close(d->vnc);
	free(d->tile_hash);
	free(d->tile_dirty);
	free(d->trk_rows);
	free(d->frame);
	free(d->ext);
	pages_unmap(d);
	free(d->share_segs);
	pthread_mutex_destroy(&d->lock);
	free(d);
}

void umdisp_set_input(struct umdisp_dev *d, struct umin_dev *input)
{
	pthread_mutex_lock(&d->lock);
	d->input = input;
	if (d->fw && d->fh)
		umin_set_abs_range(input, d->fw, d->fh);
	umdisp_vnc_set_input(d->vnc, input);
	pthread_mutex_unlock(&d->lock);
	if (d->sdl)
		umdisp_sdl_set_input(d->sdl, input);
}
