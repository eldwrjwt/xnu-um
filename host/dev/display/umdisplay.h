/*
 * Host display ("display0") and input ("input0") backends. Protocols: include/um/dev_display.h,
 * include/um/dev_input.h.
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#ifndef UMDISPLAY_H
#define UMDISPLAY_H

#include <stddef.h>
#include <stdint.h>
#include "umdev_env.h"
#include "../../../include/um/dev_display.h"
#include "../../../include/um/dev_input.h"
#include "../../../include/um/picture.h"

enum umdisp_sink { UMDISP_SINK_HEADLESS = 0, UMDISP_SINK_SDL = 1 };

struct umdisp_config {
	uint32_t nmodes;
	struct umdisp_mode modes[UMDISP_MAX_MODES];  /* nmodes == 0: 1280x800, 1920x1080, 1024x768 @60 */
	uint32_t fb_count;                           /* 0: 1 */
	uint32_t width_mm, height_mm;                /* 0: derived for ~110 dpi */
	enum umdisp_sink sink;                       /* SDL falls back to headless if libSDL2 is missing */
	const char *png_dir;                         /* headless: write frame-NNNNNN.png here when content changes (NULL: none) */
	uint32_t png_max;                            /* headless: stop after this many files (0: 1000) */
	uint32_t png_interval_ms;                    /* vsync thread: check for a changed frame this often (0: 500);
	                                                caller-driven ticks (vsync_thread = 0) check every tick */
	int vsync_thread;                            /* 1: host thread ticks vblank; 0: caller drives umdisp_tick() */
	struct umin_dev *input;                      /* SDL sink forwards window events here (may be NULL) */
	/* live scanout share (share.c, umshare.h): local unix socket path (must not exist), NULL: off */
	const char *share_path;
	int share_rw;                                /* pass the RAM fd O_RDWR (wl_shm compositors need it) */
	uint32_t idle_scan_div;                      /* idle hash scan covers 1/n of the rows per vblank (0: 4, 1: off) */
	int no_punch;                                /* keep the runtime-zeroed (resident) framebuffer pages (punch=0) */
	uint32_t perf_log_ms;                        /* log a umdisp_perf line this often (0: only at destroy) */
	uint32_t damage_stat;                        /* measurement: track damage every vblank with no sink (perf stat_*) */
	uint32_t lat;                                /* measurement (lat=1): split input -> changed frame of the share
	                                                viewer into its steps (the "lat" lines); 0: off, costs nothing */
	uint32_t look_ms;                            /* lookms=N (1..16): after a share viewer's input, the guest's
	                                                scanout in the memory BAR (pic=1) is also hashed every N ms
	                                                between the vblanks, and a change is sent once a look finds it
	                                                settled; 0: only at the vblank */
	uint32_t vb_phase_ms;                        /* vbphase=MS (1..16): with pic=1 and a device that publishes the
	                                                guest's vblanks (picture.h ref_*), the host's vblank comes MS ms
	                                                after the guest's, at its rate; 0: the host's own grid */
	uint32_t frames;                             /* frames=1: with pic=1 the host takes the device's frame ring
	                                                (picture.h UMPIC_SRC_SURF): each complete frame is sent at once,
	                                                read in place, and answered in the done ring; 0: not offered */
	/* live RFB (VNC) viewer (vnc.c): filesystem unix socket path (must not exist; its directory must be ours, 0700),
	   NULL: off. Never a TCP socket. */
	const char *vnc_path;
	/* UHP host (uhp.c, OSPrism's display protocol): socket path, rules as for vnc_path; NULL: off */
	const char *uhp_path;
	int32_t vnc_interval_ms;                     /* at most one RFB update per this many ms (0: 33, i.e. 30 Hz; -1: every vblank) */
	int no_clip;                                 /* with vnc_path: no clipboard (dev_display.h 1.2; clip=0) */
	int resize;                                  /* with vnc_path: the viewer may set the mode (resize=1; default off) */
	uint32_t resize_max_w, resize_max_h;         /* with vnc_path: largest viewer-set mode (0: 2560x1600; resizemax=) */
	uint32_t resize_wait_ms;                     /* how long a SetDesktopSize waits for the guest (0: 30000; resizewait=) */
	uint32_t refresh_mhz;                        /* refresh of the default modes, modes without their own, and viewer
	                                                modes (0: 60000; refresh=auto picks 1000/vncms for a VNC-only display) */
	/* picture memory (include/um/picture.h; pic=1): a mapping of UMPIC_SIZE bytes, RW shared, and its memfd. Its
	   frames and cursor are the picture of vnc=, share= and png=; the guest is told no display is connected; resize
	   is off. NULL: off (the guest framebuffer). pic_efd: the device's eventfd; when it is readable the display takes
	   the newest buffer at once (picture.h "wake"); 0..2 (a zeroed config) or -1: none, the vblank alone.
	   pic_bar_fd: the device's memory BAR's memfd, the BAR pic_bar_len bytes at pic_bar_off in it, where a scanout
	   (UMPIC_SRC_REGION) is read in place; 0..2 or -1: none */
	void *pic_map;
	int pic_fd;
	int pic_efd;
	int pic_hefd;                                /* frames: the eventfd that wakes the device after done entries;
	                                                0..2 or -1: none (the device looks at done_head itself) */
	int pic_bar_fd;
	uint64_t pic_bar_off, pic_bar_len;
};

