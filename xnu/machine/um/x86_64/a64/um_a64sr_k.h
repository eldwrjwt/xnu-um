/*
 * um_a64sr inside the kernel: between um_a64sr.c (osfmk) and um_a64sr_bsd.c. The interface to a64run is um_a64sr.h.
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#ifndef UM_A64SR_K_H
#define UM_A64SR_K_H
#include "um_a64sr.h"

struct um_a64_ctx;
extern uint32_t um_a64sr_on;            /* boot-arg um_a64sr, default 0 */

/* all for the current task; errno */
int  um_a64sr_enter(void *root_dir);
int  um_a64sr_check(struct um_a64sr_rep *rep);
int  um_a64sr_leave(void);
/* around the stock call 536: between the two, um_a64sr_current() gives this thread the arm64 region */
int  um_a64sr_map_begin(struct um_a64_ctx **ctx);
void um_a64sr_map_end(struct um_a64_ctx *ctx, int error);
int  um_a64sr_report(char *buf, size_t len);
#endif
