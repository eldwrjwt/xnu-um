/*
 * xnu-um: how the kernel reaches the shape D host ops (prototype). The ops, their place in the table and the size test
 * are in the shared header include/um/hostops_d.h.
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#ifndef UM_HOSTOPS_D_H
#define UM_HOSTOPS_D_H

#include <um/hostops_d.h>

/* valid only when um_hostop_d_present(); a slot may still be NULL */
#define UM_OPS_D (&((const struct um_hostops_x *)(const void *)um_ops)->d)
/* uthread_set_nice is the last op: all five are there */
#define um_hostop_d_present() UM_HOSTOPS_D_COVERS(um_ops->size, uthread_set_nice)

#endif
