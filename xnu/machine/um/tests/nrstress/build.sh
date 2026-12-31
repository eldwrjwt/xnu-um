#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Build nrstress, nacct, srinfo and ciostress (macOS 26 x86_64 Mach-O) like ledgertest: clang-19 + ld64.lld-19 against a stub libSystem with the
# real install name, ad-hoc signed. Run in xnu-um-dev:   xnu/machine/um/tests/nrstress/build.sh OUTDIR
set -euo pipefail
D=$(cd "$(dirname "$0")" && pwd)
O=${1:?usage: build.sh OUTDIR}
mkdir -p "$O"
CC="clang-19 -target x86_64-apple-macos26.0 -O2 -Wall -Wextra -Werror -ffreestanding -fno-builtin -fno-stack-protector"
LD="ld64.lld-19 -arch x86_64 -platform_version macos 26.0 26.0"
$CC -c "$D/stubs.c" -o "$O/stubs.o"
$LD -dylib -install_name /usr/lib/libSystem.B.dylib -o "$O/libSystem.B.dylib" "$O/stubs.o"
$CC -c "$D/nrs.c" -o "$O/nrs.o"
$LD -execute -e _main -adhoc_codesign -o "$O/nrstress.tmp" "$O/nrs.o" "$O/libSystem.B.dylib"
mv -f "$O/nrstress.tmp" "$O/nrstress"
$CC -c "$D/nacct.c" -o "$O/nacct.o"
$LD -execute -e _main -adhoc_codesign -o "$O/nacct.tmp" "$O/nacct.o" "$O/libSystem.B.dylib"
mv -f "$O/nacct.tmp" "$O/nacct"
$CC -c "$D/srinfo.c" -o "$O/srinfo.o"
$LD -execute -e _main -adhoc_codesign -o "$O/srinfo.tmp" "$O/srinfo.o" "$O/libSystem.B.dylib"
mv -f "$O/srinfo.tmp" "$O/srinfo"
$CC -c "$D/cios.c" -o "$O/cios.o"
$LD -execute -e _main -adhoc_codesign -o "$O/ciostress.tmp" "$O/cios.o" "$O/libSystem.B.dylib"
mv -f "$O/ciostress.tmp" "$O/ciostress"
sha256sum "$O/nrstress" "$O/nacct" "$O/srinfo" "$O/ciostress"
