#!/bin/sh
# Build daxt (static x86_64 Mach-O, ad-hoc signed) with the tests/userland toolchain and runtime, in xnu-um-dev.
#   tests/skas/guest/build.sh [OUTDIR]    (default: ./build). SPDX-License-Identifier: BSD-2-Clause-Patent
set -e
H=$(cd "$(dirname "$0")" && pwd)
U=${UM_USERLAND:-$H/../../userland}
B=${1:-$H/build}
TC=/opt/unixnu-linux/CommandLineTools/usr/bin
CC="clang-19 -target x86_64-apple-macos26.0"
CF="-O2 -g -ffreestanding -fno-builtin -nostdlib -static -fno-stack-protector -fno-stack-check -fno-pic -mno-red-zone"
CF="$CF -fno-asynchronous-unwind-tables -Wall -Wextra -Werror -I$U"
mkdir -p "$B"
$CC $CF -c "$U/lib/sys.c" -o "$B/sys.o"
$CC -c "$U/lib/start.S" -o "$B/start.o"
$CC $CF -c "$H/daxt.c" -o "$B/daxt.o"
$TC/ld -arch x86_64 -platform_version macos 26.0 26.0 -static -e _start -adhoc_codesign \
    -o "$B/daxt" "$B/daxt.o" "$B/sys.o" "$B/start.o" 2>&1 | grep -v 'directory not found' || true
$TC/otool -hv "$B/daxt" | tail -1
echo "built $B/daxt"
