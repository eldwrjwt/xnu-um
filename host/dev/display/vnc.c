/*
 * display0 live viewer: a small built-in RFB 3.8 (VNC) server on a filesystem AF_UNIX socket.
 *
 *   --display ...,vnc=PATH      (run-macos.sh VIEW=1: PATH = /k/scratch/<run>/view.sock)
 *
 * Exposure and access control (builder-security: private by default):
 *   - A unix socket only. There is no TCP listener, no option for one and no fallback to one.
 *   - The socket's directory must already exist, be owned by our uid and have mode 0700 (checked here, the open
 *     fails otherwise), and the socket itself is chmod 0600. The path must not exist yet: xnu-um never deletes
 *     files, so run-macos.sh moves a stale socket to the trash first.
 *   - Every accepted connection is checked with SO_PEERCRED: a peer with another uid is closed at once.
 *   - RFB security type None (1) is deliberate: the gate is the OS file permission above (same uid only), and no
 *     password of our own is invented. Anyone who can open the socket can already read the run's files.
 *   - Remote use is the user's own SSH local forward, which binds loopback on the laptop:
 *         ssh -L 127.0.0.1:5900:/abs/path/view.sock host
 *     then a VNC client on the laptop at localhost:5900.
 *
 * Protocol: RFB 3.8 (3.3 and 3.7 clients are accepted too). Encodings: Raw (0); Hextile (5) with solid and raw
 * tiles only (cheap, and flat UI areas shrink ~250x); ZRLE (16, for remote links: 64x64 tiles as solid, packed
 * palette, palette RLE, plain RLE or raw, whichever is smallest, through one zlib stream per connection; the system
 * libz.so.1 is dlopen'ed at the first ZRLE client; the fast-mode host has zlib linked in or not at all; without zlib
 * the client gets its next encoding); pseudo-encodings Cursor (-239: the guest's hardware cursor
 * image, drawn by the client at its own pointer, so pointer motion costs no frame updates), DesktopSize (-223) and
 * ExtendedDesktopSize (-308, with SetDesktopSize: see "Resize" below).
 * Without Cursor support the cursor is blended into the pixels. Updates are damage-only, from display.c's tiles,
 * and follow RFB flow control: one FramebufferUpdate per client request, never more than one in flight.
 * Any true-colour client pixel format (8/16/32 bpp, either byte order) is converted to.
 *
 * Input: KeyEvent (X11 keysyms) -> HID keyboard usages for the guest's US layout (modifiers, arrows, function keys,
 * Return, BackSpace, ...), PointerEvent -> absolute pointer, buttons and wheel, into input0 (umin_push).
 * Any client keyboard layout works by keysym alone: a keysym is the character the client's layout produced, so the
 * server sets Shift the way the US layout needs it for that character (adding it, or lifting the client's own Shift,
 * e.g. a German client's Shift+7 = '/'), ignores AltGr (ISO_Level3_Shift / Mode_switch) and Caps Lock (their effect
 * is already in the keysym), and types Latin-1 letters and symbols plus the euro sign the way macOS's US layout does: Option chords
 * (ß = Option+s, € = Option+Shift+2) and Option dead keys (é = Option+e, e; Ü = Option+u, Shift+u). Not done:
 * characters outside that set (no Unicode hex input), and a guest set to another layout.
 *
 * Clipboard (dev_display.h 1.2, display.c clip_tick): ClientCutText (Latin-1) and, for clients that send the Extended
 * Clipboard pseudo-encoding (0xC0A1E5CE), its caps / request / peek / notify / provide messages (text only, UTF-8,
 * zlib) go to the guest as UTF-8 with LF line ends; the guest's text goes back as a notify (the client requests it),
 * a provide, or a Latin-1 ServerCutText, whichever the client supports. Client text is untrusted: lengths are checked
 * before anything is buffered (at most 1 MiB of text, 2 MiB of Extended Clipboard payload, inflate output bounded),
 * invalid UTF-8 bytes become '?', NULs are dropped. Larger texts are skipped and counted. Text is never logged.
 *
 * Resize (display.c resize_tick): a client that sends ExtendedDesktopSize gets the current layout (one screen) in its
 * next update and may send SetDesktopSize. The size is clamped to 640x480 .. the display's resize maximum, the width
 * rounded down to a multiple of 8 and the height to a multiple of 2, and checked again 250 ms after the last request
 * (a viewer being dragged sends many). display.c then offers it to the guest as its new preferred mode (a HOTPLUG).
 * The client gets its result (reason 1) when the guest's mode has had that size for 2 s (status 0: macOS 26's
 * CoreDisplay sets a new mode and can fall back to the old one about 1.5 s later), at once when it already has it,
 * or after 10 s without it (status 2, the layout as it is); status 1 when resizing is off (it is on by default;
 * display option resize=0 turns it off).
 * Then the size change itself comes as ExtendedDesktopSize (DesktopSize for clients without it).
 *
 * One client at a time; a new connection replaces the old one. Network I/O runs on its own thread; the vsync
 * thread only encodes damaged pixels into the out buffer while the client has a request pending and the
 * previous update has been written.
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#define _GNU_SOURCE
#include "umdisplay.h"

#include <dlfcn.h>
#include <errno.h>
#include <limits.h>
#include <poll.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>
#include <zlib.h>     /* types only: libz is dlopen'ed (no link-time dependency), but see zlib_load */

enum { ST_NONE, ST_VERSION, ST_SECTYPE, ST_CLIENTINIT, ST_NORMAL };
enum { ENC_RAW = 0, ENC_HEXTILE = 5, ENC_ZRLE = 16, ENC_CURSOR = -239, ENC_DESKTOPSIZE = -223, ENC_EXTDESK = -308 };
#define RS_MIN_W      640u
#define RS_MIN_H      480u
#define RS_SETTLE_NS  250000000ull     /* SetDesktopSize: apply 250 ms after the last one */
#define RS_WAIT_MS    30000u           /* default: the guest has not taken the mode after 30 s: status 2 (resizewait=;
                                         10 s missed late switches on a busy guest) */
#define RS_HOLD_NS    2000000000ull    /* success once the guest has had the size for 2 s (WindowServer can revert) */
#define ENC_EXTCLIP ((int32_t)0xC0A1E5CEu)   /* Extended Clipboard pseudo-encoding */
#define XC_TEXT     (1u << 0)
#define XC_CAPS     (1u << 24)
#define XC_REQUEST  (1u << 25)
#define XC_PEEK     (1u << 26)
#define XC_NOTIFY   (1u << 27)
#define XC_PROVIDE  (1u << 28)
#define CLIP_EXT_MAX (2u * UMDISP_CLIP_MAX + 4096u)   /* Extended Clipboard message payload / inflated provide data */
#define ZRLE_TILE 64
#define ZRLE_LEVEL 6   /* default; XNU_UM_VNC_ZLEVEL=1..9 overrides. Level 1: about half the encode CPU, a fifth to two fifths more bytes */
#define VNC_NAME "xnu-um display0"
#define IN_MAX 4096

struct pixfmt {
	uint8_t bpp, depth, be, tc;
	uint16_t rmax, gmax, bmax;
	uint8_t rs, gs, bs;
};

struct umdisp_vnc {
	int lfd, cfd, efd;
	pthread_t thr;
	int thr_ok;
	_Atomic int stop;
	pthread_mutex_t mu;          /* everything below */
	char path[108];
	int state, minor;
	struct pixfmt pf;
	int native;                  /* pf is the server format: XRGB words go out as they are */
	int enc, cursor_ok, desksize_ok;   /* enc: ENC_RAW, ENC_HEXTILE or ENC_ZRLE */
	z_stream zs;                 /* ZRLE: one stream per connection (zs_ok) */
	int zs_ok, zlevel;
	uint8_t *zb;                 /* ZRLE: uncompressed tile data of one rectangle */
	size_t zb_len, zb_cap;
	uint64_t zin, zout;          /* ZRLE bytes before / after zlib (stats) */
	/* XNU_UM_VNC_AB=1 (measurement): each update of a ZRLE client is also encoded as Hextile and Raw, for the same
	   damage; per connection, logged at disconnect */
	int ab;
	z_stream zs1;                /* AB only: a second ZRLE stream at level 1 (zs1_ok), same rects */
	int zs1_ok;
	uint64_t c_updates, c_px, c_sent, c_hex, c_raw, c_ns, c_hex_ns, c_def_ns, c_z1, c_z1_ns, c_z1_def_ns;
	uint64_t f_sent, f_hex, f_z1;      /* the same, first update only (the full frame) */
	int req, req_full;           /* a FramebufferUpdateRequest is pending (full = non-incremental) */
	int new_client;              /* first update of this client: everything, cursor too */
	uint32_t W, H;               /* current mode (from the vsync thread) */
	uint32_t fbw, fbh;           /* size the client was told */
	uint8_t *out;
	size_t out_len, out_off, out_cap;
	uint8_t in[IN_MAX];
	size_t in_len;
	uint64_t skip;               /* ClientCutText bytes still to drop */
	/* clipboard */
	int clip_on;                 /* display0 has a clipboard (umdisp_vnc_clip_enable) */
	int ext_clip;                /* the client sent ENC_EXTCLIP */
	uint32_t ext_caps;           /* the client's Extended Clipboard caps (0: none received yet) */
	int caps_sent;
	uint8_t *cut;                /* ClientCutText payload being received (cut_len of cut_need bytes) */
	uint32_t cut_len, cut_need;
	int cut_ext;
	char *clip_in;               /* complete client text (UTF-8) for display.c */
	uint32_t clip_in_len;
	char *clip_pend;             /* Extended Clipboard: the guest's text, until the client requests it */
	uint32_t clip_pend_len;
	uint64_t clip_rx, clip_rx_bytes, clip_tx, clip_tx_bytes, clip_drop;
	/* resize (ExtendedDesktopSize / SetDesktopSize) */
	int rs_on;                   /* display0 can change its mode for the viewer (umdisp_vnc_resize_enable) */
	uint64_t rs_wait_ns;         /* how long a request waits for the guest to take the mode */
	uint32_t rs_maxw, rs_maxh;
	int ext_desk;                /* the client sent ENC_EXTDESK */
	int ext_desk_sent;           /* it has had its first ExtendedDesktopSize */
	uint32_t rs_req_w, rs_req_h; /* latest SetDesktopSize (0: none), settles RS_SETTLE_NS after rs_req_ns */
	uint64_t rs_req_ns;
	uint32_t rs_pend_w, rs_pend_h;   /* handed to display.c, waiting for the guest's mode (0: none) */
	uint64_t rs_pend_ns;
	uint64_t rs_hit_ns;          /* when the guest's mode got the pending size (0: it does not have it now) */
	int rs_reply;                /* -1, or the status of a SetDesktopSize result to send (reason 1) */
	uint64_t rs_reqs, rs_ok, rs_fail, rs_ms_sum;
	uint64_t cur_hash;           /* cursor shape the client has (0: none) */
	struct umin_dev *input;
	uint8_t buttons;
	int32_t px, py;
	int shift;                   /* client-held shift keys (bit 0 left, bit 1 right) */
	int alt;                     /* client-held Alt/Option keys (bit 0 left, bit 1 right) */
	int cmdctl;                  /* client-held Command or Control keys (bits: Ctrl L/R, Cmd L/R) */
	uint32_t held[8];            /* HID usages (page 7) this client holds down in the guest */
	/* stats */
	uint64_t updates, bytes, rects, clients, keys, ptrs;
};

