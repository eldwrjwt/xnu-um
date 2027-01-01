<!-- SPDX-License-Identifier: BSD-2-Clause-Patent (this file); vendored headers: APSL, see APPLE_LICENSE -->
# Vendored IOHIDFamily headers

- Upstream: Apple's open-source project IOHIDFamily, tag `IOHIDFamily-2238.120.5`
  (commit e31e90a24c27ad6cbe981650d12a1a4124065b03, 2026-06-15). Apple Public Source License 2.0 (`APPLE_LICENSE`,
  the same APSL 2.0 text as ../IOGraphics; each header carries the APSL header).
- Copied unmodified into `include/IOKit/hid/`: from `IOHIDFamily/`: IOHIDDevice.h, IOHIDKeys.h, IOHIDDeviceKeys.h,
  IOHIDDeviceTypes.h, IOHIDPrivateKeys.h, IOHIDProperties.h, IOHIDEventServiceKeys.h,
  IOHIDEventServiceKeys_Private.h, IOHIDTimeSyncKeys.h, IOHIDUsageTables.h, AppleHIDUsageTables.h.
  Into `include/IOKit/hidsystem/`: `IOHIDSystem/IOKit/hidsystem/IOHIDDescriptorParser.h`.
- `include/HIDDriverKit/IOHIDDevice.h` is NOT upstream: an xnu-um shim (BSD-2-Clause-Patent) for the iig-generated
  header (no iig here). In the kernel the generated class only adds `Dispatch` (an override, no new vtable slot) and
  non-virtual RPC methods, so the vtable layout is the one `IOKit/hid/IOHIDDevice.h` declares.
- Used by `drivers/UMDisplay/hid/UMHIDDevice.cpp` (UMHID.kext), which links against Apple's binary
  com.apple.iokit.IOHIDFamily from the kernel collections at load time.
