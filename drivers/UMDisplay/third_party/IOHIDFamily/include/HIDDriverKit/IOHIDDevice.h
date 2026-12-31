/*
 * xnu-um shim for the iig-generated <HIDDriverKit/IOHIDDevice.h> that IOHIDFamily's kernel <IOKit/hid/IOHIDDevice.h>
 * includes (we have no iig). Kernel side only. The generated kernel class adds exactly one virtual, Dispatch, which
 * overrides OSMetaClassBase::Dispatch (no new vtable slot); everything else it declares is non-virtual
 * (_Start/_HandleReport/... RPC entry points and their _Impl), which a subclass never calls. So the IOHIDDevice
 * vtable layout is the one IOKit/hid/IOHIDDevice.h declares, which is what must match the binary IOHIDFamily.
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#ifndef _HIDDRIVERKIT_IOHIDDEVICE_H
#define _HIDDRIVERKIT_IOHIDDEVICE_H
#include <IOKit/hid/IOHIDDeviceTypes.h>

class OSAction;
class IOHIDDevice;

#define IOHIDDevice_Methods                                         \
public:                                                             \
    virtual kern_return_t Dispatch(const IORPC rpc) APPLE_KEXT_OVERRIDE; \
    static kern_return_t _Dispatch(IOHIDDevice * self, const IORPC rpc);

#define IOHIDDevice_KernelMethods

#endif
