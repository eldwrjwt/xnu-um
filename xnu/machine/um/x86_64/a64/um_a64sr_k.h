/*
 * um_a64sr inside the kernel: between um_a64sr.c (osfmk) and um_a64sr_bsd.c. The interface to a64run is um_a64sr.h.
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#ifndef UM_A64SR_K_H
#define UM_A64SR_K_H
#include <mach/mach_types.h>
#include "um_a64sr.h"

struct um_a64_ctx;
extern uint32_t um_a64sr_on;            /* boot-arg um_a64sr, default 0 */
extern bool um_os27;                    /* boot-arg um_os27, default 0: bsd/sys/um_os27.h */
#define UM_A64SR_SIZE_NOW (um_os27 ? UM_A64SR_SIZE27 : UM_A64SR_SIZE)

/* for the current task, but for um_a64sr_exec; errno */
int  um_a64sr_enter(void *root_dir);
bool um_a64sr_filled(void);
int  um_a64sr_check(struct um_a64sr_rep *rep);
/* exec: ENTER and CHECK for a task and map that do not run yet, if root_dir's region is the filled one. *in: it was */
int  um_a64sr_exec(task_t task, vm_map_t map, void *root_dir, struct um_a64sr_rep *rep, bool *in);
int  um_a64sr_leave(void);
/* around the stock call 536: between the two, um_a64sr_current() gives this thread the arm64 region */
int  um_a64sr_map_begin(struct um_a64_ctx **ctx);       /* the caller has tested for root */
void um_a64sr_map_end(struct um_a64_ctx *ctx, int error);
int  um_a64sr_report(char *buf, size_t len);
#endif
