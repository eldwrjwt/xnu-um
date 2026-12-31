/*
 * display0 live-scanout share: a LOCAL unix socket (AF_UNIX SOCK_SEQPACKET, filesystem path, mode 0600, peer
 * uid checked with SO_PEERCRED) over which xnu-um hands a viewer the guest RAM memfd once (SCM_RIGHTS), then
 * one small message per changed frame: where the scanned-out pixels are in that fd, the cursor plane, and the
 * damage rectangles. The viewer maps the fd and presents straight from guest VRAM (Vulkan host-pointer import,
 * or wl_shm from the same fd): no pixel is copied by xnu-um, and nothing listens on the network.
 *
 *   xnu-um                                    viewer (host/backends/display/umview.c)
 *   --display ...,share=/path/sock    <-- connect
 *   HELLO + fd (O_RDONLY unless sharerw=1)  -->  mmap(fd, PROT_READ) the shm range (one VMA)
 *   FRAME {seq, px_off, damage[]}     -->  import / upload damaged rects / present
 *     [+ segs[nsegs] when px_off == UMSHARE_SEGS and the list changed: the viewer remaps them into one view]
 *                                     <--  ACK {seq, done_ns}   (xnu-um: latency = done_ns - vblank_ns)
 *
 * All times are host CLOCK_MONOTONIC ns. Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#ifndef UMSHARE_H
#define UMSHARE_H
#include <stdint.h>
#include "../../../include/um/dev_display.h"

#define UMSHARE_MAGIC      0x56534d55u  /* "UMSV" */
#define UMSHARE_VERSION    2u
#define UMSHARE_MAX_DAMAGE 16u
#define UMSHARE_NO_PIXELS  UINT64_MAX   /* px_off: source is not in the fd (GPU image, GPU-window pages) */
#define UMSHARE_SEGS       (UINT64_MAX - 1u) /* px_off: the source is the concatenation of a segment list (v2) */
#define UMSHARE_MAX_SEGS   4096u

/* v2: one piece of a multi-segment source, as an fd offset. off is page aligned, and so is len except for the last
   piece the source needs. */
struct umshare_seg { uint64_t off, len; };

enum { UMSHARE_HELLO = 1, UMSHARE_FRAME = 2, UMSHARE_ACK = 3 };
#define UMSHARE_HELLO_RW 1u             /* the fd is O_RDWR (wl_shm compositors map PROT_WRITE) */

struct umshare_hello {
	uint32_t type, magic, version, flags;
	uint64_t fd_size;                /* bytes in the fd (guest RAM size) */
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
	struct umdisp_rect damage[UMSHARE_MAX_DAMAGE];
};

struct umshare_ack {
	uint32_t type, _pad;
	uint64_t seq;
	uint64_t done_ns;                /* viewer finished presenting (or importing) this frame */
	uint64_t upload_bytes;           /* bytes the viewer moved (GPU DMA of damaged rects), for the stats */
	uint64_t cpu_ns;                 /* viewer CPU time for this frame */
};

#endif