static const struct pixfmt server_pf = { 32, 24, 0, 1, 255, 255, 255, 16, 8, 0 };

/* ---------------- out buffer ---------------- */

static int out_reserve(struct umdisp_vnc *v, size_t n)
{
	if (v->out_len + n <= v->out_cap)
		return 0;
	size_t c = v->out_cap ? v->out_cap : 65536;
	while (c < v->out_len + n)
		c *= 2;
	uint8_t *p = realloc(v->out, c);
	if (!p)
		return -1;
	v->out = p;
	v->out_cap = c;
	return 0;
}

static void put(struct umdisp_vnc *v, const void *p, size_t n)
{
	if (out_reserve(v, n) == 0) {
		memcpy(v->out + v->out_len, p, n);
		v->out_len += n;
	}
}

static void put8(struct umdisp_vnc *v, uint8_t x) { put(v, &x, 1); }
static void put16(struct umdisp_vnc *v, uint16_t x) { uint8_t b[2] = { (uint8_t)(x >> 8), (uint8_t)x }; put(v, b, 2); }
static void put32(struct umdisp_vnc *v, uint32_t x)
{
	uint8_t b[4] = { (uint8_t)(x >> 24), (uint8_t)(x >> 16), (uint8_t)(x >> 8), (uint8_t)x };
	put(v, b, 4);
}

static void wake(struct umdisp_vnc *v)
{
	uint64_t one = 1;
	if (write(v->efd, &one, sizeof(one)) < 0) {
		/* counter full: the thread is awake anyway */
	}
}

static void put_pf(struct umdisp_vnc *v, const struct pixfmt *f)
{
	uint8_t b[16] = { f->bpp, f->depth, f->be, f->tc, (uint8_t)(f->rmax >> 8), (uint8_t)f->rmax,
		(uint8_t)(f->gmax >> 8), (uint8_t)f->gmax, (uint8_t)(f->bmax >> 8), (uint8_t)f->bmax, f->rs, f->gs, f->bs, 0, 0, 0 };
	put(v, b, sizeof(b));
}

/* ---------------- pixels ---------------- */

static inline uint32_t conv(const struct pixfmt *f, uint32_t xrgb)
{
	uint32_t r = (xrgb >> 16) & 0xff, g = (xrgb >> 8) & 0xff, b = xrgb & 0xff;
	return ((r * f->rmax + 127) / 255) << f->rs | ((g * f->gmax + 127) / 255) << f->gs |
	       ((b * f->bmax + 127) / 255) << f->bs;
}

/* n XRGB pixels in the client's format */
static void put_pixels(struct umdisp_vnc *v, const uint32_t *px, uint32_t n)
{
	uint32_t B = v->pf.bpp / 8;
	if (out_reserve(v, (size_t)n * B))
		return;
	uint8_t *o = v->out + v->out_len;
	if (v->native) {
		memcpy(o, px, (size_t)n * 4);   /* little-endian host, XRGB = B G R X bytes = the server format */
	} else {
		for (uint32_t i = 0; i < n; i++, o += B) {
			uint32_t c = conv(&v->pf, px[i]);
			if (B == 4) {
				if (v->pf.be) { o[0] = (uint8_t)(c >> 24); o[1] = (uint8_t)(c >> 16); o[2] = (uint8_t)(c >> 8); o[3] = (uint8_t)c; }
				else { o[0] = (uint8_t)c; o[1] = (uint8_t)(c >> 8); o[2] = (uint8_t)(c >> 16); o[3] = (uint8_t)(c >> 24); }
			} else if (B == 2) {
				if (v->pf.be) { o[0] = (uint8_t)(c >> 8); o[1] = (uint8_t)c; }
				else { o[0] = (uint8_t)c; o[1] = (uint8_t)(c >> 8); }
			} else {
				o[0] = (uint8_t)c;
			}
		}
	}
	v->out_len += (size_t)n * B;
}

static uint64_t thr_ns(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts);
	return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static void rect_header(struct umdisp_vnc *v, uint32_t x, uint32_t y, uint32_t w, uint32_t h, int32_t enc)
{
	put16(v, (uint16_t)x); put16(v, (uint16_t)y); put16(v, (uint16_t)w); put16(v, (uint16_t)h);
	put32(v, (uint32_t)enc);
}

static void enc_raw(struct umdisp_vnc *v, const struct umdisp_vnc_src *s, uint32_t x, uint32_t y, uint32_t w,
                    uint32_t h, uint32_t *row)
{
	rect_header(v, x, y, w, h, ENC_RAW);
	for (uint32_t j = 0; j < h; j++) {
		s->row(s->ctx, y + j, x, w, row);
		put_pixels(v, row, w);
	}
}

/* Hextile with two tile kinds: solid (BackgroundSpecified, 1 + bpp bytes) and Raw */
static void enc_hextile(struct umdisp_vnc *v, const struct umdisp_vnc_src *s, uint32_t x, uint32_t y, uint32_t w,
                        uint32_t h, uint32_t *strip)
{
	rect_header(v, x, y, w, h, ENC_HEXTILE);
	for (uint32_t ty = 0; ty < h; ty += 16) {
		uint32_t th = h - ty < 16 ? h - ty : 16;
		for (uint32_t j = 0; j < th; j++)
			s->row(s->ctx, y + ty + j, x, w, strip + (size_t)j * w);
		for (uint32_t tx = 0; tx < w; tx += 16) {
			uint32_t tw = w - tx < 16 ? w - tx : 16;
			uint32_t c0 = strip[tx] & 0xffffff;
			int solid = 1;
			for (uint32_t j = 0; j < th && solid; j++)
				for (uint32_t i = 0; i < tw; i++)
					if ((strip[(size_t)j * w + tx + i] & 0xffffff) != c0) { solid = 0; break; }
			if (solid) {
				put8(v, 2);   /* BackgroundSpecified, no subrects */
				put_pixels(v, &c0, 1);
			} else {
				put8(v, 1);   /* Raw */
				for (uint32_t j = 0; j < th; j++)
					put_pixels(v, strip + (size_t)j * w + tx, tw);
			}
		}
	}
}

/* ---------------- ZRLE (RFC 6143 7.7.6) ---------------- */

static struct {
	pthread_once_t once;
	int ok;
	int (*init2)(z_streamp, int, int, int, int, int, const char *, int);
	int (*deflate)(z_streamp, int);
	int (*end)(z_streamp);
	int (*iinit)(z_streamp, const char *, int);   /* Extended Clipboard provide (optional) */
	int (*inflate)(z_streamp, int);
	int (*iend)(z_streamp);
	int iok;
} ZL = { .once = PTHREAD_ONCE_INIT };

#ifdef UM_FAST
/* The fast-mode host loads no shared library (host/Makefile, "fast"). UM_ZLIB: the build found a static zlib. */
static void zlib_load(void)
{
#ifdef UM_ZLIB
	ZL.init2 = deflateInit2_;
	ZL.deflate = deflate;
	ZL.end = deflateEnd;
	ZL.iinit = inflateInit_;
	ZL.inflate = inflate;
	ZL.iend = inflateEnd;
	ZL.ok = ZL.iok = 1;
#else
	fprintf(stderr, "umdisplay: vnc: this fast-mode host was built without a static zlib: ZRLE off (Hextile/Raw only)\n");
#endif
}
#else
static void zlib_load(void)
{
	void *h = dlopen("libz.so.1", RTLD_NOW | RTLD_LOCAL);
	if (h) {
		ZL.init2 = (int (*)(z_streamp, int, int, int, int, int, const char *, int))dlsym(h, "deflateInit2_");
		ZL.deflate = (int (*)(z_streamp, int))dlsym(h, "deflate");
		ZL.end = (int (*)(z_streamp))dlsym(h, "deflateEnd");
		ZL.ok = ZL.init2 && ZL.deflate && ZL.end;
		ZL.iinit = (int (*)(z_streamp, const char *, int))dlsym(h, "inflateInit_");
		ZL.inflate = (int (*)(z_streamp, int))dlsym(h, "inflate");
		ZL.iend = (int (*)(z_streamp))dlsym(h, "inflateEnd");
		ZL.iok = ZL.ok && ZL.iinit && ZL.inflate && ZL.iend;
	}
	if (!ZL.ok)
		fprintf(stderr, "umdisplay: vnc: libz.so.1 not available: ZRLE off (Hextile/Raw only)\n");
}
#endif

static int zlib_ready(void)
{
	pthread_once(&ZL.once, zlib_load);
	return ZL.ok;
}

static void zs_end(struct umdisp_vnc *v)
{
	if (v->zs_ok)
		ZL.end(&v->zs);
	v->zs_ok = 0;
	if (v->zs1_ok)
		ZL.end(&v->zs1);
	v->zs1_ok = 0;
}

static int zb_reserve(struct umdisp_vnc *v, size_t n)
{
	if (v->zb_len + n <= v->zb_cap)
		return 0;
	size_t c = v->zb_cap ? v->zb_cap : 65536;
	while (c < v->zb_len + n)
		c *= 2;
	uint8_t *p = realloc(v->zb, c);
	if (!p)
		return -1;
	v->zb = p;
	v->zb_cap = c;
	return 0;
}

static inline void zb8(struct umdisp_vnc *v, uint8_t x)
{
	if (v->zb_len < v->zb_cap || zb_reserve(v, 1) == 0)
		v->zb[v->zb_len++] = x;
}

/* CPIXEL: 3 bytes when a 32 bpp true-colour format keeps its colour in 3 of its bytes (cshift: which), else bpp/8 */
struct cpx { uint32_t n, off; };

static struct cpx cpixel_layout(const struct pixfmt *f)
{
	struct cpx c = { f->bpp / 8u, 0 };
	if (f->bpp == 32 && f->depth <= 24) {
		uint32_t all = (uint32_t)f->rmax << f->rs | (uint32_t)f->gmax << f->gs | (uint32_t)f->bmax << f->bs;
		if (!(all & 0xff000000u)) { c.n = 3; c.off = f->be ? 1 : 0; }        /* low 3 bytes */
		else if (!(all & 0xffu)) { c.n = 3; c.off = f->be ? 0 : 1; }      /* high 3 bytes */
	}
	return c;
}

/* client pixel value -> its bytes in the client's byte order (b[4]) */
static inline void pix_bytes(const struct pixfmt *f, uint32_t c, uint8_t b[4])
{
	uint32_t B = f->bpp / 8u;
	for (uint32_t i = 0; i < B; i++)
		b[i] = (uint8_t)(c >> (8 * (f->be ? B - 1 - i : i)));
}

static inline void zb_cpixel(struct umdisp_vnc *v, struct cpx cp, uint32_t c)
{
	uint8_t b[4];
	pix_bytes(&v->pf, c, b);
	if (zb_reserve(v, cp.n) == 0) {
		memcpy(v->zb + v->zb_len, b + cp.off, cp.n);
		v->zb_len += cp.n;
	}
}