/*
 * Per-frame cost accounting (P0 "copy nothing"). copy_bytes counts every byte the host CPU writes into an
 * intermediate frame buffer (compose(), multi-segment gather, GPU present copy, SDL texture upload); the
 * zero-copy paths leave it at 0. scan_bytes counts bytes only read (host-side damage detection when the guest
 * does not report damage). encode_bytes is PNG encoder output. Latency: vblank latch -> consumer done (the share
 * viewer's ACK; separately, PNG written). It excludes guest write -> next vblank (0..1 refresh period).
 */
struct umdisp_perf {
	uint64_t vblanks, consumed;      /* ticks; ticks where a sink read pixels */
	uint64_t copy_bytes, scan_bytes, encode_bytes;
	uint64_t damage_px;              /* pixels reported dirty to consumers */
	uint64_t cpu_ns, cpu_ns_max;     /* host CPU time of the pixel work, total and worst tick */
	uint64_t lat_n, lat_sum_ns, lat_max_ns; /* share: vblank latch -> viewer ACK (presented) */
	uint64_t png_n, png_sum_ns, png_max_ns; /* headless: vblank latch -> PNG file written */
	uint64_t share_frames, share_busy; /* FRAME messages sent; vblanks the viewer was still busy */
	uint64_t share_pictures;         /* of the FRAME messages, those with damage (the others moved the cursor only) */
	uint64_t viewer_upload_bytes, viewer_cpu_ns; /* reported by the viewer in its ACKs */
	uint64_t guest_damage_rects;     /* rects taken from the guest damage ring */
	uint64_t tracked_frames, tracked_runs; /* frames whose damage came from env.dirty_pages (no pixel scan) */
	uint64_t tracked_ns;                   /* CPU in env.dirty_pages (the runtime's PAGEMAP_SCAN), total */
	uint64_t safety_scans;                 /* tracked mode: slow hash bands for writes the tracker cannot see */
	uint64_t band_scans;                         /* idle backoff: vblanks that hashed one band only */
	uint64_t pages_remaps, pages_remap_hits;     /* multi-segment PAGES planes: views built / reused (no copy) */
	uint64_t irqs_raised, vsync_irqs;            /* interrupt lines raised; of them, with VSYNC in the mask */
	uint64_t vsync_thread_cpu_ns;                /* CPU of the vsync thread so far (all its ticks) */
	uint64_t stat_frames, stat_changed, stat_px; /* damage_stat: vblanks tracked, with a change, damaged px */
	uint64_t stat_cursor;                        /* damage_stat: vblanks whose cursor plane changed */
	uint64_t lat_samples, lat_unrelated;         /* lat=1: samples of input -> shown; changed frames before the
	                                                guest took the input (not caused by it) */
	uint64_t lat_by_pointer;                     /* lat=1: of the samples, moves answered by the pointer alone */
	uint64_t look_scans, look_sent, look_cpu_ns; /* lookms: looks between vblanks, frames they sent, their CPU */
	uint64_t fd_rings, fd_ignored;               /* frame done: the guest's rings; of them, with nobody looking */
	uint64_t fd_looks, fd_sent, fd_vnc;          /* frame done: looks; of them, with a frame of damage sent to the
	                                                share viewer; with a VNC update due */
	uint64_t fd_cursor;                          /* frame done: looks that sent a frame of the cursor only */
	uint64_t fd_sum_ns, fd_max_ns, fd_cpu_ns;    /* frame done: ring seen -> share frame sent; CPU */
	uint64_t fd_more, fd_flips;                  /* frame done: vblanks that found more damage after a look that
	                                                sent damage; UMDISP_HOST_VIEWER changes */
	uint64_t ref_ticks, ref_period_ns;           /* vbphase: vblanks placed after the guest's; its period last seen */
	uint64_t frm_taken, frm_sent, frm_shown;     /* frames: entries taken (good), sent to the viewer, SHOWN
	                                                answers */
	uint64_t frm_dropped, frm_bad, frm_late;     /* frames: FREE without a send; refused entries; FREE after the
	                                                500 ms wait (may tear) */
	uint64_t frm_shown_here;                     /* frames: SHOWN by the host (no share viewer to say it) */
	uint64_t frm_present_n, frm_present_sum_ns, frm_present_max_ns; /* frames: device done_ns -> the viewer's
	                                                present returned */
};
struct umdisp_dev;
void umdisp_perf_get(struct umdisp_dev *d, struct umdisp_perf *p);

