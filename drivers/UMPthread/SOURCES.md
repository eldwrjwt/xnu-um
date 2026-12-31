<!-- SPDX-License-Identifier: BSD-2-Clause-Patent -->
# UMPthread sources

`com.apple.kec.pthread` (libpthread `kern/`) linked statically into the xnu-um image.

## src/ (Apple, APSL 2.0; file headers kept)

- Origin: `$WORK/cache/unixnu-out-macos/feeds/libpthread-4ff01b57`, which is a git checkout
  of Apple's open-source project libpthread, commit `1f4f5265b319111142f1bf3a27d4484ef5a98314`
  ("libpthread-539.100.4"). Copied on 2026-12-21: `kern/` (7 files) plus `include/` and `private/` (headers that
  `kern_internal.h` needs: `pthread/qos.h`, `pthread/qos_private.h`, `sys/qos.h`, `sys/qos_private.h`, `sys/_pthread/*`).
  39 files.
- UniXNU pins libpthread-519.120.4 (c0e60fb5, `UniXNU/feeds.toml`); this copy is the newer 539.100.4 tag, as given in the
  coordinator's instructions. UniXNU's only libpthread patch applies to it with offsets.
- Patch applied in place: `patches/explicit-kernel-address.patch`, verbatim copy of
  `UniXNU/patches/libpthread/explicit-kernel-address.patch` (sha256 e07db8de…). It replaces `NULL` with `0` for
  `user_addr_t` and adds `(uintptr_t)` casts for `psynch_wait_update_owner`; without it clang reports int-conversion errors.

| file | pristine sha256 | after the patch |
|---|---|---|
| kern/kern_init.c | 9d7897291297… | (unchanged) |
| kern/kern_internal.h | 44952631117a… | (unchanged) |
| kern/kern_support.c | 48a21f4c0646… | 4b7f20216723… |
| kern/kern_synch.c | 99f1445afa39… | ade629148e15… |
| kern/kern_trace.h | 3fca52f179ff… | 7bd90948a45f… |
| kern/synch_internal.h | 0ef6d51c695d… | (unchanged) |
| kern/pthread-Info.plist | f3c60af51c72… | (unchanged, not used) |

## xnu-um files (BSD-2-Clause-Patent)

- `umpthread_kern_{init,support,synch}.c`: wrapper TUs that `#include` the sources above.
  - `UM-COMPONENT: kext`: `xnu/build/um-cc.py` compiles them like the real kext. They take XNU's code-generation flags but
    none of its internal defines or include paths. Headers come from the exported `Kernel.framework` in the fakeroot,
    with `KERNEL`/`KERNEL_PRIVATE`.
  - `UM-CFLAGS`: the defines and search paths from libpthread's `xcodescripts/kext.xcconfig`, development variant:
    `XNU_KERNEL_PRIVATE MACH_KERNEL_PRIVATE ABSOLUTETIME_SCALAR_TYPE NEEDS_SCHED_CALL_T __PTHREAD_EXPOSE_INTERNALS__
    MACH_ASSERT DEBUG`, search paths `private include .`, and `-std=gnu11`. UniXNU's `scripts/build-libpthread-kernel.py`
    uses the same set.
- `umpthread_namespace.h`: renames the kext's `pthread_kern` and `current_uthread`, which XNU also defines, as UniXNU
  does. With these renames, no global defined by the 4 objects collides with an XNU object (checked against
  `out/x86_64/link/xnu.defs.byname`). Imports resolve to XNU symbols or to KPI aliases
  (`_kalloc_type_impl` -> `_kalloc_type_impl_external`, `_mach_vm_allocate`, `_vm_fault`, ...) from `all-alias.exp`.
- `umpthread_boot.c`: the builtin-kmod start. It runs at `STARTUP(EARLY_BOOT, STARTUP_RANK_SECOND)` and calls
  `pthread_start(&kmod_info, NULL)`, which calls `pthread_kext_register()`. That happens in `kernel_bootstrap_thread`
  before LOCKDOWN and bsd_init -> pthread_init. UniXNU's `source_pthread_bootstrap.c` uses the same placement.
