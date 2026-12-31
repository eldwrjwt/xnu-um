#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Build UMNet.kext: an x86_64 MH_KEXT_BUNDLE linked at load time against Apple's binary
# com.apple.iokit.IONetworkingFamily 3.4 (boot KC) and the kernel KPIs.
#   $OUT/UMNet.kext/Contents/{Info.plist,MacOS/UMNet}     UMNetController.cpp + umnet_kext.c
# Objects use XNU's kext-mode flags (xnu/build/um-cc.py, UM-COMPONENT: kext: -mkernel -fapple-kext); the link is
# cctools `ld -kext`, with Info.plist also embedded as __TEXT,__info_plist. Same scheme as drivers/UMDisplay.
# Run inside xnu-um-xnubuild (needs xnu/out/x86_64 from `xnu/build/build.sh compile`):
#   docker run --rm -u $(id -u):$(id -g) -e HOME=/tmp -v $WORK:/k -w /k/xnu-um \
#       xnu-um-xnubuild:latest drivers/UMNet/build-kext.sh
# OUT defaults to the net agent's scratch dir (on disk, not /tmp).
set -u
R=$(cd "$(dirname "$0")/../.." && pwd)
OBJDIR=${XNU_OBJDIR:-$R/xnu/out/x86_64/obj/DEVELOPMENT_X86_64}
OUT=${OUT:-$(dirname "$R")/scratch/net/kexts}
LD=${LD:-/opt/unixnu-linux/CommandLineTools/usr/bin/ld}
NM=${NM:-/opt/unixnu-linux/CommandLineTools/usr/bin/nm}
OTOOL=${OTOOL:-/opt/unixnu-linux/CommandLineTools/usr/bin/otool}
name=UMNet
b="$OUT/$name.kext"
mkdir -p "$b/Contents/MacOS" "$OUT/obj/$name"
objs=()
for s in drivers/UMNet/UMNetController.cpp drivers/UMNet/umnet_kext.c; do
	o="$OUT/obj/$name/$(basename "${s%.*}").o"
	log="${o%.o}.log"
	if ! UM_CC_FORCE=1 python3 "$R/xnu/build/um-cc.py" "$OBJDIR" "$R/$s" "$o" -isystem "$R/drivers/UMNet/third_party/IONetworkingFamily/include" > "$log" 2>&1 ||
	   grep -qE "^$R/drivers/UMNet/[^/:]+:[0-9]+:[0-9]+: (warning|error)" "$log"; then
		echo "FAIL compile $s:"; grep -E "(warning|error)" "$log" | grep -E "^$R/drivers/UMNet/[^/:]+:|error" | head -30
		exit 1
	fi
	objs+=("$o")
done
cp "$R/drivers/$name/kext/Info.plist" "$b/Contents/Info.plist"
if ! "$LD" -kext -arch x86_64 -platform_version macos 26.0 26.0 -sectcreate __TEXT __info_plist "$b/Contents/Info.plist" \
	-o "$b/Contents/MacOS/$name" "${objs[@]}" > "$OUT/obj/$name/ld.log" 2>&1; then
	echo "FAIL link $name:"; grep -v 'directory not found' "$OUT/obj/$name/ld.log" | head -20
	exit 1
fi
ft=$("$OTOOL" -hv "$b/Contents/MacOS/$name" | awk 'NR==4 {print $5}')
"$NM" -u "$b/Contents/MacOS/$name" | sort -u > "$OUT/obj/$name/undefined.txt"
echo "ok   $name.kext: $ft, $(stat -c %s "$b/Contents/MacOS/$name") bytes, $(wc -l < "$OUT/obj/$name/undefined.txt") undefined (list in $OUT/obj/$name/undefined.txt)"
[ "$ft" = KEXTBUNDLE ] || { echo "FAIL $name: filetype $ft, want KEXTBUNDLE"; exit 1; }
