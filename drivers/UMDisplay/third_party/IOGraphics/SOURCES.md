<!-- SPDX-License-Identifier: BSD-2-Clause-Patent (this file); vendored headers: APSL, see APPLE_LICENSE -->
# Vendored IOGraphics headers

- Upstream: Apple's open-source project IOGraphics tag `IOGraphics-600`
  (commit 76285384ff0ce63965a21b8023bf6d7e447fcc19, 2026-04-17). Apple Public Source License (`APPLE_LICENSE`).
- Copied unmodified: `IOGraphicsFamily/IOKit/graphics/*` → `include/IOKit/graphics/` (headers only; `tl/osmemory.cpp` dropped).
- Not part of XNU or the MacOSX SDK we have, needed to compile `drivers/UMDisplay` (IOFramebuffer subclass) and
  `drivers/UMGPU` (IOAccelerator subclass) for x86_64.
- `include/IOKit/hidsystem/IOHIDTypes.h` is NOT upstream: a minimal xnu-um shim (BSD-2-Clause-Patent) with only what
  `IOFramebufferShared.h` needs; replace with IOHIDFamily's header when IOHIDFamily is vendored.
- Re-fetch: `git clone --depth 1 --branch IOGraphics-600 Apple's open-source project IOGraphics.
- The IOGraphicsFamily kext itself (IOFramebuffer/IOAccelerator implementation) is open source in the same repo and
  is the planned way to provide those classes in the xnu-um image (built like drivers/UMStorageFamily), or it is loaded
  from the user's macOS 26 Intel BootKernelExtensions.kc.
