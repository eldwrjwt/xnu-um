<!-- SPDX-License-Identifier: BSD-2-Clause-Patent -->
# UMStorageFamily sources

`com.apple.iokit.IOStorageFamily` (IOMedia, IOStorage, IOBlockStorageDevice/Driver, the partition schemes,
IOMediaBSDClient) linked statically into the xnu-um image, so that a block device driver (UMBlock, disk images) can
later publish an `IOBlockStorageDevice` and get the standard IOMedia / partition / `/dev/diskN` stack on top.

## src/ (Apple, APSL 2.0; file headers kept, unmodified)

- Origin: `$WORK/cache/unixnu-out-macos/feeds/IOStorageFamily-a4f5240a`, a git checkout
  of Apple's open-source project IOStorageFamily, commit
  `7edb88fbae296fb7c8ce2f64e115e116e566d51c` (tag `IOStorageFamily-337.100.1`). Copied on 2026-12-21: the 45
  git-tracked files, minus `IconResources/` and the `.xcodeproj`.
  `UniXNU/feeds.toml` lists commit `e45fbe30…` (`ref = "main"`) for this feed. The checkout on disk is at the 337.100.1
  tag. UniXNU does not compile IOStorageFamily from source; it uses the kernelcache's copy.
- `src.sha256` holds the pristine sha256 of every copied file. `cd src && sha256sum -c ../src.sha256` reports
  0 mismatches (host-verified 2026-12-21).

## xnu-um files (BSD-2-Clause-Patent)

- `umsf_<Name>.cpp`: 13 wrapper TUs that `#include "src/<Name>.cpp"`. The 13 are IORequestsPool, IOAppleLabelScheme,
  IOApplePartitionScheme, IOBlockStorageDevice, IOBlockStorageDriver, IOFDiskPartitionScheme, IOFilterScheme,
  IOGUIDPartitionScheme, IOMedia, IOMediaBSDClient, IOPartitionScheme, IOStorage and IORequest.
  - `UM-COMPONENT: kext`: built like the real kext, against the exported Kernel.framework headers.
  - `UM-CFLAGS: -Iinclude -Isrc -Wno-everything`.
- `include/IOKit/storage/*.h`: relative symlinks to `src/`, giving the `<IOKit/storage/...>` paths the sources use.
  - `include/IOKit/perfcontrol/IOPerfControl.h` forwards to XNU's own header.
  - `include/AssertMacros.h` symlinks to `xnu/src/EXTERNAL_HEADERS/AssertMacros.h`, which the macOS SDK provides and
    Kernel.framework does not export.
- DriverKit bridge left out. `src/IOUserBlockStorageDevice_kext.{h,cpp}` need `IOUserBlockStorageDevice.h`, which
  `iig` generates from the `.iig`. xnu-um has neither iig nor DriverKit.
  - `include/umsf/IOUserBlockStorageDevice_shim.h` takes over the `_kext.h` include guard. It declares
    `IOUserBlockStorageDevice` as an abstract `IOBlockStorageDevice` subclass with `getPerfControlClient()`.
  - `umsf_IOUserBlockStorageDevice.cpp` defines the metaclass and a `getPerfControlClient()` that returns NULL.
  - No instance can exist, so `IOBlockStorageDriver`'s `OSDynamicCast(IOUserBlockStorageDevice, provider)` is always
    NULL, and the dext path stays dead.
- `tools/gen-personalities.py` generates `umsf_personalities.inc` from `src/Info.plist`.
  - It applies the plist preprocessing with `TARGET_OS_OSX=1` and adds `CFBundleIdentifier` to each personality, as
    OSKext does.
  - The output is 6 personalities: IOAppleLabelScheme, IOApplePartitionScheme, IOBlockStorageDriver,
    IOFDiskPartitionScheme, IOGUIDPartitionScheme and IOMediaBSDClient.
  - `link.sh` runs `--check` and fails if the .inc is stale.
- `umsf_personalities.cpp` (kext) checks that every `IOClass` is linked in, then calls
  `gIOCatalogue->addDrivers(array, false)`.
  - `IOCatalogue::isModuleLoaded()` only loads a kext for `CFBundleIdentifierKernel`, so matching instantiates the
    statically linked classes.
- `umsf_startup.c` (osfmk) runs `STARTUP(EARLY_BOOT, STARTUP_RANK_THIRD)`: after `PE_init_iokit()`, and after
  UMCoreCrypto and UMPthread.
  - IOStorageFamily has no kmod start routine. Its metaclasses, and the `IOMediaBSDClientGlobals` constructor
    (`devsw_add(-1, ...)`), run as static initialisers of the kernel image in `OSlibkernInit()`.

Host-verified (2026-12-21, x86_64, `--hostfs root=... rd=hostfs`):
- The log shows `UMStorageFamily: com.apple.iokit.IOStorageFamily 2.1 (IOStorageFamily-337.100.1) registered (static),
  6 personalities`.
- `/sbin/launchd` PASS on 1, 2 and 4 vCPUs.
- The hostfs root is now reported as `BSD root: hostfs, major 2, minor 0` (it was major 1). The likely reason, not
  verified, is that IOMediaBSDClient's `devsw_add(-1)` now takes the first free major.
- No IOBlockStorageDevice provider exists yet, so none of the personalities has matched.
