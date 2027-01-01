/*
 * display0 live-scanout share: a LOCAL unix socket (AF_UNIX SOCK_SEQPACKET, filesystem path, mode 0600, peer
 * uid checked with SO_PEERCRED) over which xnu-um hands a viewer the guest RAM memfd once (SCM_RIGHTS), then
 * one small message per changed frame: where the scanned-out pixels are in that fd, the cursor plane, and the
 * damage rectangles. The viewer maps the fd and presents straight from guest VRAM (Vulkan host-pointer import,
 * or wl_shm from the same fd): no pixel is copied by xnu-um, and nothing listens on the network.
 *
 *   xnu-um                                    viewer (host/dev/display/umview.c)
 *   --display ...,share=/path/sock    <-- connect
 *   HELLO + fd (O_RDONLY unless sharerw=1)  -->  mmap(fd, PROT_READ) the shm range (one VMA)
 *   FRAME {seq, px_off, damage[]}     -->  import / upload damaged rects / present
 *     [+ segs[nsegs] when px_off == UMSHARE_SEGS and the list changed: the viewer remaps them into one view]
 *                                     <--  ACK {seq, done_ns}   (xnu-um: latency = done_ns - vblank_ns)
 *                                     <--  SHOWN {seq, present_ns, period_ns}   (when HELLO has UMSHARE_HELLO_SHOWN)
 *                                     <--  INPUT {kind, code, value, x, y}   (when HELLO has UMSHARE_HELLO_INPUT)
 *
 * The INPUT message, viewer -> xnu-um: keys, the absolute pointer, buttons, the wheel and "release all", announced
 * by the UMSHARE_HELLO_INPUT flag; a viewer sends INPUT only when it sees that flag. xnu-um checks every field of every
 * message it receives: a message that is not exactly an ACK or a valid INPUT (short, unknown type, oversized, a field
 * out of range) closes the connection. When the viewer goes away, whatever it held down is released in the guest.
 *
 * HELLO.version is the layout of HELLO and FRAME; a viewer of another version stops at the HELLO. Version 3 adds the
 * cursor's hot spot (the viewer may draw the cursor at its own pointer at once, without waiting for a frame) and a
 * second fd (UMSHARE_HELLO_FD2, --display pic=1: the device's memory BAR is the first fd, the picture memory the
 * second); px_fd and cursor_fd name the fd a frame's pixels and cursor image are in.
 *
 * All times are host CLOCK_MONOTONIC ns. Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#ifndef UMSHARE_H
#define UMSHARE_H
#include <stdint.h>
#include "../../../include/um/dev_display.h"

#define UMSHARE_MAGIC      0x56534d55u  /* "UMSV" */
#define UMSHARE_VERSION    3u           /* HELLO.version: the layout of HELLO and FRAME */
#define UMSHARE_MAX_DAMAGE 16u
#define UMSHARE_NO_PIXELS  UINT64_MAX   /* px_off: source is not in the fd (GPU image, GPU-window pages) */
#define UMSHARE_SEGS       (UINT64_MAX - 1u) /* px_off: the source is the concatenation of a segment list (v2) */
#define UMSHARE_MAX_SEGS   4096u

/* v2: one piece of a multi-segment source, as an fd offset. off is page aligned, and so is len except for the last
   piece the source needs. */
struct umshare_seg { uint64_t off, len; };

enum { UMSHARE_HELLO = 1, UMSHARE_FRAME = 2, UMSHARE_ACK = 3, UMSHARE_INPUT = 4, UMSHARE_SHOWN = 5 };
#define UMSHARE_HELLO_RW    1u          /* the fd is O_RDWR (wl_shm compositors map PROT_WRITE) */
#define UMSHARE_HELLO_INPUT 2u          /* xnu-um takes INPUT messages */
#define UMSHARE_HELLO_FD2   4u          /* a second fd comes with the first (both read-only unless RW) */
#define UMSHARE_HELLO_INTIME 8u         /* xnu-um also takes struct umshare_input_t (an INPUT with its send time) */
#define UMSHARE_HELLO_SHOWN 16u         /* xnu-um takes SHOWN messages (struct umshare_shown) */

struct umshare_hello {
	uint32_t type, magic, version, flags;
	uint64_t fd_size;                /* bytes in the fd (guest RAM size; pic=1: the memory BAR's file) */
	uint64_t fd2_size;               /* UMSHARE_HELLO_FD2: bytes in the second fd, else 0 */
	uint64_t shm_off;                /* display0 shm (struct umdisp_shm) offset in the fd */
	uint64_t shm_size;
	uint32_t fb_offset, fb_size, fb_count, cursor_offset; /* copies of the shm header fields */
};

