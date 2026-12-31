#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Build the guest session agents without an SDK: clang-19 + ld64.lld-19 against stub dylibs generated here with the
# real install names (as tests/gpu/guest/build.sh). Run in xnu-um-dev:
#   drivers/UMDisplay/clip/build.sh OUTDIR   -> OUTDIR/umclipd + org.xnu-um.umclipd.plist (clipboard),
#                                               OUTDIR/umresize + org.xnu-um.umresize.plist (viewer-resize follower),
#                                               OUTDIR/agentkick.sh + org.xnu-um.agentkick.plist (launch kick)
# ARCH=x86_64 (default, macOS 26 x86_64) or ARCH=arm64; the sources have no architecture-specific code.
set -euo pipefail
D=$(cd "$(dirname "$0")" && pwd)
O=${1:?usage: build.sh OUTDIR}
A=${ARCH:-x86_64}
mkdir -p "$O/stubs"
CC="clang-19 -target $A-apple-macos26.0"
LD="ld64.lld-19 -arch $A -platform_version macos 26.0 26.0"
stub() {   # define install-name
	$CC -O2 -Wall -Wextra -Werror -fno-builtin ${1:+-D$1} -c "$D/stubs.c" -o "$O/stubs/$3.o"
	$LD -dylib -install_name "$2" -o "$O/stubs/$3" "$O/stubs/$3.o"
}
stub STUB_LIBSYSTEM /usr/lib/libSystem.B.dylib libSystem.B.dylib
stub STUB_COREFOUNDATION /System/Library/Frameworks/CoreFoundation.framework/Versions/A/CoreFoundation CoreFoundation
stub STUB_OBJC /usr/lib/libobjc.A.dylib libobjc.A.dylib
stub "" /System/Library/Frameworks/IOKit.framework/Versions/A/IOKit IOKit
$CC -O2 -Wall -Wextra -Werror -ffreestanding -fno-builtin -fno-stack-protector -c "$D/umclipd.c" -o "$O/umclipd.o"
$LD -execute -e _main -adhoc_codesign -o "$O/umclipd.new" "$O/umclipd.o" "$O/stubs/libSystem.B.dylib" "$O/stubs/IOKit" \
    "$O/stubs/CoreFoundation" "$O/stubs/libobjc.A.dylib"
mv "$O/umclipd.new" "$O/umclipd"
cp "$D/org.xnu-um.umclipd.plist" "$O/org.xnu-um.umclipd.plist.new" && mv "$O/org.xnu-um.umclipd.plist.new" "$O/org.xnu-um.umclipd.plist"
echo "ok   $O/umclipd ($(stat -c %s "$O/umclipd") bytes)"
# umresize (viewer-resize follower): libSystem, IOKit and CoreFoundation only (CoreGraphics is dlopen'ed by its child)
$CC -O2 -Wall -Wextra -Werror -ffreestanding -fno-builtin -fno-stack-protector -c "$D/umresize.c" -o "$O/umresize.o"
$LD -execute -e _main -adhoc_codesign -o "$O/umresize.new" "$O/umresize.o" "$O/stubs/libSystem.B.dylib" "$O/stubs/IOKit" \
    "$O/stubs/CoreFoundation"
mv "$O/umresize.new" "$O/umresize"
cp "$D/org.xnu-um.umresize.plist" "$O/org.xnu-um.umresize.plist.new" && mv "$O/org.xnu-um.umresize.plist.new" "$O/org.xnu-um.umresize.plist"
echo "ok   $O/umresize ($(stat -c %s "$O/umresize") bytes)"
# agentkick (boot-time LaunchDaemon that kickstarts both agents once a console user exists; see agentkick.sh)
for f in agentkick.sh org.xnu-um.agentkick.plist; do
	cp "$D/$f" "$O/$f.new" && mv "$O/$f.new" "$O/$f"
done
echo "ok   $O/agentkick.sh + org.xnu-um.agentkick.plist"
