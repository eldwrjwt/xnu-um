#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Build ledgertest (macOS 26 x86_64 Mach-O) like msgstress: clang-19 + ld64.lld-19 against a stub libSystem with the
# real install name, ad-hoc signed. Run in xnu-um-dev:   xnu/machine/um/tests/ledger/build.sh OUTDIR
set -euo pipefail
D=$(cd "$(dirname "$0")" && pwd)
O=${1:?usage: build.sh OUTDIR}
mkdir -p "$O"
CC="clang-19 -target x86_64-apple-macos26.0 -O2 -Wall -Wextra -Werror -ffreestanding -fno-builtin -fno-stack-protector"
LD="ld64.lld-19 -arch x86_64 -platform_version macos 26.0 26.0"
$CC -c "$D/stubs.c" -o "$O/stubs.o"
$LD -dylib -install_name /usr/lib/libSystem.B.dylib -o "$O/libSystem.B.dylib" "$O/stubs.o"
$CC -c "$D/ledger.c" -o "$O/ledger.o"
$LD -execute -e _main -adhoc_codesign -o "$O/ledgertest.tmp" "$O/ledger.o" "$O/libSystem.B.dylib"
mv -f "$O/ledgertest.tmp" "$O/ledgertest"
sha256sum "$O/ledgertest"
