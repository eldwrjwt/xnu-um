#!/bin/sh
# Build the test kext (MH_KEXT_BUNDLE with its Info.plist in __TEXT,__info_plist; P-M7 interim) in
# xnu-um-xnubuild from $R: sh xnu/machine/um/tests/kext/build.sh <outdir>
set -e
R=$(cd "$(dirname "$0")/../../../../.." && pwd)
O=${1:-/tmp/xnu-um-kext}
mkdir -p "$O"
python3 "$R/xnu/build/um-cc.py" "$R/xnu/out/x86_64/obj/DEVELOPMENT_X86_64" "$R/xnu/machine/um/tests/kext/UMTestKext.cpp" "$O/UMTestKext.o" -fapple-kext
LD=$(ls /opt/unixnu-linux/CommandLineTools/usr/bin/ld 2>/dev/null || command -v ld64.lld)
$LD -arch x86_64 -platform_version macos 26.0 26.0 -kext -o "$O/UMTestKext" "$O/UMTestKext.o" \
    -sectcreate __TEXT __info_plist "$R/xnu/machine/um/tests/kext/Info.plist" 2>&1 | grep -v 'directory not found' || true
ls -la "$O/UMTestKext"