struct umdisp_dev;

uint64_t umdisp_shm_size(const struct umdisp_config *cfg);
int  umdisp_create(const struct umdev_env *env, const struct umdisp_config *cfg, struct umdisp_dev **out);
void umdisp_notify(struct umdisp_dev *d, uint32_t queue);
void umdisp_destroy(struct umdisp_dev *d);
/* one vblank: latch planes, raise irq; pixel work (compose/scanout) only when a sink consumes this frame. */
void umdisp_tick(struct umdisp_dev *d);
/* the current frame (XRGB8888, stride w*4, X byte undefined; zero-copy: may be the guest fb itself), composed on
   demand. Valid until the next tick. */
const uint32_t *umdisp_last_frame(struct umdisp_dev *d, uint32_t *w, uint32_t *h);
uint64_t umdisp_frames_written(struct umdisp_dev *d);
/* frames composed into a private copy vs. scanned out zero-copy from guest VRAM */
void umdisp_stats(struct umdisp_dev *d, uint64_t *composed, uint64_t *zerocopy);

/* EDID 1.4 base block for these modes (edid.c); returns 128, or 0 if there is no mode */
size_t umdisp_edid_build(uint8_t out[128], const struct umdisp_mode *modes, uint32_t nmodes, uint32_t pref,
                         uint32_t w_mm, uint32_t h_mm, const char *name);

int umdisp_write_png(const char *path, const void *pixels, uint32_t w, uint32_t h, uint32_t stride,
                     uint32_t fmt);
/* streaming PNG: row(ctx, y, rgb) fills w*3 RGB bytes for row y; only one row is ever buffered. Returns 0 or -1;
   *out_bytes (may be NULL) gets the encoded byte count. */
int umdisp_write_png_rows(const char *path, uint32_t w, uint32_t h, void (*row)(void *ctx, uint32_t y, uint8_t *rgb),
                          void *ctx, uint64_t *out_bytes);
/* ---- live scanout share (share.c) ---- */
struct umdisp_share;
struct umshare_ack;
struct umshare_frame;
struct umshare_seg;
/* fd2 (-1: none): a second fd for the viewer (pic=1: the picture memory), fd2_size bytes, reopened as ram_fd is */
int  umdisp_share_open(const char *path, int rw, int ram_fd, uint64_t ram_size, uint64_t shm_off,
                       uint64_t shm_size, const struct umdisp_shm *s, int fd2, uint64_t fd2_size,
                       struct umdisp_share **out);
/* the fd that becomes readable when the share has something for umdisp_share_poll: the viewer's socket, or the
   listening one while no viewer is connected */
int  umdisp_share_fd(const struct umdisp_share *sh);
/* INPUT messages taken from the viewers so far (the thread that polls) */
uint64_t umdisp_share_inputs(const struct umdisp_share *sh);
/* non-blocking: accept a viewer, drain its ACKs into ack() and its INPUT messages into input0. Returns 1 while a
   viewer is connected; a malformed message closes the connection. */