static inline void zb_runlen(struct umdisp_vnc *v, uint32_t len)
{
	for (len--; len >= 255; len -= 255)
		zb8(v, 255);
	zb8(v, (uint8_t)len);
}

/* one tile of client pixel values t[w*h]: the smallest of solid / packed palette / palette RLE / plain RLE / raw */
static void zrle_tile(struct umdisp_vnc *v, struct cpx cp, const uint32_t *t, uint32_t w, uint32_t h)
{
	uint32_t pal[128], np = 0, n = w * h;
	uint8_t idx_of[ZRLE_TILE * ZRLE_TILE];
	/* palette (up to 127 colours; 128 = too many) with a small open-addressing hash */
	uint32_t hk[256];
	uint8_t hv[256];
	memset(hv, 0xff, sizeof(hv));
	uint32_t runs = 0, runbytes = 0, prun = 0;
	for (uint32_t i = 0; i < n; i++) {
		uint32_t c = t[i];
		if (i == 0 || c != t[i - 1]) {
			runs++;
			prun = 1;
		} else {
			prun++;
			if (prun % 255 == 1 && prun > 1)
				runbytes++;   /* each further 255 pixels of a run need another length byte */
		}
		if (np <= 127) {
			uint32_t k = (c * 2654435761u) >> 24;
			while (hv[k] != 0xff && hk[k] != c)
				k = (k + 1) & 255;
			if (hv[k] == 0xff) {
				if (np < 127) { hk[k] = c; hv[k] = (uint8_t)np; pal[np] = c; }
				np++;
			}
			if (np <= 127)
				idx_of[i] = hv[k];
		}
	}
	if (np == 1) {
		zb8(v, 1);
		zb_cpixel(v, cp, t[0]);
		return;
	}
	uint64_t sz_raw = (uint64_t)n * cp.n;
	uint64_t sz_rle = (uint64_t)runs * (cp.n + 1) + runbytes;        /* plain RLE: cpixel + length per run */
	uint64_t sz_pack = ~0ull, sz_prle = ~0ull;
	if (np <= 16) {
		uint32_t bits = np <= 2 ? 1 : np <= 4 ? 2 : 4;
		sz_pack = (uint64_t)np * cp.n + (uint64_t)h * ((w * bits + 7) / 8);
	}
	if (np <= 127)
		sz_prle = (uint64_t)np * cp.n + runs + runs + runbytes;     /* upper bound: every run as index + length */
	uint64_t best = sz_raw;
	int kind = 0;
	if (sz_rle < best) { best = sz_rle; kind = 128; }
	if (sz_pack < best) { best = sz_pack; kind = 2; }
	if (sz_prle < best) { best = sz_prle; kind = 130; }
	if (zb_reserve(v, (size_t)best + 1 + n))
		return;
	if (kind == 0) {
		zb8(v, 0);
		for (uint32_t i = 0; i < n; i++)
			zb_cpixel(v, cp, t[i]);
	} else if (kind == 2) {
		uint32_t bits = np <= 2 ? 1 : np <= 4 ? 2 : 4;
		zb8(v, (uint8_t)np);
		for (uint32_t i = 0; i < np; i++)
			zb_cpixel(v, cp, pal[i]);
		for (uint32_t j = 0; j < h; j++) {
			uint32_t acc = 0, nb = 0;
			for (uint32_t i = 0; i < w; i++) {
				acc = acc << bits | idx_of[j * w + i];
				nb += bits;
				if (nb == 8) { zb8(v, (uint8_t)acc); acc = 0; nb = 0; }
			}
			if (nb)
				zb8(v, (uint8_t)(acc << (8 - nb)));
		}
	} else if (kind == 128) {
		zb8(v, 128);
		for (uint32_t i = 0; i < n;) {
			uint32_t e = i + 1;
			while (e < n && t[e] == t[i])
				e++;
			zb_cpixel(v, cp, t[i]);
			zb_runlen(v, e - i);
			i = e;
		}
	} else {
		zb8(v, (uint8_t)(128 + np));
		for (uint32_t i = 0; i < np; i++)
			zb_cpixel(v, cp, pal[i]);
		for (uint32_t i = 0; i < n;) {
			uint32_t e = i + 1;
			while (e < n && t[e] == t[i])
				e++;
			if (e - i == 1) {
				zb8(v, idx_of[i]);
			} else {
				zb8(v, (uint8_t)(idx_of[i] | 128));
				zb_runlen(v, e - i);
			}
			i = e;
		}
	}
}

/* returns 0, or -1 (zlib failed: the caller sends the rectangle another way) */
/* side = 1: the AB level-1 stream (no stats except its deflate time) */
static int enc_zrle(struct umdisp_vnc *v, const struct umdisp_vnc_src *s, uint32_t x, uint32_t y, uint32_t w,
                    uint32_t h, uint32_t *strip, int side)
{
	z_stream *zs = side ? &v->zs1 : &v->zs;
	int *ok = side ? &v->zs1_ok : &v->zs_ok;
	if (!*ok) {
		memset(zs, 0, sizeof(*zs));
		if (ZL.init2(zs, side ? 1 : v->zlevel, Z_DEFLATED, 15, 8, Z_DEFAULT_STRATEGY, ZLIB_VERSION,
		             (int)sizeof(z_stream)) != Z_OK)
			return -1;
		*ok = 1;
	}
	struct cpx cp = cpixel_layout(&v->pf);
	v->zb_len = 0;
	uint32_t tile[ZRLE_TILE * ZRLE_TILE];
	for (uint32_t ty = 0; ty < h; ty += ZRLE_TILE) {
		uint32_t th = h - ty < ZRLE_TILE ? h - ty : ZRLE_TILE;
		for (uint32_t j = 0; j < th; j++)
			s->row(s->ctx, y + ty + j, x, w, strip + (size_t)j * w);
		for (uint32_t tx = 0; tx < w; tx += ZRLE_TILE) {
			uint32_t tw = w - tx < ZRLE_TILE ? w - tx : ZRLE_TILE;
			for (uint32_t j = 0; j < th; j++) {
				const uint32_t *r = strip + (size_t)j * w + tx;
				uint32_t *o = tile + j * tw;
				if (v->native)
					for (uint32_t i = 0; i < tw; i++) o[i] = r[i] & 0xffffff;
				else
					for (uint32_t i = 0; i < tw; i++) o[i] = conv(&v->pf, r[i]);
			}
			zrle_tile(v, cp, tile, tw, th);
		}
	}
	rect_header(v, x, y, w, h, ENC_ZRLE);
	size_t lenpos = v->out_len;
	put32(v, 0);
	if (v->out_len != lenpos + 4)
		return -1;
	zs->next_in = v->zb;
	zs->avail_in = (uInt)v->zb_len;
	size_t start = v->out_len;
	uint64_t d0 = v->ab ? thr_ns() : 0;
	for (;;) {
		if (out_reserve(v, 65536))
			return -1;
		zs->next_out = v->out + v->out_len;
		zs->avail_out = (uInt)(v->out_cap - v->out_len);
		int r = ZL.deflate(zs, Z_SYNC_FLUSH);
		v->out_len = (size_t)(zs->next_out - v->out);
		if (r != Z_OK && r != Z_BUF_ERROR)
			return -1;
		if (zs->avail_in == 0 && zs->avail_out > 0)
			break;
	}
	if (v->ab)
		*(side ? &v->c_z1_def_ns : &v->c_def_ns) += thr_ns() - d0;
	uint32_t zl = (uint32_t)(v->out_len - start);
	uint8_t *L = v->out + lenpos;
	L[0] = (uint8_t)(zl >> 24); L[1] = (uint8_t)(zl >> 16); L[2] = (uint8_t)(zl >> 8); L[3] = (uint8_t)zl;
	if (!side) {
		v->zin += v->zb_len;
		v->zout += zl;
	}
	return 0;
}

/* Cursor pseudo-encoding: the client draws it at its own pointer; mask bit = alpha >= 128 */
static void enc_cursor(struct umdisp_vnc *v, const struct umdisp_vnc_src *s)
{
	uint32_t w = s->cursor_on ? s->cw : 1, h = s->cursor_on ? s->ch : 1;
	int32_t hx = 0, hy = 0;
	if (s->cursor_on) {   /* hot spot: where the pointer we injected sits inside the guest's cursor image */
		hx = v->px - s->cx;
		hy = v->py - s->cy;
		if (hx < 0 || hx >= (int32_t)w) hx = 0;
		if (hy < 0 || hy >= (int32_t)h) hy = 0;
	}
	rect_header(v, (uint32_t)hx, (uint32_t)hy, w, h, ENC_CURSOR);
	uint32_t row[UMDISP_CURSOR_MAX];
	for (uint32_t j = 0; j < h; j++) {
		for (uint32_t i = 0; i < w; i++) {
			uint32_t p = s->cursor_on ? s->cur[(size_t)j * s->cstride + i] : 0, a = p >> 24;
			uint32_t r = (p >> 16) & 0xff, g = (p >> 8) & 0xff, b = p & 0xff;
			if (a && a < 255) {   /* premultiplied -> straight */
				r = r * 255 / a; g = g * 255 / a; b = b * 255 / a;
				r = r > 255 ? 255 : r; g = g > 255 ? 255 : g; b = b > 255 ? 255 : b;
			}
			row[i] = r << 16 | g << 8 | b;
		}
		put_pixels(v, row, w);
	}
	uint32_t mb = (w + 7) / 8;
	for (uint32_t j = 0; j < h; j++) {
		uint8_t m[UMDISP_CURSOR_MAX / 8] = { 0 };
		for (uint32_t i = 0; s->cursor_on && i < w; i++)
			if ((s->cur[(size_t)j * s->cstride + i] >> 24) >= 128)
				m[i / 8] |= (uint8_t)(0x80 >> (i % 8));
		put(v, m, mb);
	}
}

/* ---------------- vsync-thread side ---------------- */

int umdisp_vnc_ready(struct umdisp_vnc *v, uint32_t W, uint32_t H, int *full, int *cursor_pseudo)
{
	pthread_mutex_lock(&v->mu);
	v->W = W;
	v->H = H;
	int ok = v->cfd >= 0 && v->state == ST_NORMAL && v->req && v->out_off >= v->out_len;
	*full = v->req_full || v->new_client || W != v->fbw || H != v->fbh || (v->ext_desk && v->rs_reply >= 0);
	*cursor_pseudo = v->cursor_ok;
	pthread_mutex_unlock(&v->mu);
	return ok;
}

int umdisp_vnc_connected(struct umdisp_vnc *v)
{
	if (!v)
		return 0;
	pthread_mutex_lock(&v->mu);
	int on = v->cfd >= 0 && v->state == ST_NORMAL;
	pthread_mutex_unlock(&v->mu);
	return on;
}

