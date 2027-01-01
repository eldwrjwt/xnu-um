/*
 * UMFramebuffer scanout hook (nothing in this tree calls it): another kext points the
 * primary plane at guest pages it holds wired (an IOSurface flipped by the IOAcceleratorFamily2 display pipe), with
 * no link dependency, through IOService::callPlatformFunction on the UMFramebuffer:
 *
 *   "UMDisplaySetScanout"  p1 = const struct umfb_scanout * (NULL: back to the framebuffer's own VRAM)
 *                          p2 = uint32_t * (out: plane req_gen of this flip)
 *   "UMDisplayScanoutDone" p1 = (uintptr_t) req_gen; kIOReturnSuccess once the host latched it (done_gen), else
 *                          kIOReturnBusy
 *   "UMDisplayGetMode"     p1 = struct umfb_mode * (out): the current mode and the panel's physical size; read only.
 *                          kIOReturnNotReady before display0 is attached
 *   "UMDisplayDamage"      p1 = const struct umfb_rect * (pixels of the primary plane the caller wrote from the
 *                          kernel). Kernel writes are not seen by the host's write tracking; this puts the rectangle
 *                          in display0's damage ring (dev_display.h), which the host reads at every vsync. One caller
 *                          at a time (the caller's own lock). kIOReturnNotReady before display0 is attached
 *
 * The caller keeps the pages wired until a later flip is latched. Mode changes return the plane to VRAM.
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#pragma once
#include <stdint.h>

#define UMFB_FN_SET_SCANOUT   "UMDisplaySetScanout"
#define UMFB_FN_SCANOUT_DONE  "UMDisplayScanoutDone"
#define UMFB_FN_GET_MODE      "UMDisplayGetMode"
#define UMFB_FN_DAMAGE        "UMDisplayDamage"

struct umfb_rect { int32_t x0, y0, x1, y1; };   /* [x0, x1) x [y0, y1), as umdisp_rect */

struct umfb_scanout_seg { uint64_t pa, len; };

struct umfb_scanout {
	uint32_t width, height, stride;   /* pixels, pixels, bytes per row */
	uint32_t format;                  /* enum umdisp_format */
	uint32_t nsegs;                   /* page-aligned guest-physical runs, in surface byte order */
	uint32_t _pad;
	const struct umfb_scanout_seg *segs;
};

struct umfb_mode {
	uint32_t width, height;        /* pixels, the current mode */
	uint32_t refresh_mhz;          /* 60000 = 60 Hz */
	uint32_t width_mm, height_mm;  /* physical size; 0 = unknown */
	uint32_t preferred;            /* 1 if the current mode is the host's preferred one */
	uint32_t max_width, max_height;   /* the largest scanout UMDisplaySetScanout takes */
};
