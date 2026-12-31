/*
 * kmod_info of the UMHID.kext (drivers/UMDisplay/build-kexts.sh). What Xcode generates as <target>_info.c
 * plus libkmod's _start/_stop: OSKext runs the C++ constructors (OSMetaClass registration) itself, then
 * kmod_info.start; the IOKit personalities in hid/kext/Info.plist do the rest.
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * UM-COMPONENT: kext
 */
#include <mach/mach_types.h>
#include <mach/kmod.h>

static kern_return_t
umhid_kmod_start(kmod_info_t *ki, void *data)
{
	(void)ki;
	(void)data;
	return KERN_SUCCESS;
}

static kern_return_t
umhid_kmod_stop(kmod_info_t *ki, void *data)
{
	(void)ki;
	(void)data;
	return KERN_SUCCESS;
}

/* name and version must match hid/kext/Info.plist (CFBundleIdentifier, CFBundleVersion) */
__attribute__((visibility("default"))) KMOD_EXPLICIT_DECL(org.xnu-um.UMHID, "1.0.0", umhid_kmod_start, umhid_kmod_stop)
