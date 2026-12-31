/*
 * UMIOMFB present ops: how a finished swap reaches the screen. One op is installed at start; another
 * (later a present through an external GPU device) can replace it without touching the user client.
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#ifndef UMIOMFB_PRESENT_H
#define UMIOMFB_PRESENT_H

#include <IOKit/IOService.h>
#include "umiomfb_swap.h"

struct umiomfb_present_ops {
	const char *name;
	/* `task` is the swapping client's: surface ids are looked up as that task sees them. */
	IOReturn (*present)(const struct umiomfb_swap *swap, task_t task);
};

/* "pages": layer 0's IOSurface, looked up by id, is shown zero-copy: its wired
 * pages become UMFramebuffer's primary plane (UMDisplaySetScanout, ../umfb_scanout.h). Needs
 * IOSurfaceRoot (26's IOSurface.kext) and `framebuffer` (UMFramebuffer, retained by the op).
 * Returns the op if IOSurfaceRoot is already published. Otherwise NULL, and a first-publish
 * notification for IOSurfaceRoot calls `late` with the op once it appears (s26rg-a0: IOSurfaceRoot
 * started after UMIOMFB); `late` must install it atomically. */
const struct umiomfb_present_ops *umiomfb_present_pages(IOService *framebuffer,
    void (*late)(const struct umiomfb_present_ops *op));

#endif /* UMIOMFB_PRESENT_H */
