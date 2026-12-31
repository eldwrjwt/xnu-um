<!-- SPDX-License-Identifier: BSD-2-Clause-Patent -->
# Where the kernel source and the patches come from

**Base:** Apple's XNU 12377.121.6, commit `ac9718fb` of the checkout that [UniXNU](https://github.com/UniXNU/UniXNU)
makes. `xnu/build/prepare-src.sh` unpacks it to `xnu/src` and applies the patches in the order of `series`.

**From UniXNU, unchanged** (they only make the build work on Linux):

| file | sha256 |
|---|---|
| `unixnu/cxx-flag-dependencies.patch` | `020ff181e766c138ec3cf42b7197a4eb2c74f0afc4c077966e3cb3adbf691c59` |
| `unixnu/external-archive-dependencies.patch` | `7f6e2e1971747e59714c580ce245a47d1aa5217d1a8c09293ee034ba0b350f70` |
| `unixnu/kernel-sdk-root.patch` | `ce6eb317c60db1a5a4e9411029bd014bdc691364ea5ce57ec205faf00cff61ea` |
| `unixnu/local-availability.patch` | `fc43703425115c82a3bdde8621053dd32de1a525e3764b365f5aacfe11897e26` |
| `unixnu/public-entitlements-header.patch` | `132dd15ce3fc31dbe175c2fcf1d9cebcd42559cc1d97391ce2bd11122ffb652b` |
| `unixnu/public-entitlements-v2-header.patch` | `3646aa669c4126b715f5b3504ec6f641a38d15399addbc67ab47308d35245e1c` |

**Headers that Apple's published source leaves out** (copied from UniXNU's XNU tree, Apple's notices kept; `Types.h` is
changed afterwards by `um/trustcache-mutable-runtime-pad.patch`):

| file | sha256 |
|---|---|
| `overlay/EXTERNAL_HEADERS/TrustCache/API.h` | `a8e2994a5b6ec61e3aaab6516d82041f629322a76bb4ee1339a172aaea14417a` |
| `overlay/EXTERNAL_HEADERS/TrustCache/RawTypes.h` | `03e945ba48a3b3400012d42fc1b97fb70bc59835985c2921e8173369e40301bf` |
| `overlay/EXTERNAL_HEADERS/TrustCache/Return.h` | `d15cae97bb0c7cfa690b6ffa71805c7aa0c774e7c0bd23095d6684f564674b44` |
| `overlay/EXTERNAL_HEADERS/TrustCache/Types.h` | `68f179189fb0f5e37f6898c8a0daa80e44b4a05c5a7834e4ae68e05f1ef99c4a` |
| `overlay/EXTERNAL_HEADERS/TrustCache/TypesConfig.h` | `bb46daeff6efe7a7bc701741cbc73690b3ee5036aeac7096cbf269b751f0d1d3` |

**Ours:** everything in `um/`. The changes are under BSD-2-Clause-Patent; the changed files stay under Apple's licence
(APSL). Each patch says at its top what it does, except `vm-fault-um-cow-private*.patch`, which say it in the code.
Overview by subject: [docs/kernel-changes.md](../../docs/kernel-changes.md).

**Changed from UniXNU:** parts of `um/os27-kevent-pager.patch` (https://github.com/UniXNU/UniXNU, commit `bd69c18a676cbd106c6b0ec2ca0903cbbac884a1`),
Copyright (c) 2026, UniXNU contributors. All rights reserved. SPDX-License-Identifier: BSD-2-Clause-Patent.
Licence text: [um/LICENSE.UniXNU](um/LICENSE.UniXNU). The notice also stands in the code at each place. The rest of each patch is ours; the files are Apple's (APSL 2.0).

| our patch | UniXNU file | its sha256 | what we changed |
|---|---|---|---|
| um/os27-kevent-pager.patch (kern_event.c) | patches/xnu-12377/kqueue-wl-discover-only.patch | 8c3b76f8… | only with um_os27=1; a full update also confirms an owner that does not change; with SYNC_WAIT refused |
| um/os27-kevent-pager.patch (vm_apple_protect.c) | patches/xnu-12377/vm-apple-protect-decrypt-err.patch | 85af90ad… | only with um_os27=1 |

`um/work-interval-priv-shipped-rule.patch` follows the behaviour of Apple's released kernel, which was read from its
binary. No code was copied.

**Small edits made by `prepare-src.sh` itself**, for tools on Linux: `bsd/kern/makesyscalls.sh`, `kextsymboltool.c`,
`IOCircularDataQueueImplementation.h`, `libkern/os/base.h`.

The build uses and stores no Apple program.
