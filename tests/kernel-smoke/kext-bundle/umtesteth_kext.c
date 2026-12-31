/*
 * kmod_info of UMTestEthernet.kext (tests/kernel-smoke/kext-bundle). OSKext runs the C++ constructors itself, then
 * kmod_info.start; the IOKit personality in Info.plist does the rest.
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * UM-COMPONENT: kext
 */
#include <mach/mach_types.h>
#include <mach/kmod.h>

static kern_return_t
umtesteth_start(kmod_info_t *ki, void *data)
{
	(void)ki;
	(void)data;
	return KERN_SUCCESS;
}

static kern_return_t
umtesteth_stop(kmod_info_t *ki, void *data)
{
	(void)ki;
	(void)data;
	return KERN_SUCCESS;
}

/* name and version must match Info.plist (CFBundleIdentifier, CFBundleVersion) */
__attribute__((visibility("default"))) KMOD_EXPLICIT_DECL(org.xnu-um.test.UMTestEthernet, "1.0.0", umtesteth_start,
    umtesteth_stop)