struct umshare_frame {
	uint32_t type, ndamage;          /* ndamage 0: nothing changed in the plane (cursor-only update) */
	uint64_t seq;
	uint64_t vblank_ns;              /* vblank this frame was latched at */
	uint64_t send_ns;
	uint32_t width, height;          /* mode */
	uint32_t src_w, src_h, stride, format; /* primary plane source (enum umdisp_format) */
	int32_t  plane_x, plane_y;
	uint64_t px_off;                 /* fd offset of source pixel (0,0), or UMSHARE_NO_PIXELS */
	uint32_t cursor_enable, cursor_w, cursor_h, cursor_gen; /* cursor_gen changes when the image changes */
	int32_t  cursor_x, cursor_y;     /* top-left on screen (hotspot applied) */
	uint64_t cursor_off;             /* fd offset of the ARGB8888 premultiplied image, stride UMDISP_CURSOR_MAX*4 */
	uint32_t seg_gen;                /* px_off == UMSHARE_SEGS: identity of the segment list (changes with the list) */
	uint32_t nsegs;                  /* segments following this struct in the same message: the list for seg_gen,
	                                    sent once per connection and list; 0 = the list of seg_gen as sent before */
	uint32_t px_fd, cursor_fd;       /* the fd px_off and cursor_off are in: 0 the first, 1 the second */
	uint32_t cursor_hot_x, cursor_hot_y; /* the hot spot inside the cursor image (< cursor_w, < cursor_h) */
	struct umdisp_rect damage[UMSHARE_MAX_DAMAGE];
};

#define UMSHARE_ACK_PASSED 1u           /* ACK flags: the viewer passed over this frame (a newer one waited) */
struct umshare_ack {
	uint32_t type, flags;            /* flags: UMSHARE_ACK_* (0 from older viewers) */
	uint64_t seq;
	uint64_t done_ns;                /* viewer finished presenting (or importing) this frame */
	uint64_t upload_bytes;           /* bytes the viewer moved (GPU DMA of damaged rects), for the stats */
	uint64_t cpu_ns;                 /* viewer CPU time for this frame */
};

/* UMSHARE_HELLO_SHOWN: after the present of a frame it was not passed over for, viewer -> xnu-um. The same size as
   an ACK; it comes after the frame's ACK (which lets go of the pixels) and gives the time only */
struct umshare_shown {
	uint32_t type, flags;            /* UMSHARE_SHOWN, 0 */
	uint64_t seq;
	uint64_t present_ns;             /* the viewer's present call returned (the window system has the picture; not
	                                    light on the glass) */
	uint64_t period_ns;              /* the refresh period of the viewer's screen; 0: not known */
	uint64_t zero;                   /* 0 */
};
_Static_assert(sizeof(struct umshare_shown) == sizeof(struct umshare_ack), "SHOWN is ACK-sized");

/* v3: one input event, viewer -> xnu-um. Fields a kind does not use must be 0. */
enum umshare_in_kind {
	UMSHARE_IN_KEY = 1,              /* code: HID keyboard usage (page 7), 4..231; value 1 down, 0 up */
	UMSHARE_IN_POINTER = 2,          /* x, y: absolute position in screen pixels, 0..UMSHARE_IN_COORD_MAX (xnu-um
	                                    clamps to the current mode) */
	UMSHARE_IN_BUTTON = 3,           /* code: 0 left, 1 right, 2 middle, 3 and 4 the side buttons; value 1 down, 0 up */
	UMSHARE_IN_WHEEL = 4,            /* x, y: scroll in 1/120 detents, |x|, |y| <= UMSHARE_IN_WHEEL_MAX; y > 0 away
	                                    from the user, x > 0 to the right */
	UMSHARE_IN_RELEASE_ALL = 5,      /* every key and button up (the viewer lost the focus) */
};
#define UMSHARE_IN_KEY_MIN    4u
#define UMSHARE_IN_KEY_MAX    231u      /* 0xe7, right GUI: the last keyboard usage */
#define UMSHARE_IN_BUTTON_MAX 4u
#define UMSHARE_IN_COORD_MAX  16383
#define UMSHARE_IN_WHEEL_MAX  (120 * 100)

struct umshare_input {
	uint32_t type;                   /* UMSHARE_INPUT */
	uint32_t kind;                   /* enum umshare_in_kind */
	uint32_t code;
	int32_t  value;
	int32_t  x, y;
};

/* UMSHARE_HELLO_INTIME: the same INPUT and the viewer's CLOCK_MONOTONIC time of sending it (measurement only: it is
   recorded, never trusted for anything else) */
struct umshare_input_t {
	struct umshare_input in;
	uint64_t send_ns;
};

#endif
