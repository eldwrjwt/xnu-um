/*
 * kmod_info of the UMDisplay.kext form (drivers/UMDisplay/build-kexts.sh). What Xcode generates as <target>_info.c
 * plus libkmod's _start/_stop: OSKext runs the C++ constructors (OSMetaClass registration) itself, then
 * kmod_info.start; the IOKit personalities in kext/Info.plist do the rest.
 * Not part of the builtin form: link.sh drops *_kext.c objects from the static image, which registers the
 * personalities from umdisplay_startup.c instead.
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * UM-COMPONENT: kext
 */
#include <mach/mach_types.h>
#include <mach/kmod.h>

static kern_return_t
umdisplay_kmod_start(kmod_info_t *ki, void *data)
{
	(void)ki;
	(void)data;
	return KERN_SUCCESS;
}

static kern_return_t
umdisplay_kmod_stop(kmod_info_t *ki, void *data)
{
	(void)ki;
	(void)data;
	return KERN_SUCCESS;
}

/* name and version must match kext/Info.plist (CFBundleIdentifier, CFBundleVersion) */
__attribute__((visibility("default"))) KMOD_EXPLICIT_DECL(org.xnu-um.UMDisplay, "1.0.0", umdisplay_kmod_start, umdisplay_kmod_stop)
