/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * UMStorageFamily: metaclass for the abstract IOUserBlockStorageDevice stand-in
 * (see include/umsf/IOUserBlockStorageDevice_shim.h).  Replaces
 * src/IOUserBlockStorageDevice_kext.cpp, which needs iig-generated DriverKit glue.
 * UM-COMPONENT: kext
 * UM-CFLAGS: -Iinclude -Isrc -Wno-everything
 */
#include "include/umsf/IOUserBlockStorageDevice_shim.h"

#define super IOBlockStorageDevice
OSDefineMetaClassAndAbstractStructors(IOUserBlockStorageDevice, IOBlockStorageDevice)

IOPerfControlClient *
IOUserBlockStorageDevice::getPerfControlClient()
{
	return NULL;    /* never reached: no instances exist */
}
