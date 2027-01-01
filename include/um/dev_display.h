/*
 * xnu-um "display0" device protocol: scanout of guest-RAM framebuffers (and GPU images) by the
 * host display backend (headless PNG dumper, or an SDL2 window when available).
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 *
 * Status: v1.0 — host side implemented + host-verified (host/dev/display, tests/gpu);
 * kernel side: drivers/UMDisplay (x86_64 IOFramebuffer subclass; arm64 IOMobileFramebuffer planned).
 *
 * Kernel drivers this serves:
 *  - x86_64 macOS (primary): UMFramebuffer, an IOFramebuffer (IOGraphicsFamily) subclass modelled
 *    on IOBootFramebuffer. getApertureRange() returns fb buffer 0 below (guest RAM), WindowServer
 *    renders into it (software / CoreAnimation CPU path). The host scans
 *    the "front" buffer out at every vsync tick: single buffering works without any flip calls.
 *  - arm64 macOS (secondary): IOMobileFramebuffer-style swap: a surface (guest pages) is latched
 *    per plane at vsync (src_kind PAGES).
 *
 * Shared memory (um_dev_info.shm_pa/shm_size from ops->dev_open("display0")):
 *   0             struct umdisp_shm (host initialises; then guest/host fields as marked)
 *   fb_offset     fb_count framebuffers, each fb_size bytes (fb_size >= max_stride * max_height),
 *                 every buffer UMDISP_ALIGN aligned (16 KiB) so it can be mapped into a task
 *   cursor_offset UMDISP_CURSOR_MAX^2 * 4 bytes ARGB8888 premultiplied cursor image
 *   sg_offset     sg table area: struct umdisp_seg[sg_max] (kernel-written page lists for PAGES)
 *
 * Doorbell: dev_notify(dev_id, UMDISP_QUEUE_CTRL) after changing cur_mode, a plane, the cursor, or
 *           irq_mask. Plane changes are latched at the next vsync (or immediately when vsync is off).
 * Interrupt: host ORs UMDISP_IRQ_* into irq_status (only bits enabled in irq_mask raise the line);
 *           guest clears by atomic AND with ~bits. VSYNC fires every refresh period while enabled.
 * Damage (1.1): the guest may report the rectangles it wrote in the primary plane's buffer (struct
 *           umdisp_damage); with guest_reports = 1 the host touches only those pixels and stops scanning
 *           the buffer for changes. No doorbell is needed: the host drains the ring at every vsync.
 *           With guest_reports = 0 the host scans or tracks writes as before and also takes what the ring
 *           holds: a guest reports there what its kernel wrote, which the host's write tracking does not see.
 *           A host that drains the ring only with guest_reports = 1 ignores such reports; nothing else changes.
 * Clipboard (1.2): UTF-8 text between the guest pasteboard and the host viewer (struct umdisp_clip). Present only
 *           when the host runs a viewer (clip.size != 0); clip.enabled is 1 while a viewer client is connected.
 *           Two buffers of clip.size bytes at clip.offset: [0] host -> guest, [1] guest -> host. Each direction is
 *           a seqlock: the writer makes its seq odd, writes the text and len, then makes seq even again (release);
 *           the reader takes seq (acquire, even), copies len bytes, re-reads seq and retries if it moved. No
 *           doorbell and no interrupt: the host polls guest_seq at every vsync, the guest (UMDisplay user client,
 *           polled by the session's clipboard agent) polls host_seq. Text is not NUL-terminated, len <= size.
 * Host flags (1.3): host_flags, set by the host at the start (and see 1.4). UMDISP_HOST_RESIZE: viewer resize is on;
 *           the guest driver publishes the preferred mode so the session's follower can switch to it (works with or
 *           without the clipboard).
 * Frame done (1.4): UMDISP_HOST_VIEWER in host_flags is the one bit that changes at run time (atomic or/and by the
 *           host; read it each time). It is set while somebody looks (a VNC client, the window viewer, the SDL
 *           window) at a picture the guest writes in place: the primary plane here, or a PCI slot device's scanout
 *           (picture.h UMPIC_SRC_REGION). It is clear otherwise, also while the picture comes in a device's frames
 *           or buffers. While it is set, the guest may ring dev_notify(dev_id, UMDISP_QUEUE_FRAMEDONE) when a frame
 *           is completely drawn. The host then looks at the picture once at once (at most one look per
 *           UMDISP_FRAMEDONE_GAP_MS; a ring inside that gap is looked at when it ends) and sends what changed to the
 *           viewers, VNC at its own rate. No payload. The vblank and its look are unchanged. A ring while the bit is
 *           clear is ignored. The host changes the bit at its vblank and then raises UMDISP_IRQ_FLAGS, if the guest
 *           has it in irq_mask, so a guest that masks VSYNC still sees the change.
 */
#ifndef UM_DEV_DISPLAY_H
#define UM_DEV_DISPLAY_H

#include <stdint.h>