int  umdisp_share_poll(struct umdisp_share *sh, void (*ack)(void *ctx, const struct umshare_ack *a), void *ctx);
/* 0 sent; -EAGAIN viewer busy (keep the damage, retry); other negative: viewer dropped / none */
int  umdisp_share_send(struct umdisp_share *sh, const struct umshare_frame *f, const struct umshare_seg *segs);
/* v3: the viewer's INPUT messages go to input (NULL: checked and dropped); any thread */
struct umin_dev;
void umdisp_share_set_input(struct umdisp_share *sh, struct umin_dev *input);
/* lat=1: keep the first input taken since the last call. 1 and its viewer send time (0: the viewer sent none), its
   receive time, the input0 ring index of its first event and its kind (UMDISP_LAT_*); 0 when none came */
enum { UMDISP_LAT_KEY, UMDISP_LAT_BUTTON, UMDISP_LAT_MOVE, UMDISP_LAT_DRAG, UMDISP_LAT_WHEEL, UMDISP_LAT_NKIND };
void umdisp_share_set_lat(struct umdisp_share *sh, int on);
int  umdisp_share_lat_take(struct umdisp_share *sh, uint64_t *send_ns, uint64_t *recv_ns, uint32_t *idx,
                           uint32_t *kind);
void umdisp_share_close(struct umdisp_share *sh);

/* ---- RFB 3.8 viewer on a unix socket (vnc.c) ---- */
#define UMDISP_VNC_MAX_RECTS 64
struct umdisp_vnc;
/* pixels for one update: row(ctx, y, x, n, out) fills n XRGB words of framebuffer row y from column x */
struct umdisp_vnc_src {
	uint32_t W, H;
	void (*row)(void *ctx, uint32_t y, uint32_t x, uint32_t n, uint32_t *out);
	void *ctx;
	int cursor_on;              /* the guest's hardware cursor is shown */
	const uint32_t *cur;        /* its premultiplied ARGB image, cstride words per row */
	uint32_t cstride, cw, ch;
	int32_t cx, cy;             /* image top-left on screen */
	int32_t hx, hy;             /* its hot spot in the image (uhp.c) */
	uint64_t cur_hash;          /* shape identity (never 0) */
};
struct umin_dev;
int  umdisp_vnc_open(const char *path, struct umdisp_vnc **out);
/* vsync thread, each vblank: 1 when the client can take an update now; *full: send everything; *cursor_pseudo:
   the client draws the cursor itself (else blend it into the pixels) */
int  umdisp_vnc_ready(struct umdisp_vnc *v, uint32_t W, uint32_t H, int *full, int *cursor_pseudo);
/* queue one FramebufferUpdate (the rects plus the cursor shape when it changed); 1 queued, 0 nothing to send */
int  umdisp_vnc_update(struct umdisp_vnc *v, const struct umdisp_vnc_src *s, const struct umdisp_rect *r, uint32_t n);
void umdisp_vnc_set_input(struct umdisp_vnc *v, struct umin_dev *in);
/* 1 while a client is connected and past the handshake */
int  umdisp_vnc_connected(struct umdisp_vnc *v);
void umdisp_vnc_stats(struct umdisp_vnc *v, uint64_t *updates, uint64_t *bytes, uint64_t *rects, uint64_t *clients);
/* ZRLE: tile bytes before zlib and compressed bytes sent, over all clients */
void umdisp_vnc_zstats(struct umdisp_vnc *v, uint64_t *zin, uint64_t *zout);
/* clipboard (dev_display.h 1.2; vsync thread, d->lock held, so the lock order stays display -> vnc). Text is UTF-8,
   at most UMDISP_CLIP_MAX bytes, never logged. enable: display0 has a clipboard (the client is offered Extended
   Clipboard). poll: 1 while a client is connected; *text: client text that arrived since the last poll (malloc'd, the
   caller frees it) or NULL. send: the guest's clipboard changed (copied; dropped when no client is connected). */
void umdisp_vnc_clip_enable(struct umdisp_vnc *v);
int  umdisp_vnc_clip_poll(struct umdisp_vnc *v, char **text, uint32_t *len);
void umdisp_vnc_clip_send(struct umdisp_vnc *v, const char *text, uint32_t len);
/* resize (ExtendedDesktopSize / SetDesktopSize; vsync thread, d->lock held). enable: display0 takes modes up to
   maxw x maxh from the viewer. poll (before umdisp_vnc_ready, so an answer goes out with the size change): 1 when
   a settled SetDesktopSize should be offered to the guest now (*w x *h, clamped and rounded); it also answers the
   client once the guest's mode W x H has the size, or times out. */
