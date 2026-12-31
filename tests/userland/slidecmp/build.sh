#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Build slidecmp (P-PERF5 b strict, test 2) for the macOS 26 x86_64 guest. Run in xnu-um-dev:
#   tests/userland/slidecmp/build.sh OUTDIR   -> OUTDIR/slidecmp (clang-19 + ld64.lld-19 against a stub libSystem
#                                                with the real install name, ad-hoc signed; the tests/bench method)
set -euo pipefail
D=$(cd "$(dirname "$0")" && pwd)
O=${1:?usage: build.sh OUTDIR}
mkdir -p "$O"
CC="clang-19 -target x86_64-apple-macos26.0 -O2 -Wall -Wextra -Werror -ffreestanding -fno-builtin -fno-stack-protector"
LD="ld64.lld-19 -arch x86_64 -platform_version macos 26.0 26.0"
$CC -c "$D/stubs.c" -o "$O/stubs.o"
$LD -dylib -install_name /usr/lib/libSystem.B.dylib -o "$O/libSystem.B.dylib" "$O/stubs.o"
$CC -c "$D/slidecmp.c" -o "$O/slidecmp.o"
$LD -execute -e _main -adhoc_codesign -o "$O/slidecmp.tmp" "$O/slidecmp.o" "$O/libSystem.B.dylib"
mv -f "$O/slidecmp.tmp" "$O/slidecmp"
sha256sum "$O/slidecmp"
