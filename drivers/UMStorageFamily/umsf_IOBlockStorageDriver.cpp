/* SPDX-License-Identifier: BSD-2-Clause-Patent (this wrapper); src/IOBlockStorageDriver.cpp is Apple's, under the APSL 2.0. */
/*
 * UMStorageFamily: com.apple.iokit.IOStorageFamily (IOStorageFamily-337.100.1) linked statically into xnu-um.
 * UM-COMPONENT: kext  (xnu/build/um-cc.py: built like the real kext, against the exported Kernel.framework headers)
 * UM-CFLAGS: -Iinclude -Isrc -Wno-everything
 *
 * The shim pre-defines the IOUserBlockStorageDevice_kext.h guard (no iig/DriverKit in xnu-um).
 */
#include "include/umsf/IOUserBlockStorageDevice_shim.h"
#include "src/IOBlockStorageDriver.cpp"
