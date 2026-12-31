<!-- SPDX-License-Identifier: BSD-2-Clause-Patent -->
# UMCoreCrypto: corecrypto in the xnu-um image (com.apple.kec.corecrypto equivalent)

## License: corecrypto is a local input, never copied into xnu-um

corecrypto-2023 is under Apple's **CORECRYPTO INTERNAL USE LICENSE AGREEMENT** (`License.txt` in the source,
EA1833 03/13/2023). The agreement grants:
- a 90-day, internal-use-only right to copy, compile and run the software, "for the sole purpose of verifying the
  security characteristics and correct functioning of the Apple Software";
- and states "You may not, directly or indirectly, redistribute the Apple Software or any portions thereof."

xnu-um therefore treats it like the kernelcache:
- The source stays outside xnu-um.
  - Default `CORECRYPTO_SRC` = `$WORK/cache/unixnu-out-macos/feeds/corecrypto-2023-c0651bae`, a git checkout of
    `https://github.com/ONLYA/corecrypto-2023` at `11fba65b12d8830630e248dfa8344caf8b065f26`, the pin UniXNU uses
    (`UniXNU/feeds.toml`, `docs/guide/build-kernel.md` "kernel reference set").
  - `xnu/build/corecrypto/build-corecrypto.py` refuses to run if the revision differs, if the checkout is
    modified, or if the source lies inside xnu-um.
  - Nothing from it is copied into xnu-um's source tree. `xnu/out/x86_64/corecrypto/include/corecrypto/*.h` are
    symlinks into the external checkout, and the objects are build products.
- Build products are internal only. This covers `xnu/out/x86_64/corecrypto/**` and any `xnu/out/xnu-um.kernel` linked
  with corecrypto, which is the default whenever the source is present. They contain corecrypto, so do not commit,
  publish or redistribute them.
  - To build an image that is free of corecrypto, use `UM_CORECRYPTO=0 xnu/build/build.sh link`. It falls back to the
    machine layer's interim provider (`xnu/machine/um/um_crypto.c`, `um_aes.c`).
- This directory contains only xnu-um code (BSD-2-Clause-Patent).

## What is built and how (xnu/build/corecrypto/build-corecrypto.py, called by link.sh)

- Sources: the 529 C files of the Xcode target `corecrypto_kext`, read from `corecrypto.xcodeproj` with UniXNU's
  `scripts/pbxproj.py` (used read-only).
- Flags: the same as UniXNU's `scripts/build-corecrypto-14.py`: `-DBUILDKERNEL=1 -DCC_USE_ASM=0 -DNDEBUG=1
  -DCC_DISABLE_RSAKEYGEN=1 -std=gnu99 -fno-vectorize -fno-slp-vectorize -mno-implicit-float`.
  - Compiled through `um-cc.py`'s kext mode: XNU's x86_64 code generation and the exported Kernel.framework headers.
  - Every source directory that has headers is on the include path.
- Namespace: 71 corecrypto globals that XNU also defines (its in-tree `osfmk/corecrypto` subset) are renamed
  `cc14_*`, as UniXNU's `--namespace` does. XNU's callers keep XNU's copies.
- All 529 objects are linked, as in the kext. Imports resolve to XNU, with 2 PPL-only page helpers stubbed because
  `pmap_in_ppl()` is false on x86.
- The provider's code goes into its own section, `__TEXT,__cctext`.

## Start and registration (umcorecrypto_boot.c)

- `STARTUP(EARLY_BOOT, STARTUP_RANK_FIRST)` calls `corecrypto_kext_start(&kmod_info{com.apple.kec.corecrypto 14.0})`.
  This is UniXNU's placement. It runs after SYSCTL and before `vm_map_store_crypto_init` (EARLY_BOOT, RANK_MIDDLE) and
  before LOCKDOWN.
- The FIPS POST runs in full, including the module-integrity HMAC; nothing is skipped and `fips_mode` stays the
  boot-arg default.
  - In the real kext, `ki->address` is the kext's own Mach-O header, and the HMAC covers its `__text`.
  - Here `ki->address` is `__TEXT,__cc_mh`. After the link, `xnu/build/corecrypto/seal-fips-hmac.py` writes into it a
    minimal header whose single `__TEXT,__text` section describes `__cctext`. It also writes HMAC-SHA256 (key 0x00)
    of `__cctext` into `__TEXT,__fips_hmacs`, which is hmacfiletool's job.
  - Hashing the whole image's `__text` fails, because the kernel patches its own text at boot (static_if):
    `MAC generated: B2E3...` vs `In variable: 5471...`, `FAILED: fipspost_post_integrity: -74`.
- After POST, corecrypto registers the following:
  - `register_crypto_functions()`: SHA-1/224/256/384/512, MD5, HMAC, AES ECB/CBC/CTR/GCM/XTS, DES/3DES ECB/CBC,
    ChaCha20-Poly1305, CTS3 padding, RSA make_pub/verify_pkcs1v15, ccrng, random_generate/uniform/kmem_*.
  - `register_and_init_prng()`: the Fortuna kernel PRNG.
  - `kern.prng.*` and `kern.crypto.*` sysctls.
- xnu-12377's `struct crypto_functions` has 13 slots that corecrypto-2023 predates and leaves NULL: `ccdigest_final_fn`,
  `digest_*`, `hmac_*`. umcorecrypto_boot.c fills them with thin adapters over the provider's own entries, then checks:
  - that all 56 slots are non-NULL;
  - a SHA-256 known answer (FIPS 180-2 "abc") through `digest_fn`;
  - HMAC-SHA-256 known answers (RFC 4231 case 2) through `hmac_verify_fn`.
- ECC and other algorithms that are not in the KPI table (ccec, ccrsa sign, ...) are in the image, as in the kext.
  Kexts that link against corecrypto symbols directly would need those symbols exported. The image does not export
  them today.
- When corecrypto is linked, link.sh drops the machine layer's interim provider objects (`um_crypto.c.o`, `um_aes.c.o`).
  `um_crypto_register()` here is a no-op that stands in for theirs in um_start's call.

## Host-verified (scratch boots, `--hostfs root=<runtime root>,ro=1 --boot-args "-v debug=0x14e serial=3 rd=hostfs"`)

```
FIPSPOST_KEXT [...] fipspost_post:141: [FIPSPOST][Module-ID] Apple corecrypto Module v14.0 [Intel, Kernel, Software, SL1]
FIPSPOST_KEXT [...] fipspost_post:186: all tests PASSED (23 ms)
UMCoreCrypto: crypto_functions complete (56 slots, 13 filled by adapters, adapter KATs passed)
UMCoreCrypto: com.apple.kec.corecrypto 14.0 (corecrypto-2023 11fba65) registered (static)
...
xnu-um userland init: PASS, exiting 0
```
These results were seen as follows:
- The POST line and `PASS` were seen on 1, 2 and 4 vCPUs, using the image built before the 13 adapters were added.
- The final image, with the adapters, was booted on 2 vCPUs only.