#define UMDISP_DEV_TYPE     0x50534944u  /* 'DISP' */
#define UMDISP_MAGIC        0x50534455u  /* "UDSP" */
#define UMDISP_VERSION      0x00010004u  /* 1.4: frame done (1.3: host_flags; 1.2: clipboard; 1.1: damage ring; all
                                            layout-compatible with 1.0) */
#define UMDISP_ALIGN        16384u
#define UMDISP_MAX_MODES    16u
#define UMDISP_CURSOR_MAX   64u
#define UMDISP_QUEUE_CTRL   0u
#define UMDISP_QUEUE_FRAMEDONE 1u        /* 1.4: a frame is completely drawn (only while UMDISP_HOST_VIEWER is set) */
#define UMDISP_FRAMEDONE_GAP_MS 2u       /* 1.4: the host looks at most once per this many ms after such rings */

/* pixel formats (memory order in the name is BYTE order, little-endian 32-bit words) */
enum umdisp_format {
	UMDISP_FMT_XRGB8888 = 1,  /* uint32 0xXXRRGGBB = bytes B,G,R,X: IOFramebuffer IO32BitDirectPixels, "BGRA" */
	UMDISP_FMT_ARGB8888 = 2,  /* same with alpha (cursor, overlay planes) */
	UMDISP_FMT_XBGR8888 = 3,  /* bytes R,G,B,X (VK_FORMAT_R8G8B8A8_UNORM) */
	UMDISP_FMT_XRGB2101010 = 4,
};

#define UMDISP_MODE_PREFERRED 1u
struct umdisp_mode {
	uint32_t width, height;
	uint32_t refresh_mhz;        /* 60000 = 60 Hz */
	uint32_t flags;
};

enum umdisp_src_kind {
	UMDISP_SRC_NONE  = 0,
	UMDISP_SRC_FB    = 1,        /* src = fb buffer index inside this shm */
	UMDISP_SRC_PAGES = 2,        /* src = first entry in the sg table, sg_count entries (guest pages) */
	UMDISP_SRC_GPU   = 3,        /* reserved, do not reuse;
	                                no driver sets it and the host shows no picture for it */
};

enum { UMDISP_PLANE_PRIMARY = 0, UMDISP_PLANE_CURSOR = 1, UMDISP_NPLANES = 2 };

struct umdisp_plane {
	/* guest-written */
	uint32_t enable;
	uint32_t format;             /* enum umdisp_format */
	uint32_t width, height;      /* source size in pixels */
	uint32_t stride;             /* bytes per row */
	uint32_t src_kind;           /* enum umdisp_src_kind */
	uint64_t src;                /* buffer index / sg index / gpu token */
	uint32_t sg_count;
	int32_t  x, y;               /* position on screen (cursor: hotspot-adjusted by host) */
	uint32_t hot_x, hot_y;       /* cursor hotspot */
	uint32_t _pad0;
	volatile uint32_t req_gen;   /* guest increments after editing the fields above */
	/* host-written */
	volatile uint32_t done_gen;  /* last req_gen latched; buffers of older gens may be reused */
	volatile uint64_t latched_vblank; /* vblank_count at which done_gen was latched */
	uint64_t _pad1[2];
};

struct umdisp_seg { uint64_t pa, len; };

/* half-open pixel rectangle [x0,x1) x [y0,y1) in primary-plane source coordinates */
struct umdisp_rect { int32_t x0, y0, x1, y1; };

/*
 * Damage ring (single producer = the guest driver, single consumer = the host vsync thread). The guest
 * writes ring[head % UMDISP_DAMAGE_RING], then increments head (release). It never waits: if head - tail
 * exceeds UMDISP_DAMAGE_RING the host treats the whole plane as dirty. The host reads head (acquire), the
 * entries tail..head-1, re-reads head (an overrun while reading also means "all dirty"), then sets tail.
 * A primary plane flip (req_gen change) always means "all dirty".
 */
#define UMDISP_DAMAGE_RING 8u
struct umdisp_damage {
	/* guest-written */
	volatile uint32_t head;
	volatile uint32_t guest_reports; /* 1: every write to the scanned-out buffer is reported here */
	struct umdisp_rect ring[UMDISP_DAMAGE_RING];
	/* host-written */
	volatile uint32_t tail;
	uint32_t _pad;
};

/* clipboard (1.2): in the header's former reserved space; all zero from a 1.0/1.1 host (size 0: no clipboard) */
#define UMDISP_CLIP_MAX     (1u << 20)   /* bytes of UTF-8 per direction */
struct umdisp_clip {
	/* host-initialised */
	uint32_t offset;                 /* from the shm start, UMDISP_ALIGN aligned: buffer [0], then [1] at offset + size */
	uint32_t size;                   /* bytes per buffer (UMDISP_CLIP_MAX); 0: no clipboard */
	/* host-written */
	volatile uint32_t enabled;       /* 1: a viewer client is connected and takes the clipboard */
	volatile uint32_t host_seq;      /* buffer [0] seqlock (odd while the host writes) */
	volatile uint32_t host_len;
	/* guest-written */
	volatile uint32_t guest_seq;     /* buffer [1] seqlock (odd while the guest writes) */
	volatile uint32_t guest_len;
	uint32_t _pad;
};

