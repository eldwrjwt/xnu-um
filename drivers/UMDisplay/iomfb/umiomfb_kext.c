/*
 * kmod_info of UMIOMFB.kext (drivers/UMDisplay/iomfb/build.sh), as umdisplay_kext.c: OSKext runs the
 * C++ constructors, then kmod_info.start; the personality in kext/Info.plist does the rest.
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * UM-COMPONENT: kext
 */
#include <mach/mach_types.h>
#include <mach/kmod.h>

static kern_return_t
umiomfb_kmod_start(kmod_info_t *ki, void *data)
{
	(void)ki;
	(void)data;
	return KERN_SUCCESS;
}

static kern_return_t
umiomfb_kmod_stop(kmod_info_t *ki, void *data)
{
	(void)ki;
	(void)data;
	return KERN_SUCCESS;
}

/* name and version must match kext/Info.plist (CFBundleIdentifier, CFBundleVersion) */
__attribute__((visibility("default"))) KMOD_EXPLICIT_DECL(org.xnu-um.UMIOMFB, "1.0.0", umiomfb_kmod_start, umiomfb_kmod_stop)
