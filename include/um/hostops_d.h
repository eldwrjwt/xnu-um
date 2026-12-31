/*
 * xnu-um: shape D host ops at a fixed table offset (P-D1 PROPOSAL, scratch nthreads; see scratch/nthreads/DESIGN-D.md).
 *
 * Shared by host and kernel. The P-D1 ops no longer follow the last slot of struct um_hostops: that slot moves every
 * time an op is appended to the shared table (nat_swap_state, 1402d7cc, took uevq_open's old slot). They start at
 * UM_HOSTOPS_D_OFF bytes from the table start instead. The bytes between the end of struct um_hostops and
 * UM_HOSTOPS_D_OFF are zero, so a kernel built on a later, longer header reads its own new appended ops there as NULL
 * (absent), never as a shape D op. A host without shape D keeps ops->size = sizeof(struct um_hostops) and has no D area.
 * A host with shape D on sets ops->size = sizeof(struct um_hostops_x).
 *
 * Kernel rule: a shape D op is called only through um_hostop_d(field), which is NULL unless ops->size covers the field
 * (and the slot is non-NULL).
 *
 * The tag beside each entry is its context, see hostops.h.
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#ifndef UM_HOSTOPS_D_SHARED_H
#define UM_HOSTOPS_D_SHARED_H

#include "hostops.h"   /* same directory: host builds without -I include (skas) find it too */

#define UM_HOSTOPS_D_OFF 1024u     /* byte offset of struct um_hostops_d_ops in the table handed to the kernel */
#define UM_UEV_RELEASED 6u         /* uthread_run2 / uthread_collect: still in user mode */
#define UM_COLLECT_WAIT 1u

struct um_hostops_d_ops {
	/* Turn D on. *irq_line = the line (UM_IRQ_DEVICE..63) the host raises when released uthreads have events.
	   -ENOTSUP: the host runs without it (XNU_UM_SKAS_ASYNC unset, or not ring mode). */
	int64_t  (*uevq_open)(uint32_t *irq_line); /* [SLEEP] */
	/* uthread_run, but if no event comes within linger_ns (0 = none) the call returns ev->kind = UM_UEV_RELEASED: the
	   thread keeps running user code with regs applied (regs/ev not filled). Its next event is announced by
	   uevq_pop(cookie) and read by uthread_collect. linger_ns = UINT64_MAX is uthread_run. The host may also return a
	   normal event (always for uthreads it cannot release). A released uthread may not be run or destroyed before
	   uthread_collect returned an event (not RELEASED, not an error). */
	int64_t  (*uthread_run2)(um_uthread_t t, struct um_uregs *regs, struct um_uevent *ev, uint64_t linger_ns,
	                         uint64_t cookie); /* [SLEEP] */
	/* The event of a released uthread, as uthread_run would have returned it. flags UM_COLLECT_WAIT: if it has none
	   yet, interrupt it (UM_UEV_INTERRUPT) and wait (blocks like uthread_run). Without: -EAGAIN if none yet (it stays
	   released). May return UM_UEV_RELEASED again (released anew). *user_ns (may be NULL) = host-measured ns the thread
	   ran user code since it was released. */
	int64_t  (*uthread_collect)(um_uthread_t t, struct um_uregs *regs, struct um_uevent *ev, uint32_t flags,
	                            uint64_t *user_ns); /* [SLEEP] */
	/* Up to max cookies of released uthreads that have an event; each release gives its cookie at most once. Never
	   blocks; callable from irq context. */
	uint32_t (*uevq_pop)(uint64_t *cookies, uint32_t max); /* [IRQ] */
	/* User-mode host priority of t: nice 0..19, 20 = idle class. Lowering it again may fail (-EPERM). */
	int64_t  (*uthread_set_nice)(um_uthread_t t, int32_t nice); /* [SLEEP] */
};

/* The table as laid out for the kernel when shape D is on: base table, zero gap, D ops. */
struct um_hostops_x {
	union {
		struct um_hostops b;
		uint8_t raw[UM_HOSTOPS_D_OFF];
	} u;
	struct um_hostops_d_ops d;
};

_Static_assert(sizeof(struct um_hostops) <= UM_HOSTOPS_D_OFF,
               "struct um_hostops grew into the shape D area: raise UM_HOSTOPS_D_OFF on host and kernel together");
_Static_assert(__builtin_offsetof(struct um_hostops_x, d) == UM_HOSTOPS_D_OFF, "shape D ops must start at UM_HOSTOPS_D_OFF");
_Static_assert((UM_HOSTOPS_D_OFF & 7) == 0, "8-byte slots");

/* size test for one D op of a table whose ops->size is sz (host and kernel use the same rule) */
#define UM_HOSTOPS_D_COVERS(sz, field) \
	((uint64_t)(sz) >= UM_HOSTOPS_D_OFF + __builtin_offsetof(struct um_hostops_d_ops, field) + 8u)

#endif