#define UMDISP_IRQ_VSYNC    1u
#define UMDISP_IRQ_FLIP     2u   /* a plane's done_gen changed */
#define UMDISP_IRQ_HOTPLUG  4u   /* modes[] / connected changed */
#define UMDISP_IRQ_FLAGS    8u   /* 1.4: host_flags changed (UMDISP_HOST_VIEWER); an older host never raises it */

struct umdisp_shm {
	/* host-initialised, read-only for the guest */
	uint32_t magic, version, header_size;
	uint32_t connected;
	uint32_t width_mm, height_mm;    /* physical size, for DPI / backing scale (Retina = 2x) */
	uint32_t nmodes;
	uint32_t max_width, max_height, max_stride;
	struct umdisp_mode modes[UMDISP_MAX_MODES];
	uint32_t fb_offset, fb_size, fb_count;
	uint32_t cursor_offset, cursor_size;
	uint32_t sg_offset, sg_max;
	uint32_t _pad0;
	char     name[32];               /* "xnu-um display" */
	uint8_t  edid[256];              /* host-generated EDID (128 or 256 bytes valid), for IODisplay matching */
	uint32_t edid_size;

	/* guest-written */
	volatile uint32_t cur_mode;      /* index into modes[] */
	volatile uint32_t mode_gen;      /* increment after writing cur_mode */
	volatile uint32_t irq_mask;      /* UMDISP_IRQ_* the guest wants */
	volatile uint32_t blank;         /* 1 = display sleep (DPMS off) */

	/* host-written */
	volatile uint32_t mode_done_gen; /* mode_gen the host applied */
	volatile uint32_t irq_status;    /* UMDISP_IRQ_* pending (guest clears) */
	volatile uint64_t vblank_count;
	volatile uint64_t vblank_ns;     /* host CLOCK_MONOTONIC of the last vblank */

	struct umdisp_plane planes[UMDISP_NPLANES];
	struct umdisp_damage damage;     /* 1.1 (was reserved[0..17] in 1.0, zero there) */
	/* guest-written statistics (were reserved[0..1], zero there): VSYNC interrupts the guest handled with its
	   VBL handler enabled / with it disabled (setInterruptState off; such an interrupt is wasted work) */
	volatile uint64_t guest_vbl_delivered, guest_vbl_dropped;
	struct umdisp_clip clip;         /* 1.2 (was reserved[0..3] in 1.1, zero there) */
	uint32_t host_flags;             /* 1.3, host-written: UMDISP_HOST_* (was reserved[0] in 1.2, zero there) */
	uint32_t _pad1;
	uint64_t reserved[7];
};
_Static_assert(sizeof(struct umdisp_clip) == 4 * sizeof(uint64_t), "umdisp_clip replaces reserved[0..3]");
_Static_assert(__builtin_offsetof(struct umdisp_shm, reserved) ==
               __builtin_offsetof(struct umdisp_shm, host_flags) + sizeof(uint64_t),
               "host_flags + _pad1 replace reserved[0]");

/* host_flags (1.3) */
#define UMDISP_HOST_RESIZE  1u   /* the viewer may set the mode (resize=1): a SetDesktopSize becomes the preferred mode
                                    plus UMDISP_IRQ_HOTPLUG, and the session's follower (umresize) switches to it */
#define UMDISP_HOST_VIEWER  2u   /* 1.4, changes at run time: somebody looks at a picture the guest writes in place;
                                    UMDISP_QUEUE_FRAMEDONE rings are looked at (see "Frame done" above) */

/*
 * The one detailed timing of a mode (CVT reduced-blanking shaped: 160 px / 30 line blanking). The host's EDID
 * (host/dev/display/edid.c) and UMFramebuffer::getTimingInfoForDisplayMode() both use it, so the EDID
 * detailed timings and the driver's timings always agree (IODisplay/AppleDisplay validate modes against EDID).
 * 1920x1080@60 gives 138.528 MHz, the CVT-RB value.
 */
struct umdisp_timing {
	uint32_t hactive, hblank, hsync_off, hsync_width;
	uint32_t vactive, vblank, vsync_off, vsync_width;
	uint64_t pixel_clock_hz;
};
static inline void
umdisp_mode_timing(const struct umdisp_mode *m, struct umdisp_timing *t)
{
	t->hactive = m->width;
	t->hblank = 160;
	t->hsync_off = 48;
	t->hsync_width = 32;
	t->vactive = m->height;
	t->vblank = 30;
	t->vsync_off = 3;
	t->vsync_width = 6;
	t->pixel_clock_hz = (uint64_t)(m->width + 160) * (m->height + 30) * m->refresh_mhz / 1000u;
}

#endif /* UM_DEV_DISPLAY_H */