void umdisp_vnc_resize_enable(struct umdisp_vnc *v, uint32_t maxw, uint32_t maxh, uint32_t wait_ms);
int  umdisp_vnc_resize_poll(struct umdisp_vnc *v, uint32_t W, uint32_t H, uint32_t *w, uint32_t *h);
void umdisp_vnc_close(struct umdisp_vnc *v);

/* ---- UHP host on a unix socket (uhp.c) ---- */
struct umdisp_uhp;
int  umdisp_uhp_open(const char *path, struct umdisp_uhp **out);
/* 1 while a host is connected, shows our picture and has given us buffers */
int  umdisp_uhp_connected(struct umdisp_uhp *u);
/* the guest's size (the host is told when its own does not fit) */
void umdisp_uhp_size(struct umdisp_uhp *u, uint32_t W, uint32_t H);
/* 1 when the host draws a cursor image of cw x ch itself (else blend it into the pixels) */
int  umdisp_uhp_plane(struct umdisp_uhp *u, uint32_t cw, uint32_t ch);
/* send what changed: the cursor plane, and with damage (or full) one frame, copied from s->row into a free buffer. 1:
   the damage is sent; 0: it is not (none, no free buffer, the socket is full): the caller keeps it. Never waits for the
   host. *copied: bytes of pixels copied are added */
int  umdisp_uhp_update(struct umdisp_uhp *u, const struct umdisp_vnc_src *s, const struct umdisp_rect *r, uint32_t n,
                       int full, int plane, uint64_t *copied);
void umdisp_uhp_set_input(struct umdisp_uhp *u, struct umin_dev *in);
void umdisp_uhp_close(struct umdisp_uhp *u);

/* ---- input ---- */
struct umin_dev;
uint64_t umin_shm_size(uint32_t nevents);
int  umin_create(const struct umdev_env *env, uint32_t nevents, int pointer_absolute, struct umin_dev **out);
/* thread-safe producer; returns 0, or -1 if the ring was full (event dropped, counted) */
int  umin_push(struct umin_dev *in, const struct umin_event *ev);
/* the index the next pushed event gets (free-running, as the ring's head) */
uint32_t umin_head(struct umin_dev *in);
/* measurement (lat=1): remember when each event was pushed and when the guest took it (its tail passed it, seen by
   umin_lat_poll, which a caller runs often). enable: 0 or -1. get: 1 and the times (take 0: not taken yet), 0 when
   the index is no longer in the record */
int  umin_lat_enable(struct umin_dev *in);
void umin_lat_poll(struct umin_dev *in, uint64_t now_ns);
int  umin_lat_get(struct umin_dev *in, uint32_t idx, uint64_t *push_ns, uint64_t *take_ns);
void umin_notify(struct umin_dev *in, uint32_t queue);
/* range of ABS/TOUCH coordinates = current display mode (dev_input.h v1.1); the display calls it on mode changes */
void umin_set_abs_range(struct umin_dev *in, uint32_t w, uint32_t h);
/* inscript.c: replay an input script (format in inscript.c) into `in`; 0 done, 1 stopped, -errno */
int umin_script_run(struct umin_dev *in, const char *path, const volatile int *stop, unsigned *ncmds);
void umin_destroy(struct umin_dev *in);

/* SDL2 sink (dlopen'ed, optional). Returns NULL if libSDL2 is unavailable. */
struct umdisp_sdl;
struct umdisp_sdl *umdisp_sdl_open(uint32_t w, uint32_t h, struct umin_dev *input);
void umdisp_sdl_present(struct umdisp_sdl *s, const uint32_t *xrgb, uint32_t w, uint32_t h);
void umdisp_sdl_close(struct umdisp_sdl *s);
void umdisp_sdl_set_input(struct umdisp_sdl *s, struct umin_dev *input);
/* route window events to an input device opened after the display (thread-safe) */
void umdisp_set_input(struct umdisp_dev *d, struct umin_dev *input);
/* host runtime glue (display_module.c): the opened display0, or NULL */
struct umdisp_dev *umdisp_module_device(void);

#endif
