#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# check-product.sh KERNEL: rc 0 if this image may be promoted, 1 if it is a test build (UM_TESTS=1, xnu/config/um.conf) or
# not a kernel of this tree. Run it on the image before it replaces the live kernel.
[ -f "${1:-}" ] || { echo "check-product: no such file: ${1:-}" >&2; exit 1; }
grep -aqF 'xnu-um: XNU xnu-' "$1" || { echo "check-product: $1 is not an xnu-um kernel" >&2; exit 1; }
if grep -aqF 'TEST BUILD' "$1"; then echo "check-product: $1 is a TEST BUILD: refused" >&2; exit 1; fi
