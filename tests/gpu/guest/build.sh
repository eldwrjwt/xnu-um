#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Build the guest test tool umfbtest (x86_64 Mach-O, macOS 26) without an SDK: clang-19 + ld64.lld-19 against
# stub dylibs generated here with the real install names. Run in xnu-um-dev:  tests/gpu/guest/build.sh OUTDIR
set -euo pipefail
D=$(cd "$(dirname "$0")" && pwd)
O=${1:?usage: build.sh OUTDIR}
mkdir -p "$O"
CC="clang-19 -target x86_64-apple-macos26.0"
LD="ld64.lld-19 -arch x86_64 -platform_version macos 26.0 26.0"
$CC -O2 -Wall -Wextra -Werror -DSTUB_LIBSYSTEM -fno-builtin -c "$D/stubs.c" -o "$O/stub_sys.o"
$CC -O2 -Wall -Wextra -Werror -c "$D/stubs.c" -o "$O/stub_iokit.o"
$LD -dylib -install_name /usr/lib/libSystem.B.dylib -o "$O/libSystem.B.dylib" "$O/stub_sys.o"
$LD -dylib -install_name /System/Library/Frameworks/IOKit.framework/Versions/A/IOKit -o "$O/IOKit" "$O/stub_iokit.o"
$CC -O2 -Wall -Wextra -Werror -DSTUB_IOSURFACE -c "$D/stubs.c" -o "$O/stub_iosurface.o"
$CC -O2 -Wall -Wextra -Werror -DSTUB_COREFOUNDATION -c "$D/stubs.c" -o "$O/stub_cf.o"
$LD -dylib -install_name /System/Library/Frameworks/IOSurface.framework/Versions/A/IOSurface -o "$O/IOSurface" "$O/stub_iosurface.o"
$LD -dylib -install_name /System/Library/Frameworks/CoreFoundation.framework/Versions/A/CoreFoundation -o "$O/CoreFoundation" "$O/stub_cf.o"
$CC -O2 -Wall -Wextra -Werror -ffreestanding -fno-builtin -fno-stack-protector -c "$D/umfbtest.c" -o "$O/umfbtest.o"
$LD -execute -e _main -adhoc_codesign -o "$O/umfbtest" "$O/umfbtest.o" "$O/libSystem.B.dylib" "$O/IOKit"
echo "ok   $O/umfbtest"
$CC -O2 -Wall -Wextra -Werror -ffreestanding -fno-builtin -fno-stack-protector -c "$D/umgputest.c" -o "$O/umgputest.o"
$LD -execute -e _main -adhoc_codesign -o "$O/umgputest" "$O/umgputest.o" "$O/libSystem.B.dylib" "$O/IOKit" "$O/IOSurface" \
    "$O/CoreFoundation"
echo "ok   $O/umgputest"
