/*
 * The xnu-um driver KPI (drivers/README.md, PROPOSALS.md P-G2) as UMNet uses it, declared here because
 * xnu/machine/um/um_private.h is not exported to kexts. Resolved by the host kext binder from the kernel symtab.
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#ifndef UMNET_KDEV_H
#define UMNET_KDEV_H

#include <stdint.h>
#include <um/hostops.h>

#ifdef __cplusplus
extern "C" {
#endif
extern const struct um_hostops *um_ops;
typedef void (*um_irq_handler_t)(void *refcon, uint32_t line);
int   um_irq_register(uint32_t line, um_irq_handler_t handler, void *refcon);
void  um_irq_unregister(uint32_t line);
void *um_phystokv(uint64_t pa);
#ifdef __cplusplus
}
#endif

#endif
