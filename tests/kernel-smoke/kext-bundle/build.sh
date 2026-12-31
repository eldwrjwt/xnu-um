#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Build UMTestEthernet.kext (see UMTestEthernet.cpp): an x86_64 MH_KEXT_BUNDLE for xnu-um --kext-bundle.
#   $OUT/UMTestEthernet.kext/Contents/{Info.plist,MacOS/UMTestEthernet}
# Same scheme as drivers/UMNet/build-kext.sh: XNU's kext-mode compile flags (xnu/build/um-cc.py, UM-COMPONENT: kext),
# Apple's open-source IONetworkingFamily headers from drivers/UMNet/third_party (read only), cctools `ld -kext`.
# Run inside xnu-um-xnubuild (needs xnu/out/x86_64 from `xnu/build/build.sh compile`):
#   docker run --rm -u $(id -u):$(id -g) -e HOME=/tmp -v $WORK:/k -w "/k/${R##*/}" \
#       xnu-um-xnubuild:latest tests/kernel-smoke/kext-bundle/build.sh
# OUT defaults to tests/kernel-smoke/build/kext-bundle. Nothing is deleted; files are overwritten in place.
set -u
R=$(cd "$(dirname "$0")/../../.." && pwd)
H="$R/tests/kernel-smoke/kext-bundle"
OBJDIR=${XNU_OBJDIR:-$R/xnu/out/x86_64/obj/DEVELOPMENT_X86_64}
OUT=${OUT:-$R/tests/kernel-smoke/build/kext-bundle}
LD=${LD:-/opt/unixnu-linux/CommandLineTools/usr/bin/ld}
OTOOL=${OTOOL:-/opt/unixnu-linux/CommandLineTools/usr/bin/otool}
NETH="$R/drivers/UMNet/third_party/IONetworkingFamily/include"
name=UMTestEthernet
b="$OUT/$name.kext"
mkdir -p "$b/Contents/MacOS" "$OUT/obj"
objs=()
for s in UMTestEthernet.cpp umtesteth_kext.c; do
	o="$OUT/obj/${s%.*}.o"
	log="${o%.o}.log"
	if ! UM_CC_FORCE=1 python3 "$R/xnu/build/um-cc.py" "$OBJDIR" "$H/$s" "$o" -isystem "$NETH" > "$log" 2>&1 ||
	   grep -qE "^$H/[^/:]+:[0-9]+:[0-9]+: (warning|error)" "$log"; then
		echo "FAIL compile $s:"; grep -E "(warning|error)" "$log" | head -30
		exit 1
	fi
	objs+=("$o")
done
cp "$H/Info.plist" "$b/Contents/Info.plist"
if ! "$LD" -kext -arch x86_64 -platform_version macos 26.0 26.0 -sectcreate __TEXT __info_plist "$b/Contents/Info.plist" \
	-o "$b/Contents/MacOS/$name" "${objs[@]}" > "$OUT/obj/ld.log" 2>&1; then
	echo "FAIL link $name:"; grep -v 'directory not found' "$OUT/obj/ld.log" | head -20
	exit 1
fi
ft=$("$OTOOL" -hv "$b/Contents/MacOS/$name" | awk 'NR==4 {print $5}')
[ "$ft" = KEXTBUNDLE ] || { echo "FAIL $name: filetype $ft, want KEXTBUNDLE"; exit 1; }
echo "ok   $b ($ft, $(stat -c %s "$b/Contents/MacOS/$name") bytes)"