int umdisp_vnc_update(struct umdisp_vnc *v, const struct umdisp_vnc_src *s, const struct umdisp_rect *r, uint32_t n)
{
	pthread_mutex_lock(&v->mu);
	if (v->cfd < 0 || v->state != ST_NORMAL || !v->req || v->out_off < v->out_len) {
		pthread_mutex_unlock(&v->mu);
		return 0;
	}
	v->out_len = v->out_off = 0;
	int resize = (s->W != v->fbw || s->H != v->fbh) && (v->desksize_ok || v->ext_desk);
	if (resize) {
		v->fbw = s->W;
		v->fbh = s->H;
	}
	/* ExtendedDesktopSize: the first layout, a size change, or a SetDesktopSize result (reason 1, status rs_reply) */
	int xd = v->ext_desk && (resize || !v->ext_desk_sent || v->rs_reply >= 0);
	int cur = v->cursor_ok && (v->new_client || s->cur_hash != v->cur_hash);
	/* clip to what the client knows (a client without DesktopSize keeps its first size) */
	struct umdisp_rect c[UMDISP_VNC_MAX_RECTS];
	uint32_t nc = 0;
	for (uint32_t i = 0; i < n && nc < UMDISP_VNC_MAX_RECTS; i++) {
		struct umdisp_rect q = r[i];
		if (q.x0 < 0) q.x0 = 0;
		if (q.y0 < 0) q.y0 = 0;
		if (q.x1 > (int32_t)v->fbw) q.x1 = (int32_t)v->fbw;
		if (q.y1 > (int32_t)v->fbh) q.y1 = (int32_t)v->fbh;
		if (q.x1 > (int32_t)s->W) q.x1 = (int32_t)s->W;
		if (q.y1 > (int32_t)s->H) q.y1 = (int32_t)s->H;
		if (q.x1 > q.x0 && q.y1 > q.y0)
			c[nc++] = q;
	}
	uint32_t total = nc + (uint32_t)(resize && !xd) + (uint32_t)xd + (uint32_t)cur;
	if (!total) {
		pthread_mutex_unlock(&v->mu);
		return 0;   /* nothing new: the request stays pending */
	}
	put8(v, 0);   /* FramebufferUpdate */
	put8(v, 0);
	put16(v, (uint16_t)total);
	if (xd) {
		/* reason (x): 1 answers this client's SetDesktopSize, 0 the server's own change; status (y) */
		uint32_t reason = v->rs_reply >= 0 ? 1 : 0, status = v->rs_reply >= 0 ? (uint32_t)v->rs_reply : 0;
		rect_header(v, reason, status, v->fbw, v->fbh, ENC_EXTDESK);
		put8(v, 1);              /* one screen */
		put8(v, 0); put16(v, 0);
		put32(v, 0);             /* id */
		put16(v, 0); put16(v, 0); put16(v, (uint16_t)v->fbw); put16(v, (uint16_t)v->fbh);
		put32(v, 0);             /* flags */
		v->ext_desk_sent = 1;
		v->rs_reply = -1;
	} else if (resize) {
		rect_header(v, 0, 0, v->fbw, v->fbh, ENC_DESKTOPSIZE);
	}
	if (cur) {
		enc_cursor(v, s);
		v->cur_hash = s->cur_hash;
	}
	uint32_t maxw = 0;
	for (uint32_t i = 0; i < nc; i++)
		if ((uint32_t)(c[i].x1 - c[i].x0) > maxw)
			maxw = (uint32_t)(c[i].x1 - c[i].x0);
	uint32_t *tmp = maxw ? malloc((size_t)maxw * (v->enc == ENC_ZRLE ? ZRLE_TILE : 16) * 4) : NULL;
	uint64_t t0 = thr_ns();
	size_t len0 = v->out_len;
	for (uint32_t i = 0; i < nc && tmp; i++) {
		uint32_t x = (uint32_t)c[i].x0, y = (uint32_t)c[i].y0, w = (uint32_t)(c[i].x1 - c[i].x0),
		         h = (uint32_t)(c[i].y1 - c[i].y0);
		size_t mark = v->out_len;
		if (v->enc == ENC_ZRLE && enc_zrle(v, s, x, y, w, h, tmp, 0) == 0)
			continue;
		if (v->enc == ENC_ZRLE) {          /* zlib failed: this and later rects as Raw (its stream is unusable now) */
			v->out_len = mark;
			zs_end(v);
			v->enc = ENC_RAW;
		}
		if (v->enc == ENC_HEXTILE)
			enc_hextile(v, s, x, y, w, h, tmp);
		else
			enc_raw(v, s, x, y, w, h, tmp);
	}
	uint64_t t1 = thr_ns();
	v->c_updates++;
	v->c_sent += v->out_len - len0;
	v->c_ns += t1 - t0;
	for (uint32_t i = 0; i < nc; i++)
		v->c_px += (uint64_t)(c[i].x1 - c[i].x0) * (uint64_t)(c[i].y1 - c[i].y0);
	if (v->ab && v->enc == ENC_ZRLE && tmp) {   /* the same rects as Hextile, Raw, ZRLE level 1, into a side buffer */
		uint8_t *o = v->out;
		size_t ol = v->out_len, oc = v->out_cap;
		uint64_t sizes[3];
		for (int k = 0; k < 3; k++) {
			v->out = NULL;
			v->out_len = v->out_cap = 0;
			uint64_t a = thr_ns();
			for (uint32_t i = 0; i < nc; i++) {
				uint32_t x = (uint32_t)c[i].x0, y = (uint32_t)c[i].y0, w = (uint32_t)(c[i].x1 - c[i].x0),
				         h = (uint32_t)(c[i].y1 - c[i].y0);
				if (k == 0)
					enc_hextile(v, s, x, y, w, h, tmp);
				else if (k == 1)
					enc_raw(v, s, x, y, w, h, tmp);
				else if (enc_zrle(v, s, x, y, w, h, tmp, 1))
					break;
			}
			if (k == 0)
				v->c_hex_ns += thr_ns() - a;
			if (k == 2)
				v->c_z1_ns += thr_ns() - a;
			sizes[k] = v->out_len;
			free(v->out);
		}
		v->out = o;
		v->out_len = ol;
		v->out_cap = oc;
		v->c_hex += sizes[0];
		v->c_raw += sizes[1];
		v->c_z1 += sizes[2];
	}
	if (v->c_updates == 1) {
		v->f_sent = v->c_sent;
		v->f_hex = v->c_hex;
		v->f_z1 = v->c_z1;
	}
	free(tmp);
	v->req = v->req_full = v->new_client = 0;
	v->updates++;
	v->rects += total;
	pthread_mutex_unlock(&v->mu);
	wake(v);
	return 1;
}

void umdisp_vnc_set_input(struct umdisp_vnc *v, struct umin_dev *in)
{
	if (!v)
		return;
	pthread_mutex_lock(&v->mu);
	v->input = in;
	pthread_mutex_unlock(&v->mu);
}

void umdisp_vnc_zstats(struct umdisp_vnc *v, uint64_t *zin, uint64_t *zout)
{
	pthread_mutex_lock(&v->mu);
	*zin = v->zin; *zout = v->zout;
	pthread_mutex_unlock(&v->mu);
}

void umdisp_vnc_stats(struct umdisp_vnc *v, uint64_t *updates, uint64_t *bytes, uint64_t *rects, uint64_t *clients)
{
	pthread_mutex_lock(&v->mu);
	*updates = v->updates; *bytes = v->bytes; *rects = v->rects; *clients = v->clients;
	pthread_mutex_unlock(&v->mu);
}

/* ---------------- input ---------------- */

