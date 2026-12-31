/*
 * UMFramebuffer scanout hook (F1 step 4, host/backends/gpu/DISPLAYPIPE.md section 11): another kext points the
 * primary plane at guest pages it holds wired (an IOSurface flipped by the IOAcceleratorFamily2 display pipe), with
 * no link dependency, through IOService::callPlatformFunction on the UMFramebuffer:
 *
 *   "UMDisplaySetScanout"  p1 = const struct umfb_scanout * (NULL: back to the framebuffer's own VRAM)
 *                          p2 = uint32_t * (out: plane req_gen of this flip)
 *   "UMDisplayScanoutDone" p1 = (uintptr_t) req_gen; kIOReturnSuccess once the host latched it (done_gen), else
 *                          kIOReturnBusy
 *
 * The caller keeps the pages wired until a later flip is latched. Mode changes return the plane to VRAM.
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#pragma once
#include <stdint.h>

#define UMFB_FN_SET_SCANOUT   "UMDisplaySetScanout"
#define UMFB_FN_SCANOUT_DONE  "UMDisplayScanoutDone"

struct umfb_scanout_seg { uint64_t pa, len; };

struct umfb_scanout {
	uint32_t width, height, stride;   /* pixels, pixels, bytes per row */
	uint32_t format;                  /* enum umdisp_format */
	uint32_t nsegs;                   /* page-aligned guest-physical runs, in surface byte order */
	uint32_t _pad;
	const struct umfb_scanout_seg *segs;
};
