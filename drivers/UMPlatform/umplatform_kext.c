/*
 * kmod_info of the UMPlatform.kext (drivers/UMDisplay/build-kexts.sh): the KextAudit stand-in (KextAudit.cpp).
 * OSKext runs the C++ constructors (OSMetaClass registration) itself, then kmod_info.start; the IOKit
 * personality in kext/Info.plist does the rest.
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * UM-COMPONENT: kext
 */
#include <mach/mach_types.h>
#include <mach/kmod.h>

static kern_return_t
umplatform_kmod_start(kmod_info_t *ki, void *data)
{
	(void)ki;
	(void)data;
	return KERN_SUCCESS;
}

static kern_return_t
umplatform_kmod_stop(kmod_info_t *ki, void *data)
{
	(void)ki;
	(void)data;
	return KERN_SUCCESS;
}

/* name and version must match kext/Info.plist (CFBundleIdentifier, CFBundleVersion) */
__attribute__((visibility("default"))) KMOD_EXPLICIT_DECL(org.xnu-um.UMPlatform, "1.0.0", umplatform_kmod_start, umplatform_kmod_stop)