static uint64_t mono_ns(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static void ev(struct umdisp_vnc *v, uint16_t type, uint32_t code, int32_t value, int32_t x, int32_t y)
{
	if (!v->input)
		return;
	struct umin_event e = { .type = type, .code = code, .value = value, .x = x, .y = y, .time_ns = mono_ns() };
	umin_push(v->input, &e);
}

static void hid_key(struct umdisp_vnc *v, uint32_t usage, int down)
{
	if (usage < 256) {
		if (down) v->held[usage / 32] |= 1u << (usage % 32);
		else v->held[usage / 32] &= ~(1u << (usage % 32));
	}
	ev(v, UMIN_EV_KEY, 0x07u << 16 | usage, down, 0, 0);
	ev(v, UMIN_EV_SYNC, 0, 0, 0, 0);
}

/* X11 keysym -> HID keyboard usage (page 7); *shift = the US layout needs Shift for this symbol */
static uint32_t keysym_usage(uint32_t ks, int *shift)
{
	static const char un[] = "-=[]\\;'`,./", sh[] = "_+{}|:\"~<>?", num_sh[] = ")!@#$%^&*(";
	static const uint8_t pu[] = { 0x2d, 0x2e, 0x2f, 0x30, 0x31, 0x33, 0x34, 0x35, 0x36, 0x37, 0x38 };
	*shift = 0;
	if (ks >= 'a' && ks <= 'z') return 0x04 + (ks - 'a');
	if (ks >= 'A' && ks <= 'Z') { *shift = 1; return 0x04 + (ks - 'A'); }
	if (ks >= '1' && ks <= '9') return 0x1e + (ks - '1');
	if (ks == '0') return 0x27;
	if (ks == ' ') return 0x2c;
	if (ks > ' ' && ks < 0x7f) {
		const char *p;
		if ((p = memchr(num_sh, (int)ks, sizeof(num_sh) - 1))) { *shift = 1; return p == num_sh ? 0x27 : 0x1e + (uint32_t)(p - num_sh - 1); }
		if ((p = memchr(un, (int)ks, sizeof(un) - 1))) return pu[p - un];
		if ((p = memchr(sh, (int)ks, sizeof(sh) - 1))) { *shift = 1; return pu[p - sh]; }
		return 0;
	}
	if (ks >= 0xffbe && ks <= 0xffc9) return 0x3a + (ks - 0xffbe);       /* F1-F12 */
	if (ks >= 0xffb0 && ks <= 0xffb9) return ks == 0xffb0 ? 0x62 : 0x59 + (ks - 0xffb1);   /* KP 0-9 */
	switch (ks) {
	case 0xff08: return 0x2a;   /* BackSpace */
	case 0xff09: case 0xfe20: return 0x2b;   /* Tab, ISO_Left_Tab */
	case 0xff0d: return 0x28;   /* Return */
	case 0xff1b: return 0x29;   /* Escape */
	case 0xffff: return 0x4c;   /* Delete (forward) */
	case 0xff50: return 0x4a;   /* Home */
	case 0xff51: return 0x50;   /* Left */
	case 0xff52: return 0x52;   /* Up */
	case 0xff53: return 0x4f;   /* Right */
	case 0xff54: return 0x51;   /* Down */
	case 0xff55: return 0x4b;   /* Page_Up */
	case 0xff56: return 0x4e;   /* Page_Down */
	case 0xff57: return 0x4d;   /* End */
	case 0xff63: return 0x49;   /* Insert */
	case 0xff8d: return 0x58;   /* KP_Enter */
	case 0xffaa: return 0x55;   /* KP_Multiply */
	case 0xffab: return 0x57;   /* KP_Add */
	case 0xffad: return 0x56;   /* KP_Subtract */
	case 0xffae: return 0x63;   /* KP_Decimal */
	case 0xffaf: return 0x54;   /* KP_Divide */
	case 0xffbd: return 0x67;   /* KP_Equal */
	case 0xffe1: return 0xe1;   /* Shift_L */
	case 0xffe2: return 0xe5;   /* Shift_R */
	case 0xffe3: return 0xe0;   /* Control_L */
	case 0xffe4: return 0xe4;   /* Control_R */
	case 0xffe7: case 0xffeb: return 0xe3;   /* Meta_L, Super_L -> Command (left GUI) */
	case 0xffe8: case 0xffec: return 0xe7;   /* Meta_R, Super_R -> right GUI */
	case 0xffe9: return 0xe2;   /* Alt_L -> Option */
	case 0xffea: return 0xe6;   /* Alt_R -> right Option */
	default: return 0;
	}
}

/* character -> macOS US layout: Option chord (dead 0) or Option dead key + base key; shift for the final key */
struct compose { uint16_t cp; uint8_t dead, key, shift; };
#define U_A 0x04
#define UK(c) (uint8_t)(U_A + ((c) - 'a'))
static const struct compose compose_tab[] = {
	{ 0xdf, 0, UK('s'), 0 }, { 0xe5, 0, UK('a'), 0 }, { 0xc5, 0, UK('a'), 1 }, { 0xe6, 0, 0x34, 0 },
	{ 0xc6, 0, 0x34, 1 }, { 0xf8, 0, UK('o'), 0 }, { 0xd8, 0, UK('o'), 1 }, { 0xe7, 0, UK('c'), 0 },
	{ 0xc7, 0, UK('c'), 1 }, { 0x153, 0, UK('q'), 0 }, { 0x152, 0, UK('q'), 1 }, { 0xa3, 0, 0x20, 0 },
	{ 0x20ac, 0, 0x1f, 1 }, { 0xa5, 0, UK('y'), 0 }, { 0xa9, 0, UK('g'), 0 }, { 0xae, 0, UK('r'), 0 },
	{ 0xb0, 0, 0x25, 1 }, { 0xa7, 0, 0x23, 0 }, { 0xbf, 0, 0x38, 1 }, { 0xa1, 0, 0x1e, 0 }, { 0xab, 0, 0x31, 0 },
	{ 0xbb, 0, 0x31, 1 }, { 0xb5, 0, UK('m'), 0 }, { 0xac, 0, UK('l'), 0 }, { 0xb1, 0, 0x2e, 1 },
	{ 0xf7, 0, 0x38, 0 }, { 0xa2, 0, 0x21, 0 }, { 0xb6, 0, 0x24, 0 }, { 0x2013, 0, 0x2d, 0 },
	{ 0x2014, 0, 0x2d, 1 }, { 0x2122, 0, 0x1f, 0 }, { 0x2022, 0, 0x25, 0 }, { 0xa0, 0, 0x2c, 0 },
	{ 0xaa, 0, 0x26, 0 }, { 0xba, 0, 0x27, 0 },
};
/* dead keys: acute Option+e, grave Option+`, circumflex Option+i, diaeresis Option+u, tilde Option+n */
static const struct { uint8_t dead; const char *base; uint8_t cp[6]; } dead_tab[] = {
	{ UK('e'), "aeiou", { 0xe1, 0xe9, 0xed, 0xf3, 0xfa } },
	{ 0x35,    "aeiou", { 0xe0, 0xe8, 0xec, 0xf2, 0xf9 } },
	{ UK('i'), "aeiou", { 0xe2, 0xea, 0xee, 0xf4, 0xfb } },
	{ UK('u'), "aeiouy", { 0xe4, 0xeb, 0xef, 0xf6, 0xfc, 0xff } },
	{ UK('n'), "ano",   { 0xe3, 0xf1, 0xf5 } },
};

static int compose_lookup(uint32_t cp, struct compose *out)
{
	for (size_t i = 0; i < sizeof(compose_tab) / sizeof(compose_tab[0]); i++)
		if (compose_tab[i].cp == cp) { *out = compose_tab[i]; return 1; }
	for (size_t d = 0; d < sizeof(dead_tab) / sizeof(dead_tab[0]); d++)
		for (size_t k = 0; dead_tab[d].base[k]; k++) {
			uint32_t lo = dead_tab[d].cp[k];
			if (cp == lo || (cp == lo - 0x20 && lo != 0xff)) {   /* upper case: Latin-1 is 0x20 below (no Y diaeresis) */
				*out = (struct compose){ (uint16_t)cp, dead_tab[d].dead, UK(dead_tab[d].base[k]), cp != lo };
				return 1;
			}
		}
	return 0;
}

/* keysym -> Unicode code point for the composed set (0: not a character keysym) */
static uint32_t keysym_cp(uint32_t ks)
{
	if (ks >= 0xa0 && ks <= 0xff) return ks;
	if ((ks & 0xff000000u) == 0x01000000u) return ks & 0xffffff;
	switch (ks) {
	case 0x20ac: return 0x20ac;  /* EuroSign */
	case 0x13bd: return 0x153;   /* oe */
	case 0x13bc: return 0x152;   /* OE */
	case 0xaa9: return 0x2014;   /* emdash */
	case 0xaaa: return 0x2013;   /* endash */
	case 0xac9: return 0x2122;   /* trademark */
	case 0xae6: return 0x2022;   /* enfilledcircbullet */
	default: return 0;
	}
}

/* press and release `usage` with Shift and Option exactly as given, whatever the client holds; then restore */
static void chord(struct umdisp_vnc *v, uint32_t usage, int shift, int option)
{
	static const uint8_t su[2] = { 0xe1, 0xe5 }, ou[2] = { 0xe2, 0xe6 };
	for (int b = 0; b < 2; b++) {
		if (!shift && (v->shift >> b & 1)) hid_key(v, su[b], 0);
		if (!option && (v->alt >> b & 1)) hid_key(v, ou[b], 0);
	}
	if (shift && !v->shift) hid_key(v, 0xe1, 1);
	if (option && !v->alt) hid_key(v, 0xe2, 1);
	hid_key(v, usage, 1);
	hid_key(v, usage, 0);
	if (option && !v->alt) hid_key(v, 0xe2, 0);
	if (shift && !v->shift) hid_key(v, 0xe1, 0);
	for (int b = 0; b < 2; b++) {
		if (!shift && (v->shift >> b & 1)) hid_key(v, su[b], 1);
		if (!option && (v->alt >> b & 1)) hid_key(v, ou[b], 1);
	}
}

static void key_event(struct umdisp_vnc *v, int down, uint32_t ks)
{
	v->keys++;
	if (ks == 0xfe03 || ks == 0xff7e || ks == 0xffe5)
		return;   /* AltGr, Mode_switch, Caps_Lock: the client's layout already applied them to the keysyms */
	uint32_t cp = keysym_cp(ks);
	struct compose cm;
	if (cp && compose_lookup(cp, &cm)) {
		if (down && !v->cmdctl) {    /* the whole sequence at key-down (no auto-repeat for these) */
			if (cm.dead) {
				chord(v, cm.dead, 0, 1);
				chord(v, cm.key, cm.shift, 0);
			} else {
				chord(v, cm.key, cm.shift, 1);
			}
		}
		return;
	}
	int need;
	uint32_t u = keysym_usage(ks, &need);
	if (!u)
		return;
	int bit = 0, *mod = NULL;
	switch (u) {
	case 0xe1: case 0xe5: mod = &v->shift; bit = u == 0xe1 ? 1 : 2; break;
	case 0xe2: case 0xe6: mod = &v->alt; bit = u == 0xe2 ? 1 : 2; break;
	case 0xe0: case 0xe4: mod = &v->cmdctl; bit = u == 0xe0 ? 1 : 2; break;
	case 0xe3: case 0xe7: mod = &v->cmdctl; bit = u == 0xe3 ? 4 : 8; break;
	}
	if (mod) {
		*mod = down ? *mod | bit : *mod & ~bit;
		hid_key(v, u, down);
		return;
	}
	/* a printable character: Shift as the US layout needs it. Added when the client does not hold it; lifted when
	   the client holds it for its own layout (not under Command/Control: Cmd+Shift+key shortcuts stay as sent) */
	int printable = ks >= 0x20 && ks < 0x7f;
	int add = down && printable && need && !v->shift;
	int lift = down && printable && !need && v->shift && !v->cmdctl;
	if (add)
		hid_key(v, 0xe1, 1);
	if (lift) {
		if (v->shift & 1) hid_key(v, 0xe1, 0);
		if (v->shift & 2) hid_key(v, 0xe5, 0);
	}
	hid_key(v, u, down);
	if (add)
		hid_key(v, 0xe1, 0);
	if (lift) {
		if (v->shift & 1) hid_key(v, 0xe1, 1);
		if (v->shift & 2) hid_key(v, 0xe5, 1);
	}
}

static void pointer_event(struct umdisp_vnc *v, uint8_t mask, uint16_t x, uint16_t y)
{
	v->ptrs++;
	if ((int32_t)x != v->px || (int32_t)y != v->py) {
		v->px = x;
		v->py = y;
		ev(v, UMIN_EV_ABS, 0, 0, x, y);
	}
	static const uint8_t bit_btn[3] = { 0, 2, 1 };   /* RFB 1 left, 2 middle, 3 right -> HID index */
	for (int i = 0; i < 3; i++)
		if ((mask ^ v->buttons) & (1u << i))
			ev(v, UMIN_EV_BUTTON, bit_btn[i], (mask >> i) & 1, 0, 0);
	/* wheel: buttons 4/5 (up/down) and 6/7 (left/right), one notch per press */
	if ((mask & 0x08) && !(v->buttons & 0x08)) ev(v, UMIN_EV_SCROLL, 0, 0, 0, 120);
	if ((mask & 0x10) && !(v->buttons & 0x10)) ev(v, UMIN_EV_SCROLL, 0, 0, 0, -120);
	if ((mask & 0x20) && !(v->buttons & 0x20)) ev(v, UMIN_EV_SCROLL, 0, 0, -120, 0);
	if ((mask & 0x40) && !(v->buttons & 0x40)) ev(v, UMIN_EV_SCROLL, 0, 0, 120, 0);
	v->buttons = mask;
	ev(v, UMIN_EV_SYNC, 0, 0, 0, 0);
}

/* ---------------- clipboard (v->mu held) ---------------- */

static uint32_t be32(const uint8_t *p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }

/* length of the well-formed UTF-8 sequence at s (no overlongs, surrogates or code points past U+10FFFF), 0 if not */
static size_t utf8_seq(const uint8_t *s, size_t n, uint32_t *cp)
{
	uint8_t c = s[0];
	size_t l;
	uint32_t v, min;
	if (c < 0x80) { *cp = c; return 1; }
	if (c >= 0xc2 && c <= 0xdf) { l = 2; v = c & 0x1f; min = 0x80; }
	else if (c >= 0xe0 && c <= 0xef) { l = 3; v = c & 0x0f; min = 0x800; }
	else if (c >= 0xf0 && c <= 0xf4) { l = 4; v = c & 0x07; min = 0x10000; }
	else return 0;
	if (n < l)
		return 0;
	for (size_t i = 1; i < l; i++) {
		if ((s[i] & 0xc0) != 0x80)
			return 0;
		v = v << 6 | (s[i] & 0x3f);
	}
	if (v < min || v > 0x10ffff || (v >= 0xd800 && v <= 0xdfff))
		return 0;
	*cp = v;
	return l;
}

/* client text -> the guest's UTF-8: CRLF -> LF, NULs dropped; latin1: every byte is a code point, else UTF-8 with
   each invalid byte replaced by '?'. NULL if the result exceeds UMDISP_CLIP_MAX or memory is short. */
static char *clip_to_guest(const uint8_t *s, size_t n, int latin1, uint32_t *out_len)
{
	char *o = malloc(n ? (latin1 ? 2 * n : n) : 1);
	if (!o)
		return NULL;
	size_t k = 0;
	for (size_t i = 0; i < n;) {
		uint8_t c = s[i];
		uint32_t cp;
		size_t l;
		if (c == 0 || (c == '\r' && i + 1 < n && s[i + 1] == '\n')) {
			i++;
		} else if (c < 0x80) {
			o[k++] = (char)c;
			i++;
		} else if (latin1) {
			o[k++] = (char)(0xc0 | c >> 6);
			o[k++] = (char)(0x80 | (c & 0x3f));
			i++;
		} else if ((l = utf8_seq(s + i, n - i, &cp)) != 0) {
			memcpy(o + k, s + i, l);
			k += l;
			i += l;
		} else {
			o[k++] = '?';
			i++;
		}
	}
	if (k > UMDISP_CLIP_MAX) {
		free(o);
		return NULL;
	}
	*out_len = (uint32_t)k;
	return o;
}

static void clip_deliver(struct umdisp_vnc *v, char *t, uint32_t n)
{
	if (!t) {
		v->clip_drop++;
		return;
	}
	free(v->clip_in);            /* an older text display.c has not taken yet: the newer one wins */
	v->clip_in = t;
	v->clip_in_len = n;
	v->clip_rx++;
	v->clip_rx_bytes += n;
}

static void cut_header(struct umdisp_vnc *v, int32_t len)
{
	put8(v, 3);                  /* ServerCutText */
	put8(v, 0);
	put16(v, 0);
	put32(v, (uint32_t)len);
}

static void clip_send_caps(struct umdisp_vnc *v)
{
	cut_header(v, -8);
	put32(v, XC_CAPS | XC_REQUEST | XC_PEEK | XC_NOTIFY | XC_PROVIDE | XC_TEXT);
	put32(v, UMDISP_CLIP_MAX);   /* text: the most we take */
}

static void clip_send_flags(struct umdisp_vnc *v, uint32_t flags)
{
	cut_header(v, -4);
	put32(v, flags);
}

/* Extended Clipboard provide: one zlib stream of { u32 size, text with CRLF line ends, NUL } */
static int clip_send_provide(struct umdisp_vnc *v, const char *t, uint32_t n)
{
	size_t lf = 0;
	for (uint32_t i = 0; i < n; i++)
		lf += t[i] == '\n' && (i == 0 || t[i - 1] != '\r');
	size_t rl = 4 + n + lf + 1;
	uint8_t *raw = malloc(rl), *z = NULL;
	if (!raw)
		return -1;
	size_t k = 4;
	for (uint32_t i = 0; i < n; i++) {
		if (t[i] == '\n' && (i == 0 || t[i - 1] != '\r'))
			raw[k++] = '\r';
		raw[k++] = (uint8_t)t[i];
	}
	raw[k++] = 0;
	uint32_t sz = (uint32_t)(k - 4);
	raw[0] = (uint8_t)(sz >> 24); raw[1] = (uint8_t)(sz >> 16); raw[2] = (uint8_t)(sz >> 8); raw[3] = (uint8_t)sz;
	size_t zc = rl + rl / 1000 + 64;
	z_stream zs;
	memset(&zs, 0, sizeof(zs));
	int ok = 0;
	if ((z = malloc(zc)) && ZL.init2(&zs, 6, Z_DEFLATED, 15, 8, Z_DEFAULT_STRATEGY, ZLIB_VERSION, (int)sizeof(zs)) == Z_OK) {
		zs.next_in = raw;
		zs.avail_in = (uInt)k;
		zs.next_out = z;
		zs.avail_out = (uInt)zc;
		ok = ZL.deflate(&zs, Z_FINISH) == Z_STREAM_END;
		size_t zl = zc - zs.avail_out;
		ZL.end(&zs);
		if (ok) {
			cut_header(v, -(int32_t)(4 + zl));
			put32(v, XC_PROVIDE | XC_TEXT);
			put(v, z, zl);
		}
	}
	free(z);
	free(raw);
	return ok ? 0 : -1;
}

/* classic ServerCutText: Latin-1 (code points past U+00FF and invalid bytes become '?') */
static void clip_send_latin1(struct umdisp_vnc *v, const char *t, uint32_t n)
{
	uint8_t *o = malloc(n ? n : 1);
	if (!o)
		return;
	uint32_t k = 0;
	for (uint32_t i = 0; i < n;) {
		uint32_t cp;
		size_t l = utf8_seq((const uint8_t *)t + i, n - i, &cp);
		o[k++] = l && cp <= 0xff ? (uint8_t)cp : '?';
		i += l ? (uint32_t)l : 1;
	}
	cut_header(v, (int32_t)k);
	put(v, o, k);
	free(o);
}

/* Extended Clipboard provide from the client: inflate (bounded) and take the text format, the first one */
static void clip_provide_in(struct umdisp_vnc *v, const uint8_t *z, uint32_t zn)
{
	if (!ZL.iok) {
		v->clip_drop++;
		return;
	}
	uint8_t *o = malloc(CLIP_EXT_MAX);
	if (!o)
		return;
	z_stream zs;
	memset(&zs, 0, sizeof(zs));
	size_t got = 0;
	if (ZL.iinit(&zs, ZLIB_VERSION, (int)sizeof(zs)) == Z_OK) {
		zs.next_in = (Bytef *)(uintptr_t)z;
		zs.avail_in = zn;
		zs.next_out = o;
		zs.avail_out = CLIP_EXT_MAX;
		int r;
		do
			r = ZL.inflate(&zs, Z_NO_FLUSH);
		while (r == Z_OK && zs.avail_out && zs.avail_in);
		got = CLIP_EXT_MAX - zs.avail_out;
		ZL.iend(&zs);
	}
	uint32_t sz = got >= 4 ? be32(o) : 0;
	if (got < 4 || sz > got - 4) {
		v->clip_drop++;          /* short, corrupt or larger than we take */
	} else {
		uint32_t tl = 0;
		char *t = clip_to_guest(o + 4, sz, 0, &tl);
		clip_deliver(v, t, tl);
	}
	free(o);
}

/* a complete ClientCutText payload in v->cut */
static void clip_cut_done(struct umdisp_vnc *v)
{
	uint8_t *b = v->cut;
	uint32_t n = v->cut_need;
	v->cut = NULL;
	v->cut_len = v->cut_need = 0;
	if (!v->cut_ext) {
		uint32_t tl = 0;
		char *t = clip_to_guest(b, n, 1, &tl);
		clip_deliver(v, t, tl);
	} else {
		uint32_t fl = be32(b);
		if (fl & XC_CAPS)
			v->ext_caps = fl;
		else if (fl & XC_REQUEST) {
			if ((fl & XC_TEXT) && v->clip_pend && clip_send_provide(v, v->clip_pend, v->clip_pend_len) == 0) {
				v->clip_tx++;
				v->clip_tx_bytes += v->clip_pend_len;
			}
		} else if (fl & XC_PEEK)
			clip_send_flags(v, XC_NOTIFY | (v->clip_pend ? XC_TEXT : 0));
		else if (fl & XC_NOTIFY) {
			if (fl & XC_TEXT)
				clip_send_flags(v, XC_REQUEST | XC_TEXT);
		} else if ((fl & XC_PROVIDE) && (fl & XC_TEXT))
			clip_provide_in(v, b + 4, n - 4);
	}
	free(b);
}

static void clip_reset(struct umdisp_vnc *v)
{
	free(v->cut);
	free(v->clip_in);
	free(v->clip_pend);
	v->cut = NULL;
	v->clip_in = v->clip_pend = NULL;
	v->cut_len = v->cut_need = v->clip_in_len = v->clip_pend_len = 0;
	v->ext_clip = v->caps_sent = 0;
	v->ext_caps = 0;
	v->clip_rx = v->clip_rx_bytes = v->clip_tx = v->clip_tx_bytes = v->clip_drop = 0;
}

void umdisp_vnc_clip_enable(struct umdisp_vnc *v)
{
	pthread_mutex_lock(&v->mu);
	v->clip_on = 1;
	pthread_mutex_unlock(&v->mu);
}

int umdisp_vnc_clip_poll(struct umdisp_vnc *v, char **text, uint32_t *len)
{
	pthread_mutex_lock(&v->mu);
	int on = v->clip_on && v->cfd >= 0 && v->state == ST_NORMAL;
	*text = v->clip_in;
	*len = v->clip_in_len;
	v->clip_in = NULL;
	v->clip_in_len = 0;
	pthread_mutex_unlock(&v->mu);
	return on;
}

void umdisp_vnc_clip_send(struct umdisp_vnc *v, const char *text, uint32_t len)
{
	if (len > UMDISP_CLIP_MAX)
		return;
	pthread_mutex_lock(&v->mu);
	if (v->clip_on && v->cfd >= 0 && v->state == ST_NORMAL) {
		int sent = 1;
		if (v->ext_clip && (v->ext_caps & (XC_NOTIFY | XC_PROVIDE))) {
			free(v->clip_pend);
			v->clip_pend = malloc(len ? len : 1);
			v->clip_pend_len = v->clip_pend ? len : 0;
			if (v->clip_pend)
				memcpy(v->clip_pend, text, len);
			if (v->ext_caps & XC_NOTIFY) {
				clip_send_flags(v, XC_NOTIFY | XC_TEXT);   /* the client asks for it when it wants it */
				sent = 0;
			} else {
				sent = clip_send_provide(v, text, len) == 0;
			}
		} else {
			clip_send_latin1(v, text, len);
		}
		if (sent) {
			v->clip_tx++;
			v->clip_tx_bytes += len;
		}
		wake(v);
	}
	pthread_mutex_unlock(&v->mu);
}

/* ---------------- client messages (vnc thread, v->mu held) ---------------- */

/* ---------------- resize ---------------- */

static uint64_t mono_ns(void);

void umdisp_vnc_resize_enable(struct umdisp_vnc *v, uint32_t maxw, uint32_t maxh, uint32_t wait_ms)
{
	pthread_mutex_lock(&v->mu);
	v->rs_wait_ns = (uint64_t)(wait_ms ? wait_ms : RS_WAIT_MS) * 1000000ull;
	v->rs_on = maxw >= RS_MIN_W && maxh >= RS_MIN_H;
	v->rs_maxw = maxw & ~7u;
	v->rs_maxh = maxh & ~1u;
	pthread_mutex_unlock(&v->mu);
}

/* SetDesktopSize, parsed and bounds-checked by parse() (v->mu held) */
static void set_desktop_size(struct umdisp_vnc *v, uint32_t w, uint32_t h, uint32_t nscreens)
{
	v->rs_reqs++;
	if (!v->rs_on || !v->ext_desk) {
		v->rs_reply = 1;                         /* resizing is off */
		v->rs_fail++;
		return;
	}
	if (nscreens < 1 || w == 0 || h == 0) {
		v->rs_reply = 3;                         /* invalid layout */
		v->rs_fail++;
		return;
	}
	if (w < RS_MIN_W) w = RS_MIN_W;
	if (h < RS_MIN_H) h = RS_MIN_H;
	if (w > v->rs_maxw) w = v->rs_maxw;
	if (h > v->rs_maxh) h = v->rs_maxh;
	w &= ~7u;
	h &= ~1u;
	v->rs_req_w = w;
	v->rs_req_h = h;
	v->rs_req_ns = mono_ns();
}

/* vsync thread, display lock held (lock order display -> vnc), before umdisp_vnc_ready. 1: offer *w x *h to the
   guest now. Also answers a pending SetDesktopSize once the guest's mode W x H has the size, or times out. */
int umdisp_vnc_resize_poll(struct umdisp_vnc *v, uint32_t W, uint32_t H, uint32_t *w, uint32_t *h)
{
	int r = 0;
	pthread_mutex_lock(&v->mu);
	uint64_t now = mono_ns();
	if (v->cfd >= 0 && v->rs_pend_w) {
		int has = W == v->rs_pend_w && H == v->rs_pend_h;
		if (has && !v->rs_hit_ns)
			v->rs_hit_ns = now;
		else if (!has && v->rs_hit_ns) {
			fprintf(stderr, "umdisplay: vnc: resize to %ux%u: the guest went back to %ux%u after %llu ms\n",
			        v->rs_pend_w, v->rs_pend_h, W, H, (unsigned long long)((now - v->rs_hit_ns) / 1000000));
			v->rs_hit_ns = 0;
		}
		if (has && now - v->rs_hit_ns >= RS_HOLD_NS) {
			uint64_t ms = (v->rs_hit_ns - v->rs_pend_ns) / 1000000;
			fprintf(stderr, "umdisplay: vnc: resize to %ux%u done in %llu ms (and kept 2 s)\n", v->rs_pend_w,
			        v->rs_pend_h, (unsigned long long)ms);
			v->rs_ok++;
			v->rs_ms_sum += ms;
			v->rs_reply = 0;
			v->rs_pend_w = v->rs_pend_h = 0;
			v->rs_hit_ns = 0;
		} else if (!v->rs_hit_ns && now - v->rs_pend_ns > v->rs_wait_ns) {
			/* only while the guest does not have the size: once it takes it, the 2 s hold always runs out
			   (else a mode taken late would be reported as a timeout) */
			fprintf(stderr, "umdisplay: vnc: resize to %ux%u: the guest kept %ux%u (not taken in %llu s)\n", v->rs_pend_w,
			        v->rs_pend_h, W, H, (unsigned long long)(v->rs_wait_ns / 1000000000ull));
			v->rs_fail++;
			v->rs_reply = 2;
			v->rs_pend_w = v->rs_pend_h = 0;
			v->rs_hit_ns = 0;
		}
	}
	if (v->cfd >= 0 && v->rs_req_w && !v->rs_pend_w && now - v->rs_req_ns >= RS_SETTLE_NS) {
		if (v->rs_req_w == W && v->rs_req_h == H) {
			v->rs_reply = 0;                     /* already that size */
			v->rs_ok++;
		} else {
			*w = v->rs_pend_w = v->rs_req_w;
			*h = v->rs_pend_h = v->rs_req_h;
			v->rs_pend_ns = now;
			v->rs_hit_ns = 0;
			r = 1;
		}
		v->rs_req_w = v->rs_req_h = 0;
	}
	pthread_mutex_unlock(&v->mu);
	return r;
}

static void resize_reset(struct umdisp_vnc *v)
{
	v->ext_desk = v->ext_desk_sent = 0;
	v->rs_req_w = v->rs_req_h = v->rs_pend_w = v->rs_pend_h = 0;
	v->rs_reply = -1;
	v->rs_reqs = v->rs_ok = v->rs_fail = v->rs_ms_sum = 0;
}

static void drop_client(struct umdisp_vnc *v, const char *why)
{
	if (v->cfd < 0)
		return;
	static const char *en[] = { "Raw", "Hextile", "ZRLE" };
	fprintf(stderr, "umdisplay: vnc client disconnected (%s): %s, %llu updates, %llu px damaged, %llu B of rects, encode "
	        "%llu us", why, en[v->enc == ENC_ZRLE ? 2 : v->enc == ENC_HEXTILE], (unsigned long long)v->c_updates,
	        (unsigned long long)v->c_px, (unsigned long long)v->c_sent, (unsigned long long)(v->c_ns / 1000));
	if (v->ab && v->c_hex)
		fprintf(stderr, " (deflate %llu us, level %d); same damage as Hextile %llu B (encode %llu us), Raw %llu B, ZRLE "
		        "level 1 %llu B (encode %llu us, deflate %llu us); first update %llu B vs Hextile %llu B, level 1 %llu B",
		        (unsigned long long)(v->c_def_ns / 1000), v->zlevel, (unsigned long long)v->c_hex,
		        (unsigned long long)(v->c_hex_ns / 1000), (unsigned long long)v->c_raw, (unsigned long long)v->c_z1,
		        (unsigned long long)(v->c_z1_ns / 1000), (unsigned long long)(v->c_z1_def_ns / 1000),
		        (unsigned long long)v->f_sent, (unsigned long long)v->f_hex, (unsigned long long)v->f_z1);
	if (v->clip_rx || v->clip_tx || v->clip_drop)
		fprintf(stderr, "; clipboard %llu in (%llu B), %llu out (%llu B), %llu dropped%s", (unsigned long long)v->clip_rx,
		        (unsigned long long)v->clip_rx_bytes, (unsigned long long)v->clip_tx,
		        (unsigned long long)v->clip_tx_bytes, (unsigned long long)v->clip_drop,
		        v->ext_clip ? " (Extended Clipboard)" : "");
	if (v->rs_reqs)
		fprintf(stderr, "; resize %llu asked, %llu done (%llu ms average), %llu refused or timed out",
		        (unsigned long long)v->rs_reqs, (unsigned long long)v->rs_ok,
		        (unsigned long long)(v->rs_ok ? v->rs_ms_sum / v->rs_ok : 0), (unsigned long long)v->rs_fail);
	fprintf(stderr, "\n");
	close(v->cfd);
	v->cfd = -1;
	clip_reset(v);
	resize_reset(v);
	v->state = ST_NONE;
	int held = 0;
	for (int i = 0; i < 8; i++)
		held |= v->held[i] != 0;
	/* nothing stays pressed in the guest: a letter key left down would auto-repeat there forever */
	if (v->input && (v->buttons || v->shift || v->alt || v->cmdctl || held)) {
		ev(v, UMIN_EV_RESET, 0, 0, 0, 0);
		ev(v, UMIN_EV_SYNC, 0, 0, 0, 0);
	}
	v->buttons = 0;
	v->shift = v->alt = v->cmdctl = 0;
	memset(v->held, 0, sizeof(v->held));
}

static void server_init(struct umdisp_vnc *v)
{
	v->fbw = v->W ? v->W : 1280;
	v->fbh = v->H ? v->H : 800;
	put16(v, (uint16_t)v->fbw);
	put16(v, (uint16_t)v->fbh);
	put_pf(v, &server_pf);
	put32(v, sizeof(VNC_NAME) - 1);
	put(v, VNC_NAME, sizeof(VNC_NAME) - 1);
	v->state = ST_NORMAL;
	v->new_client = 1;
	v->cur_hash = 0;
}

static int pf_valid(const struct pixfmt *f)
{
	return f->tc && (f->bpp == 8 || f->bpp == 16 || f->bpp == 32) && f->rmax && f->gmax && f->bmax &&
	       f->rs < f->bpp && f->gs < f->bpp && f->bs < f->bpp;
}

/* parse as many complete messages as the buffer holds; returns bytes consumed or -1 (protocol error) */
static long parse(struct umdisp_vnc *v, const uint8_t *b, size_t n)
{
	size_t used = 0;
	while (used < n) {
		const uint8_t *p = b + used;
		size_t left = n - used;
		if (v->skip) {
			size_t k = left < v->skip ? left : (size_t)v->skip;
			v->skip -= k;
			used += k;
			continue;
		}
		if (v->cut) {             /* ClientCutText payload: straight into its own buffer, not v->in */
			size_t k = left < (size_t)(v->cut_need - v->cut_len) ? left : (size_t)(v->cut_need - v->cut_len);
			memcpy(v->cut + v->cut_len, p, k);
			v->cut_len += (uint32_t)k;
			used += k;
			if (v->cut_len == v->cut_need)
				clip_cut_done(v);
			continue;
		}
		switch (v->state) {
		case ST_VERSION: {
			if (left < 12)
				return (long)used;
			if (memcmp(p, "RFB 003.", 8) || p[11] != '\n')
				return -1;
			int minor = (p[8] - '0') * 100 + (p[9] - '0') * 10 + (p[10] - '0');
			v->minor = minor >= 8 ? 8 : minor >= 7 ? 7 : 3;
			used += 12;
			if (v->minor == 3) {
				put32(v, 1);   /* security type None (see the header: the socket permission is the gate) */
				v->state = ST_CLIENTINIT;
			} else {
				put8(v, 1);    /* one security type: None */
				put8(v, 1);
				v->state = ST_SECTYPE;
			}
			break;
		}
		case ST_SECTYPE:
			if (p[0] != 1)
				return -1;
			used += 1;
			if (v->minor == 8)
				put32(v, 0);   /* SecurityResult OK */
			v->state = ST_CLIENTINIT;
			break;
		case ST_CLIENTINIT:
			used += 1;         /* shared flag: one client at a time anyway */
			server_init(v);
			break;
		case ST_NORMAL:
			switch (p[0]) {
			case 0: {          /* SetPixelFormat */
				if (left < 20)
					return (long)used;
				struct pixfmt f = { p[4], p[5], p[6], p[7], (uint16_t)(p[8] << 8 | p[9]), (uint16_t)(p[10] << 8 | p[11]),
				                    (uint16_t)(p[12] << 8 | p[13]), p[14], p[15], p[16] };
				if (pf_valid(&f)) {
					v->pf = f;
					v->native = f.bpp == 32 && !f.be && f.rmax == 255 && f.gmax == 255 && f.bmax == 255 && f.rs == 16 &&
					            f.gs == 8 && f.bs == 0;
				} else {
					fprintf(stderr, "umdisplay: vnc: colour-map pixel format refused, keeping true colour\n");
				}
				v->new_client = 1;   /* everything again in the new format */
				used += 20;
				break;
			}
			case 2: {          /* SetEncodings */
				if (left < 4)
					return (long)used;
				uint32_t ne = (uint32_t)(p[2] << 8 | p[3]);
				if (left < 4 + (size_t)ne * 4)
					return (long)used;
				int first = -1;
				v->cursor_ok = v->desksize_ok = 0;
				v->ext_clip = 0;
				v->ext_desk = 0;
				for (uint32_t i = 0; i < ne; i++) {
					const uint8_t *q = p + 4 + i * 4;
					int32_t e = (int32_t)((uint32_t)q[0] << 24 | (uint32_t)q[1] << 16 | (uint32_t)q[2] << 8 | q[3]);
					if (e == ENC_CURSOR) v->cursor_ok = 1;
					else if (e == ENC_EXTCLIP) v->ext_clip = v->clip_on && zlib_ready();
					else if (e == ENC_DESKTOPSIZE) v->desksize_ok = 1;
					else if (e == ENC_EXTDESK) {
						if (!v->ext_desk) v->ext_desk_sent = 0;   /* (re)announced: the layout again */
						v->ext_desk = 1;
					}
					else if (first < 0 && (e == ENC_HEXTILE || e == ENC_RAW || (e == ENC_ZRLE && zlib_ready()))) first = e;
				}
				v->enc = first < 0 ? ENC_RAW : first;   /* the ZRLE zlib stream lives as long as the connection */
				if (v->ext_clip && !v->caps_sent) {
					clip_send_caps(v);
					v->caps_sent = 1;
				}
				v->new_client = 1;
				used += 4 + (size_t)ne * 4;
				break;
			}
			case 3:            /* FramebufferUpdateRequest */
				if (left < 10)
					return (long)used;
				v->req = 1;
				if (!p[1])
					v->req_full = 1;
				used += 10;
				break;
			case 4:            /* KeyEvent */
				if (left < 8)
					return (long)used;
				key_event(v, p[1] != 0, (uint32_t)p[4] << 24 | (uint32_t)p[5] << 16 | (uint32_t)p[6] << 8 | p[7]);
				used += 8;
				break;
			case 5:            /* PointerEvent */
				if (left < 6)
					return (long)used;
				pointer_event(v, p[1], (uint16_t)(p[2] << 8 | p[3]), (uint16_t)(p[4] << 8 | p[5]));
				used += 6;
				break;
			case 6: {          /* ClientCutText: Latin-1, or Extended Clipboard (negative length) */
				if (left < 8)
					return (long)used;
				int32_t len = (int32_t)be32(p + 4);
				uint64_t n = len < 0 ? (uint64_t)(-(int64_t)len) : (uint64_t)len;
				int ext = len < 0;
				used += 8;
				if (!v->clip_on || (ext && !v->ext_clip) || (ext ? n < 4 || n > CLIP_EXT_MAX : n > UMDISP_CLIP_MAX) ||
				    !(v->cut = malloc(n ? (size_t)n : 1))) {
					v->skip = n;           /* no clipboard, or too long: read past it */
					v->clip_drop += v->clip_on;
					break;
				}
				v->cut_need = (uint32_t)n;
				v->cut_len = 0;
				v->cut_ext = ext;
				if (n == 0)
					clip_cut_done(v);
				break;
			}
			case 251: {        /* SetDesktopSize: u8 pad, u16 w, u16 h, u8 nscreens, u8 pad, nscreens x 16 bytes */
				if (left < 8)
					return (long)used;
				uint32_t ns = p[6];
				if (left < 8 + (size_t)ns * 16)
					return (long)used;   /* at most 8 + 255 * 16 bytes: fits IN_MAX */
				set_desktop_size(v, (uint32_t)(p[2] << 8 | p[3]), (uint32_t)(p[4] << 8 | p[5]), ns);
				used += 8 + (size_t)ns * 16;
				break;
			}
			default:
				return -1;
			}
			break;
		default:
			return -1;
		}
	}
	return (long)used;
}

static void accept_client(struct umdisp_vnc *v)
{
	int fd = accept4(v->lfd, NULL, NULL, SOCK_NONBLOCK | SOCK_CLOEXEC);
	if (fd < 0)
		return;
	struct ucred cr;
	socklen_t l = sizeof(cr);
	if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &cr, &l) || cr.uid != geteuid()) {
		fprintf(stderr, "umdisplay: vnc: rejected a client with another uid\n");
		close(fd);
		return;
	}
	if (v->cfd >= 0)
		drop_client(v, "replaced by a new connection");
	v->cfd = fd;
	v->state = ST_VERSION;
	v->in_len = 0;
	v->skip = 0;
	v->out_len = v->out_off = 0;
	v->req = v->req_full = 0;
	v->pf = server_pf;
	v->native = 1;
	v->enc = ENC_RAW;
	v->c_updates = v->c_px = v->c_sent = v->c_hex = v->c_raw = v->c_ns = v->c_hex_ns = v->f_sent = v->f_hex = 0;
	v->c_def_ns = v->c_z1 = v->c_z1_ns = v->c_z1_def_ns = v->f_z1 = 0;
	v->cursor_ok = v->desksize_ok = 0;
	zs_end(v);                       /* a new client gets a new zlib stream */
	v->clients++;
	put(v, "RFB 003.008\n", 12);
	fprintf(stderr, "umdisplay: vnc client connected (uid %u, pid %d; 0: outside this pid namespace)\n",
	        (unsigned)cr.uid, (int)cr.pid);
}

