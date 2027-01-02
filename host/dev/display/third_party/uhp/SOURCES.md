<!-- SPDX-License-Identifier: BSD-2-Clause-Patent -->
# UHP header

The wire format of OSPrism's Unified Host Protocol, used by `host/dev/display/uhp.c` and `tests/gpu/test_uhp.c`.

- Origin: https://github.com/eldwrjwt/osprism, commit `cf5a63c3aac5bd7b863b9a35dfabd46fe8b3a682` (UHP v1-draft, `UHP_DRAFT_REV` 4).
- Licence: Apache-2.0. The notice in the header is kept and the licence text is in `LICENSE`, both unchanged.

| file here | file there | sha256 |
|---|---|---|
| uhp_v1.h | uhp-proto/include/uhp_v1.h | 8141d82b6032af1185d08878414b031cc2be003134f450bc27d0c5bd6de72427 |
| LICENSE | LICENSE | cfc7749b96f63bd31c3c42b5c471bf756814053e847c10f3eb003417bc523d30 |

Both sides of a connection must have the same draft revision. Replace the header only together with the code that uses
it. No other file of OSPrism is used here.
