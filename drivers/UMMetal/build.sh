#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Build the guest side of UMMetal without an Apple SDK (P-G4):
#   $OUT/UMMetal.bundle/Contents/{Info.plist,MacOS/UMMetal}   x86_64 MH_BUNDLE, principal class UMMetalDevice
#   $OUT/umtltest                                             x86_64 guest test tool
# Link stubs: $TBD/*.tbd, generated locally from the user's own dyld cache by scratch/metal/tools/exports.py
# (never copied into this tree). Run inside xnu-um-dev (clang-19, ld64.lld-19), as the calling user:
#   docker run --rm --network=none -u $(id -u):$(id -g) -v $WORK:/k -w /k/xnu-um \
#       xnu-um-dev:latest drivers/UMMetal/build.sh
# Output defaults to $WORK/scratch/metal/build (on disk next to the repo; AGENTS.md: /tmp is RAM).
set -eu
R=$(cd "$(dirname "$0")/../.." && pwd)
D=$R/drivers/UMMetal
TBD=${TBD:-$(dirname "$R")/scratch/metal/sdk/tbd}
OUT=${OUT:-$(dirname "$R")/scratch/metal/build}
CC=${CC:-clang-19}
LD=${LD:-ld64.lld-19}
CFLAGS="-target x86_64-apple-macos26.0 -O2 -g -Wall -Wextra -Werror -ffreestanding -nostdlibinc -I$D/include ${UM_XCFLAGS:-}"
LDFLAGS="-arch x86_64 -platform_version macos 26.0 26.0 -adhoc_codesign"
for t in libSystem libobjc CoreFoundation IOKit Metal; do
	[ -f "$TBD/$t.tbd" ] || { echo "build.sh: no $TBD/$t.tbd (generate with scratch/metal/tools/exports.py tbd)"; exit 1; }
done
mkdir -p "$OUT/obj"
B=$OUT/UMMetal.bundle.new
mkdir -p "$B/Contents/MacOS"
OBJC="-fobjc-runtime=macosx-26.0 -fno-objc-arc -fblocks"
for m in UMMetalDevice UMMetalObjects UMMetalPipeline; do
	$CC $CFLAGS $OBJC -c "$D/bundle/$m.m" -o "$OUT/obj/$m.o"
done
$CC $CFLAGS -std=c11 -c "$D/bundle/umtl_chan.c" -o "$OUT/obj/umtl_chan.o"
$CC $CFLAGS -std=c11 -c "$D/bundle/um_surfwin.c" -o "$OUT/obj/um_surfwin.o"
$LD $LDFLAGS -bundle -o "$B/Contents/MacOS/UMMetal" "$OUT/obj/UMMetalDevice.o" "$OUT/obj/UMMetalObjects.o" "$OUT/obj/UMMetalPipeline.o" \
	"$OUT/obj/umtl_chan.o" "$OUT/obj/um_surfwin.o" \
	"$TBD/libSystem.tbd" "$TBD/libobjc.tbd" "$TBD/CoreFoundation.tbd" "$TBD/IOKit.tbd" "$TBD/Metal.tbd"
cp "$D/bundle/Info.plist" "$B/Contents/Info.plist"
$CC $CFLAGS -fblocks -c "$D/tools/umtltest.c" -o "$OUT/obj/umtltest.o"
$LD $LDFLAGS -execute -o "$OUT/umtltest.new" "$OUT/obj/umtltest.o" \
	"$TBD/libSystem.tbd" "$TBD/libobjc.tbd" "$TBD/CoreFoundation.tbd" "$TBD/Metal.tbd"
# publish atomically (AGENTS.md: replace with mv, never overwrite in place)
if [ -d "$OUT/UMMetal.bundle" ]; then mv "$OUT/UMMetal.bundle" "$OUT/UMMetal.bundle.old.$(date +%s)"; fi
mv "$B" "$OUT/UMMetal.bundle"
mv "$OUT/umtltest.new" "$OUT/umtltest"
echo "ok   $OUT/UMMetal.bundle ($(stat -c %s "$OUT/UMMetal.bundle/Contents/MacOS/UMMetal") bytes), $OUT/umtltest ($(stat -c %s "$OUT/umtltest") bytes)"
