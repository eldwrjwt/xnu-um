#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Build the tty agent's guest tests: x86_64 Mach-O for macOS 26, clang-19 + ld64.lld-19, linked against stub dylibs
# with the real install names (src/stubs.c; there is no SDK in the images), so at run time dyld binds them to the
# run root's libSystem in the shared cache. Run in xnu-um-dev:   tests/tty/build.sh OUTDIR
set -euo pipefail
D=$(cd "$(dirname "$0")" && pwd)
O=${1:?usage: build.sh OUTDIR}
mkdir -p "$O"
CC="clang-19 -target x86_64-apple-macos26.0 -O2 -Wall -Wextra -Werror -ffreestanding -fno-builtin -fno-stack-protector"
LD="ld64.lld-19 -arch x86_64 -platform_version macos 26.0 26.0"
$CC -c "$D/src/stubs.c" -o "$O/stub_sys.o"
$LD -dylib -install_name /usr/lib/libSystem.B.dylib -o "$O/libSystem.B.dylib" "$O/stub_sys.o"
for t in ptytest; do
	$CC -c "$D/src/$t.c" -o "$O/$t.o"
	$LD -execute -e _main -adhoc_codesign -o "$O/$t" "$O/$t.o" "$O/libSystem.B.dylib"
	echo "ok   $O/$t"
done
