#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Build UMPCIBridge.kext: an x86_64 MH_KEXT_BUNDLE for the host binder, linked at load time against Apple's
# com.apple.iokit.IOPCIFamily from the boot KC (UMPCISlotBridge : IOPCIHostBridge). Same flags and link as
# drivers/UMSMC/build.sh.
#   $OUT/UMPCIBridge.kext/Contents/{Info.plist,MacOS/UMPCIBridge}
# Run inside xnu-um-xnubuild (needs xnu/out/x86_64 from `xnu/build/build.sh compile`), with OUT= the output folder.
# Publish: tools/kext-publish.sh $OUT/UMPCIBridge.kext
set -u
R=$(cd "$(dirname "$0")/../.." && pwd)
OBJDIR=${XNU_OBJDIR:-$R/xnu/out/x86_64/obj/DEVELOPMENT_X86_64}
OUT=${OUT:?OUT= the output folder}
LD=${LD:-/opt/unixnu-linux/CommandLineTools/usr/bin/ld}
NM=${NM:-/opt/unixnu-linux/CommandLineTools/usr/bin/nm}
OTOOL=${OTOOL:-/opt/unixnu-linux/CommandLineTools/usr/bin/otool}
b="$OUT/UMPCIBridge.kext"
mkdir -p "$b/Contents/MacOS" "$OUT/obj"
objs=()
for s in drivers/UMPCIBridge/UMPCISlotBridge.cpp drivers/UMPCIBridge/umpcibridge_kext.c; do
	o="$OUT/obj/$(basename "${s%.*}").o"
	log="${o%.o}.log"
	if ! UM_CC_FORCE=1 python3 "$R/xnu/build/um-cc.py" "$OBJDIR" "$R/$s" "$o" > "$log" 2>&1 ||
	   grep -qE "^$R/drivers/[^:]+:[0-9]+:[0-9]+: (warning|error)" "$log"; then
		echo "FAIL compile $s:"; grep -E "(warning|error)" "$log" | head -20
		exit 1
	fi
	objs+=("$o")
done
cp "$R/drivers/UMPCIBridge/kext/Info.plist" "$b/Contents/Info.plist"
T="$b/Contents/MacOS/.UMPCIBridge.tmp.$$"
if ! "$LD" -kext -arch x86_64 -platform_version macos 26.0 26.0 -sectcreate __TEXT __info_plist "$b/Contents/Info.plist" \
	-o "$T" "${objs[@]}" > "$OUT/obj/ld.log" 2>&1; then
	echo "FAIL link:"; grep -v 'directory not found' "$OUT/obj/ld.log" | head -20
	exit 1
fi
mv -f "$T" "$b/Contents/MacOS/UMPCIBridge"   # atomic replace (AGENTS.md)
ft=$("$OTOOL" -hv "$b/Contents/MacOS/UMPCIBridge" | awk 'NR==4 {print $5}')
"$NM" -u "$b/Contents/MacOS/UMPCIBridge" | sort -u > "$OUT/obj/undefined.txt"
echo "ok   UMPCIBridge.kext: $ft, $(stat -c %s "$b/Contents/MacOS/UMPCIBridge") bytes, $(wc -l < "$OUT/obj/undefined.txt") undefined (list in $OUT/obj/undefined.txt)"
[ "$ft" = KEXTBUNDLE ] || { echo "FAIL: filetype $ft, want KEXTBUNDLE"; exit 1; }
