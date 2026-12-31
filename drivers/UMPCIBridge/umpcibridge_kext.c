/*
 * kmod_info of UMPCIBridge.kext (drivers/UMPCIBridge/build.sh): the PCI slot's host bridge (UMPCISlotBridge.cpp).
 * The personality in kext/Info.plist does the rest; nothing to do at load or unload.
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * UM-COMPONENT: kext
 */
#include <mach/mach_types.h>
#include <mach/kmod.h>

static kern_return_t
umpcibridge_start(kmod_info_t *ki, void *data)
{
	(void)ki;
	(void)data;
	return KERN_SUCCESS;
}

static kern_return_t
umpcibridge_stop(kmod_info_t *ki, void *data)
{
	(void)ki;
	(void)data;
	return KERN_SUCCESS;
}

/* name and version must match kext/Info.plist (CFBundleIdentifier, CFBundleVersion) */
__attribute__((visibility("default"))) KMOD_EXPLICIT_DECL(org.xnu-um.UMPCIBridge, "1.0.0", umpcibridge_start,
    umpcibridge_stop)
