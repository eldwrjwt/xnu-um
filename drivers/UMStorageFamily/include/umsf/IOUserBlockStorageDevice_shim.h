/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * UMStorageFamily: iig-free stand-in for src/IOUserBlockStorageDevice_kext.h.
 *
 * The real header includes "IOUserBlockStorageDevice.h", which iig generates from
 * src/BlockStorageDeviceDriverKit/IOUserBlockStorageDevice.iig (the DriverKit dext
 * bridge).  xnu-um has no DriverKit and no iig, so no IOUserBlockStorageDevice is
 * ever instantiated.  IOBlockStorageDriver.cpp only needs the class for
 * OSDynamicCast(IOUserBlockStorageDevice, provider) and getPerfControlClient();
 * we declare it abstract (umsf_IOUserBlockStorageDevice.cpp defines the metaclass),
 * so the cast always yields NULL and the dext paths stay dead.
 */
#ifndef _IOUSERBLOCKSTORAGEDEVICE_KEXT_H
#define _IOUSERBLOCKSTORAGEDEVICE_KEXT_H

#include <IOKit/storage/IOBlockStorageDevice.h>

class IOPerfControlClient;

class IOUserBlockStorageDevice : public IOBlockStorageDevice
{
	OSDeclareAbstractStructors(IOUserBlockStorageDevice);
public:
	IOPerfControlClient *getPerfControlClient();
};

#endif /* _IOUSERBLOCKSTORAGEDEVICE_KEXT_H */
