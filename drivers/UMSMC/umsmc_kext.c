/*
 * kmod_info of UMSMC.kext (drivers/UMSMC/build.sh): the virtual Apple SMC (UMSMC.cpp). OSKext runs the C++
 * constructors (OSMetaClass registration) itself, then kmod_info.start; the personality in kext/Info.plist does the rest.
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * UM-COMPONENT: kext
 */
#include <mach/mach_types.h>
#include <mach/kmod.h>

static kern_return_t
umsmc_kmod_start(kmod_info_t *ki, void *data)
{
	(void)ki;
	(void)data;
	return KERN_SUCCESS;
}

static kern_return_t
umsmc_kmod_stop(kmod_info_t *ki, void *data)
{
	(void)ki;
	(void)data;
	return KERN_SUCCESS;
}

/* name and version must match kext/Info.plist (CFBundleIdentifier, CFBundleVersion) */
__attribute__((visibility("default"))) KMOD_EXPLICIT_DECL(org.xnu-um.UMSMC, "1.0.0", umsmc_kmod_start, umsmc_kmod_stop)
