<!-- SPDX-License-Identifier: BSD-2-Clause-Patent -->
# UMCoreCrypto

Apple's corecrypto kext, compiled from Apple's source and linked into the kernel image. `umcorecrypto_boot.c` starts it
as the kernel would start the kext. Without the source the kernel uses the small set in
`xnu/machine/um/policy/um_crypto.c`.

**Licence.** Apple's agreement (`License.txt` in the source) allows internal use for 90 days, "for the sole purpose of
verifying the security characteristics and correct functioning of the Apple Software", and forbids passing on the
software or any part of it. Read it before you use this option.

- Never copy it into this repo, never commit objects made from it.
- A kernel image that contains it stays on your machine.

**Build.** Get the source from Apple yourself and name its folder:

```
CORECRYPTO_SRC=DIR xnu/build/build.sh link       # links it when DIR exists (UM_CORECRYPTO=auto)
UM_CORECRYPTO=1 xnu/build/build.sh link          # stop if it is missing
UM_CORECRYPTO=0 xnu/build/build.sh link          # never use it
```

`xnu/build/corecrypto/build-corecrypto.py` accepts one exact revision of the source, unchanged and outside this repo.
It compiles the files of Apple's kext target in portable C, without assembly. Names that XNU defines too get the prefix
`cc14_`.

**Start.** The kernel calls the kext's start function early. Apple's self tests run completely. For their check of the
module's own code `seal-fips-hmac.py` writes the checksum into the finished image. Then `umcorecrypto_boot.c` fills 13
functions that this older corecrypto does not have, and tests SHA-256 and HMAC against known results.
