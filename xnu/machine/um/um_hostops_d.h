/*
 * xnu-um: shape D host ops (P-D1 PROPOSAL, scratch nthreads; see scratch/nthreads/DESIGN-D.md).
 *
 * The shared include/um/hostops.h does not have them yet: this header appends them after the last slot of
 * struct um_hostops exactly as the proposal does (after the last shared op, cpu_wake today; all slots are 8 bytes, so
 * sizeof(struct um_hostops) is the offset of uevq_open). The ops are present when ops->size covers them.
 * Once P-D1 lands in hostops.h this header goes away.
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#ifndef UM_HOSTOPS_D_H
#define UM_HOSTOPS_D_H

#include <um/hostops.h>

#ifndef UM_HOSTOPS_SHAPE_D
#define UM_UEV_RELEASED 6u         /* uthread_run2 / uthread_collect: still in user mode */
#define UM_COLLECT_WAIT 1u

struct um_hostops_d {
	struct um_hostops base;
	int64_t  (*uevq_open)(uint32_t *irq_line);
	int64_t  (*uthread_run2)(um_uthread_t t, struct um_uregs *regs, struct um_uevent *ev, uint64_t linger_ns,
	    uint64_t cookie);
	int64_t  (*uthread_collect)(um_uthread_t t, struct um_uregs *regs, struct um_uevent *ev, uint32_t flags,
	    uint64_t *user_ns);
	uint32_t (*uevq_pop)(uint64_t *cookies, uint32_t max);
	int64_t  (*uthread_set_nice)(um_uthread_t t, int32_t nice);
};
_Static_assert(__builtin_offsetof(struct um_hostops_d, uevq_open) == sizeof(struct um_hostops),
    "shape D ops must follow the last hostops slot");
#define UM_OPS_D ((const struct um_hostops_d *)(const void *)um_ops)
#define um_hostop_d_present() (um_ops->size >= sizeof(struct um_hostops_d))
#else
/* P-D1 landed in hostops.h */
#define UM_OPS_D um_ops
#define um_hostop_d_present() (um_ops->size >= __builtin_offsetof(struct um_hostops, uthread_set_nice) + 8)
#endif

#endif
