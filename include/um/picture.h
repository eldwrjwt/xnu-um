/*
 * Picture memory: the screen of a device program in the PCI slot (docs/pci-slot.md), shown by the host display
 * (docs/display.md). --pci-slot ...,pic=1 makes the slot create one memfd of UMPIC_SIZE bytes, sealed against
 * growing and shrinking, map it, write the host part of the header and hand it to the device as its fd 5 (fd 4 is
 * the vfio-user socket). --display ...,pic=1 makes display0 take its picture (frames and cursor) from that memory
 * for vnc=, share= and png=, in place of the guest framebuffer. No socket, no thread and no library of the device
 * is involved on the host: the host reads memory.
 *
 * Layout (fixed; every buffer UMPIC_ALIGN aligned, so a page of any of them is a page of the memfd):
 *   0                  struct umpic_hdr
 *   UMPIC_CURSOR_OFF   UMPIC_NCURSOR cursor images, UMPIC_CURSOR_SIZE apart: premultiplied B,G,R,A bytes
 *                      (UMDISP_FMT_ARGB8888), UMPIC_CURSOR_MAX * 4 bytes a row
 *   UMPIC_BUF_OFF      UMPIC_NBUF frame buffers, UMPIC_BUF_SIZE apart: B,G,R,X bytes (UMDISP_FMT_XRGB8888),
 *                      stride bytes a row
 *
 * Frames (three buffers, one writer, one reader; no reader sees a buffer being written):
 *   device: picks a buffer t that is neither latest nor hold (read after its last store of latest), writes its
 *           pixels and buf[t], then stores latest = t (release). There is always such a t.
 *   host:   reads L = latest (acquire), stores hold = L, reads latest again; if it is still L, the buffer L is its
 *           own until it stores another hold, else it tries again at the next tick. All of these are sequentially
 *           consistent atomics.
 *   looking (host): 1 while a viewer is there. With 0 the device copies nothing.
 * Cursor (the device's own plane; the frames hold no cursor): a sequence count, odd while the device writes the
 * fields; it writes a new image into the slot that cur_slot does not name, then the fields. The host takes the
 * fields when the count is even and the same before and after.
 *
 * Limits: a share viewer holds the buffer of its frame until it ACKs, for at most 500 ms; a viewer slower than that
 * can see a torn frame. Two image changes faster than the host's tick can show one torn cursor image, healed by
 * the next cur_gen.
 *
 * The host trusts nothing the device writes: every index, size, stride, format and position is checked before it
 * is used, and a buffer whose description is wrong shows nothing.
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#ifndef UM_PICTURE_H
#define UM_PICTURE_H

#include <stdint.h>

#define UMPIC_MAGIC        0x43495055u  /* "UPIC" */
#define UMPIC_VERSION      1u
#define UMPIC_FD           5            /* the device's fd */
#define UMPIC_ALIGN        16384u
#define UMPIC_MAX_W        3840u
#define UMPIC_MAX_H        2160u
#define UMPIC_NBUF         3u
#define UMPIC_NCURSOR      2u
#define UMPIC_CURSOR_MAX   64u
#define UMPIC_CURSOR_SIZE  (UMPIC_CURSOR_MAX * UMPIC_CURSOR_MAX * 4u)                       /* 16 KiB */
#define UMPIC_CURSOR_OFF   UMPIC_ALIGN
#define UMPIC_BUF_SIZE     ((UMPIC_MAX_W * UMPIC_MAX_H * 4u + UMPIC_ALIGN - 1u) / UMPIC_ALIGN * UMPIC_ALIGN)
#define UMPIC_BUF_OFF      (UMPIC_CURSOR_OFF + UMPIC_NCURSOR * UMPIC_CURSOR_SIZE)
#define UMPIC_SIZE         ((uint64_t)UMPIC_BUF_OFF + (uint64_t)UMPIC_NBUF * UMPIC_BUF_SIZE)
#define UMPIC_FMT_XRGB8888 1u           /* = UMDISP_FMT_XRGB8888 */
#define UMPIC_NONE         UMPIC_NBUF   /* latest / hold: no buffer */

struct umpic_buf {                      /* device, before it publishes the buffer */
	uint32_t width, height;             /* 1..UMPIC_MAX_W, 1..UMPIC_MAX_H */
	uint32_t stride;                    /* bytes a row: >= width * 4, a multiple of 4; stride * height <= BUF_SIZE */
	uint32_t format;                    /* UMPIC_FMT_XRGB8888 */
	uint64_t seq;                       /* the device's frame number */
};

struct umpic_hdr {
	/* host, once, before the device starts */
	uint32_t magic, version;
	uint64_t size;                      /* UMPIC_SIZE */
	uint32_t nbuf, max_w, max_h, cursor_max;
	uint32_t buf_off, buf_size, cursor_off, cursor_size;
	/* host, while running */
	uint32_t looking;                   /* 1: a viewer is there */
	uint32_t hold;                      /* the buffer the host reads, or UMPIC_NONE */
	/* device */
	uint32_t latest;                    /* the newest whole buffer, or UMPIC_NONE */
	uint32_t _pad;
	struct umpic_buf buf[UMPIC_NBUF];
	uint32_t cur_seq;                   /* odd while the device writes the cursor fields */
	uint32_t cur_show;                  /* 0 hidden, 1 shown */
	uint32_t cur_slot;                  /* image slot, < UMPIC_NCURSOR */
	uint32_t cur_w, cur_h;              /* 1..UMPIC_CURSOR_MAX */
	int32_t  cur_x, cur_y;              /* the image's top-left on the screen (the hot spot already applied) */
	uint32_t cur_gen;                   /* changes whenever the image changes */
};

#endif
