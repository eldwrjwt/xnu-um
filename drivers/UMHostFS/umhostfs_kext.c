/*
 * UMHostFS: kext entry points (only for the kext build; the static kernel build calls
 * umhostfs_boot_init() directly, see INTEGRATION.md).
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * UM-COMPONENT: bsd   (xnu/build/um-cc.py: compile with the flags of XNU's own bsd objects)
 */
#include <mach/mach_types.h>
#include <libkern/libkern.h>
#include <sys/errno.h>

#include "umhostfs.h"

kern_return_t umhostfs_kext_start(kmod_info_t *ki, void *data);
kern_return_t umhostfs_kext_stop(kmod_info_t *ki, void *data);

kern_return_t
umhostfs_kext_start(__unused kmod_info_t *ki, __unused void *data)
{
	return umhostfs_boot_init() == 0 ? KERN_SUCCESS : KERN_FAILURE;
}

kern_return_t
umhostfs_kext_stop(__unused kmod_info_t *ki, __unused void *data)
{
	return umhostfs_fini() == 0 ? KERN_SUCCESS : KERN_FAILURE;
}
