<!-- SPDX-License-Identifier: BSD-2-Clause-Patent -->
# xnu-um source provenance (xnu-build agent)

Base tree: pristine **xnu-12377.121.6** (Darwin 25 / macOS 26), commit `ac9718fb`, taken with
`git archive HEAD` from `UniXNU/out/feeds/xnu-3199e8bc` by `xnu/build/prepare-src.sh` into `xnu/src/`.
The macOS-27-patched `$XNU` tree is NOT the base (macOS 26 userspace matches the pristine Darwin 25 kernel).

Applied in `series` order (prepare-src.sh is idempotent: a patch that already reverse-applies is skipped).

| file | origin | sha256 |
|---|---|---|
| unixnu/local-availability.patch | UniXNU/patches/xnu-12377 (verbatim) | fc437034… |
| unixnu/cxx-flag-dependencies.patch | UniXNU/patches/xnu-12377 (verbatim) | 020ff181… |
| unixnu/kernel-sdk-root.patch | UniXNU/patches/xnu-12377 (verbatim) | ce6eb317… |
| unixnu/public-entitlements-header.patch | UniXNU/patches/xnu-12377 (verbatim) | 132dd15c… |
| unixnu/public-entitlements-v2-header.patch | UniXNU/patches/xnu-12377 (verbatim) | 3646aa66… |
| unixnu/external-archive-dependencies.patch | UniXNU/patches/xnu-12377 (verbatim) | 7f6e2e19… |
| um/x86-trap-asm-P-modifier.patch | xnu-um (this agent): `ud1l %P0(%eax)` so upstream LLVM accepts the "p" operand | bfba5d7e… |
| um/x86-vm-param-um-kernel-window.patch | xnu-um (this agent), PROPOSALS.md P-M1 / P-B1 / P-M5: kernel VA window under `XNU_UM` (image 0x010000000000, kext basement from 0x00FF80000000) | d663c728… |
| um/zalloc-pva-low-kernel-va.patch | xnu-um (this agent): zone page pvas: bit 31 marker instead of sign bit (low kernel VAs; x86_64 only) | 996dcf9c… |
| um/bsd-init-umhostfs.patch | xnu-um (this agent): weak `umhostfs_boot_init()` call after `vfsinit()` (UMHostFS option B) | 0aea6c00… |
| um/oscollectioniterator-low-kernel-va.patch | xnu-um (this agent): OSCollectionIterator storage type without pointer top bits | a6f08095… |
| um/smr-hash-low-kernel-va.patch | xnu-um (this agent): smr_hash array decode restores 00 top bits (as XNU library build) | eac01334… |
| um/x86-proc-reg-paravirt.patch | xnu-um (this agent): proc_reg.h inline section -> machine layer `um_proc_reg.h` (paravirtual CR/MSR/hlt) | cd957138… |
| um/pexpert-kcformat-static.patch | xnu-um (this agent), BOOTLOG B9: non-fileset primary KC reported as `KCFormatStatic` under `XNU_UM` (kalloc_type_view_parse) | b0cc321a… |
| um/iokit-setrootmedia-no-block-storage.patch | xnu-um (this agent): `setRootMedia`/`publishHiddenMedia` tolerate missing IOBlockStorageDriver/IOMedia metaclasses under `XNU_UM` (no IOStorageFamily; hostfs root) | 1c7d00eb… |
| um/work-interval-priv-shipped-rule.patch | xnu-um (GPU agent, round 15; reviewed and merged by the machine agent): `work_interval_ctl` CREATE2 takes the privilege rule of Apple's shipped 26.x kernel under `XNU_UM` (behaviour read from the BootKernelExtensions.kc disassembly, no code copied): CA_CLIENT intervals skip PRIV_WORK_INTERVAL; WORK_INTERVAL_FLAG_UNRESTRICTED only with GROUP and type DEFAULT/COREAUDIO/CA_CLIENT (else EINVAL); every other type keeps the check. Without it AppKit aborts at the first scroll-wheel event | a5a01c98… |
| overlay/EXTERNAL_HEADERS/TrustCache/*.h (5) | copied from `$XNU/EXTERNAL_HEADERS/TrustCache` (APSL headers kept); pristine tree lacks them | API.h a8e2994a…, Return.h d15cae97…, Types.h 68f17918…, RawTypes.h 03e945ba…, TypesConfig.h bb46daef… |

Linux-host rewrites applied by prepare-src.sh (not patches, build scripts only):
- `bsd/kern/makesyscalls.sh`: mawk-compatible `\(sy_call_t *\)` regex.
- kextsymboltool: no `lseek` on `/dev/null` output.

Full sha256 values: `sha256sum xnu/patches/unixnu/*.patch xnu/patches/um/*.patch`.
No Apple binaries are used or stored; the kernelcache is not read by the build.