static void *vnc_main(void *arg)
{
	struct umdisp_vnc *v = arg;
	pthread_setname_np(pthread_self(), "umdisp-vnc");
	while (!atomic_load(&v->stop)) {
		pthread_mutex_lock(&v->mu);
		struct pollfd pf[3] = { { v->lfd, POLLIN, 0 }, { v->efd, POLLIN, 0 }, { v->cfd, POLLIN, 0 } };
		if (v->cfd >= 0 && v->out_off < v->out_len)
			pf[2].events |= POLLOUT;
		int nfd = v->cfd >= 0 ? 3 : 2;
		pthread_mutex_unlock(&v->mu);
		if (poll(pf, (nfds_t)nfd, 200) < 0 && errno != EINTR)
			break;
		if (pf[1].revents & POLLIN) {
			uint64_t x;
			if (read(v->efd, &x, sizeof(x)) < 0) {
				/* EAGAIN: someone else drained it */
			}
		}
		pthread_mutex_lock(&v->mu);
		if (pf[0].revents & POLLIN)
			accept_client(v);
		if (v->cfd >= 0 && nfd == 3 && pf[2].fd == v->cfd) {
			if (pf[2].revents & (POLLIN | POLLHUP | POLLERR)) {
				ssize_t r = recv(v->cfd, v->in + v->in_len, sizeof(v->in) - v->in_len, MSG_DONTWAIT);
				if (r == 0 || (r < 0 && errno != EAGAIN && errno != EWOULDBLOCK)) {
					drop_client(v, r == 0 ? "eof" : strerror(errno));
				} else if (r > 0) {
					v->in_len += (size_t)r;
					long u = parse(v, v->in, v->in_len);
					if (u < 0) {
						drop_client(v, "protocol error");
					} else {
						memmove(v->in, v->in + u, v->in_len - (size_t)u);
						v->in_len -= (size_t)u;
						if (v->in_len == sizeof(v->in))
							drop_client(v, "message too long");
					}
				}
			}
		}
		/* write whatever is pending (handshake replies, updates) */
		while (v->cfd >= 0 && v->out_off < v->out_len) {
			ssize_t w = send(v->cfd, v->out + v->out_off, v->out_len - v->out_off, MSG_DONTWAIT | MSG_NOSIGNAL);
			if (w > 0) {
				v->out_off += (size_t)w;
				v->bytes += (uint64_t)w;
			} else {
				if (w < 0 && errno != EAGAIN && errno != EWOULDBLOCK)
					drop_client(v, strerror(errno));
				break;
			}
		}
		if (v->out_off >= v->out_len)
			v->out_off = v->out_len = 0;
		pthread_mutex_unlock(&v->mu);
	}
	return NULL;
}

