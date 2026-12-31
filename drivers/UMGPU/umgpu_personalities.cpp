/*
 * UMGPU: IOKitPersonalities for the statically linked UMGPUAccelerator (same mechanism as
 * drivers/UMStorageFamily/umsf_personalities.cpp: no OSKext load, so hand them to gIOCatalogue).
 * Call umgpu_register_personalities() from a STARTUP(EARLY_BOOT) hook after PE_init_iokit(),
 * once the IOGraphicsFamily class IOAccelerator (or with UMGPU_BASE_IOSERVICE=1) are in the image.
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * UM-COMPONENT: kext
 */
#include <IOKit/IOCatalogue.h>
#include <IOKit/IOLib.h>
#include <libkern/c++/OSUnserialize.h>
#include <libkern/c++/OSArray.h>
#include <libkern/c++/OSString.h>

static const char umgpu_personalities_xml[] =
    "<array>"
    "<dict>"
    "<key>CFBundleIdentifier</key><string>org.xnu-um.UMGPU</string>"
    "<key>IOClass</key><string>UMGPUAccelerator</string>"
    "<key>IOProviderClass</key><string>IOResources</string>"
    "<key>IOResourceMatch</key><string>IOKit</string>"
    "<key>IOMatchCategory</key><string>UMGPUAccelerator</string>"
    "<key>IOProbeScore</key><integer>1000</integer>"
    "</dict>"
    "</array>";

extern "C" bool umgpu_register_personalities(void);

extern "C" bool
umgpu_register_personalities(void)
{
	OSString *err = NULL;
	OSObject *obj = OSUnserializeXML(umgpu_personalities_xml, &err);
	OSArray *array = OSDynamicCast(OSArray, obj);
	bool ok = array != NULL && gIOCatalogue != NULL && gIOCatalogue->addDrivers(array, true);
	if (!ok) {
		IOLog("UMGPU: personality registration failed (%s)\n", err ? err->getCStringNoCopy() : "addDrivers");
	}
	OSSafeReleaseNULL(obj);
	OSSafeReleaseNULL(err);
	return ok;
}
