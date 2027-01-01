/*
 * Kernel-side helpers shared by the xnu-um ring device drivers (UMDisplay, UMHID):
 * the host-ops table and the machine layer's device-irq / physmap services
 * (xnu/machine/um/um_private.h, declared here so drivers can be built "like a kext").
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#ifndef UM_KDEV_H
#define UM_KDEV_H

#include <stdbool.h>
#include <stdint.h>
#include <um/hostops.h>

#ifdef __cplusplus
extern "C" {
#endif

extern const struct um_hostops *um_ops;
/* handler for device line `line` (UM_IRQ_DEVICE + n); runs in interrupt context, must not block */
typedef void (*um_irq_handler_t)(void *refcon, uint32_t line);
int   um_irq_register(uint32_t line, um_irq_handler_t handler, void *refcon);
void  um_irq_unregister(uint32_t line);
void *um_phystokv(uint64_t pa);
/* the display0 instance the boot console already uses (x86_64 machine layer, um_bootfb.c). Weak so the
   drivers also load on a kernel without it; then they open display0 themselves. */
bool  um_bootfb_device(struct um_dev_info *out) __attribute__((weak_import));
/* frame done (um_private.h). Weak for the same reason; all three exist or none */
struct umdisp_shm;
bool  um_framedone_attach(uint32_t dev_id, const volatile struct umdisp_shm *shm) __attribute__((weak_import));
void  um_framedone_viewer(bool on) __attribute__((weak_import));
void  um_framedone_detach(void) __attribute__((weak_import));

#ifdef __cplusplus
}
#endif

/* open a host ring device; returns 0 and the kernel VA of its shared window, or a Darwin errno */
static inline int
um_kdev_open(const char *name, uint32_t want_type, struct um_dev_info *info, void **shm)
{
	if (um_ops == NULL || um_ops->dev_open == NULL) {
		return 19; /* ENODEV */
	}
	int64_t r = um_ops->dev_open(name, info);
	if (r < 0) {
		return (int)-r;
	}
	if (info->type != want_type || info->shm_size == 0) {
		um_ops->dev_close(info->dev_id);
		return 79; /* EFTYPE */
	}
	*shm = um_phystokv(info->shm_pa);
	return *shm ? 0 : 14; /* EFAULT */
}

#endif