/* ---------------- open / close ---------------- */

int umdisp_vnc_open(const char *path, struct umdisp_vnc **out)
{
	struct sockaddr_un sa = { .sun_family = AF_UNIX };
	if (!path || !*path || strlen(path) >= sizeof(sa.sun_path))
		return -ENAMETOOLONG;
	/* the directory is the access gate: ours, 0700 */
	char dir[sizeof(sa.sun_path)];
	snprintf(dir, sizeof(dir), "%s", path);
	char *sl = strrchr(dir, '/');
	if (sl == dir)
		sl[1] = 0;
	else if (sl)
		*sl = 0;
	else
		snprintf(dir, sizeof(dir), ".");
	struct stat st;
	if (stat(dir, &st) || !S_ISDIR(st.st_mode)) {
		fprintf(stderr, "umdisplay: vnc: socket directory %s is missing\n", dir);
		return -ENOENT;
	}
	if (st.st_uid != geteuid() || (st.st_mode & 077)) {
		fprintf(stderr, "umdisplay: vnc: socket directory %s must be owned by uid %u with mode 0700 (is uid %u, %03o)\n",
		        dir, (unsigned)geteuid(), (unsigned)st.st_uid, (unsigned)(st.st_mode & 0777));
		return -EPERM;
	}
	struct umdisp_vnc *v = calloc(1, sizeof(*v));
	if (!v)
		return -ENOMEM;
	v->cfd = -1;
	v->rs_reply = -1;
	v->pf = server_pf;
	v->native = 1;
	const char *ab = getenv("XNU_UM_VNC_AB");
	v->ab = ab && *ab == '1';
	const char *zl = getenv("XNU_UM_VNC_ZLEVEL");
	v->zlevel = zl && *zl >= '1' && *zl <= '9' && !zl[1] ? *zl - '0' : ZRLE_LEVEL;
	snprintf(v->path, sizeof(v->path), "%s", path);
	pthread_mutex_init(&v->mu, NULL);
	int err = 0;
	v->efd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
	v->lfd = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
	if (v->efd < 0 || v->lfd < 0)
		err = -errno;
	if (!err) {
		memcpy(sa.sun_path, path, strlen(path) + 1);
		if (bind(v->lfd, (struct sockaddr *)&sa, sizeof(sa)))
			err = -errno;
		else if (chmod(path, 0600) || listen(v->lfd, 2))
			err = -errno;
	}
	if (!err && pthread_create(&v->thr, NULL, vnc_main, v) == 0)
		v->thr_ok = 1;
	else if (!err)
		err = -EAGAIN;
	if (err) {
		if (err == -EADDRINUSE)
			fprintf(stderr, "umdisplay: vnc: %s exists (move it aside: tools/trash.sh)\n", path);
		if (v->lfd >= 0) close(v->lfd);
		if (v->efd >= 0) close(v->efd);
		pthread_mutex_destroy(&v->mu);
		free(v);
		return err;
	}
	*out = v;
	return 0;
}

void umdisp_vnc_close(struct umdisp_vnc *v)
{
	if (!v)
		return;
	atomic_store(&v->stop, 1);
	wake(v);
	if (v->thr_ok)
		pthread_join(v->thr, NULL);
	pthread_mutex_lock(&v->mu);
	v->input = NULL;
	if (v->cfd >= 0)
		close(v->cfd);
	pthread_mutex_unlock(&v->mu);
	close(v->lfd);
	close(v->efd);
	free(v->out);
	zs_end(v);
	free(v->zb);
	clip_reset(v);
	resize_reset(v);
	pthread_mutex_destroy(&v->mu);
	free(v);   /* the socket file stays (xnu-um deletes nothing); run-macos.sh moves it to the trash next time */
}
