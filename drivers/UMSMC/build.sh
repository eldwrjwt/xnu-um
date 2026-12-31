#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Build UMSMC.kext (P-SMC1..3): an x86_64 MH_KEXT_BUNDLE for the host binder, linked at load time against Apple's
# com.apple.driver.AppleSMC from the boot KC (UMSMC : AppleSMC). Same flags and link as drivers/UMDisplay/build-kexts.sh.
#   $OUT/UMSMC.kext/Contents/{Info.plist,MacOS/UMSMC}
# Run inside xnu-um-xnubuild (needs xnu/out/x86_64 from `xnu/build/build.sh compile`):
#   docker run --rm -u $(id -u):$(id -g) -e HOME=/tmp -v $WORK:/k \
#       -w /k/xnu-um xnu-um-xnubuild:latest drivers/UMSMC/build.sh          (output: $WORK/scratch/smc/kext)
# EXTRA_CFLAGS: added to every compile (e.g. -include <patched um/hostops.h> before P-SMC1 is in include/um).
# Publish: tools/kext-publish.sh $OUT/UMSMC.kext
set -u
R=$(cd "$(dirname "$0")/../.." && pwd)
OBJDIR=${XNU_OBJDIR:-$R/xnu/out/x86_64/obj/DEVELOPMENT_X86_64}
OUT=${OUT:-$(dirname "$R")/scratch/smc/kext}
LD=${LD:-/opt/unixnu-linux/CommandLineTools/usr/bin/ld}
NM=${NM:-/opt/unixnu-linux/CommandLineTools/usr/bin/nm}
OTOOL=${OTOOL:-/opt/unixnu-linux/CommandLineTools/usr/bin/otool}
b="$OUT/UMSMC.kext"
mkdir -p "$b/Contents/MacOS" "$OUT/obj"
objs=()
for s in drivers/UMSMC/UMSMC.cpp drivers/UMSMC/umsmc_kext.c; do
	o="$OUT/obj/$(basename "${s%.*}").o"
	log="${o%.o}.log"
	# shellcheck disable=SC2086
	if ! UM_CC_FORCE=1 python3 "$R/xnu/build/um-cc.py" "$OBJDIR" "$R/$s" "$o" ${EXTRA_CFLAGS:-} > "$log" 2>&1 ||
	   grep -qE "^$R/drivers/[^:]+:[0-9]+:[0-9]+: (warning|error)" "$log"; then
		echo "FAIL compile $s:"; grep -E "(warning|error)" "$log" | head -20
		exit 1
	fi
	objs+=("$o")
done
cp "$R/drivers/UMSMC/kext/Info.plist" "$b/Contents/Info.plist"
T="$b/Contents/MacOS/.UMSMC.tmp.$$"
if ! "$LD" -kext -arch x86_64 -platform_version macos 26.0 26.0 -sectcreate __TEXT __info_plist "$b/Contents/Info.plist" \
	-o "$T" "${objs[@]}" > "$OUT/obj/ld.log" 2>&1; then
	echo "FAIL link:"; grep -v 'directory not found' "$OUT/obj/ld.log" | head -20
	exit 1
fi
mv -f "$T" "$b/Contents/MacOS/UMSMC"   # atomic replace (AGENTS.md)
ft=$("$OTOOL" -hv "$b/Contents/MacOS/UMSMC" | awk 'NR==4 {print $5}')
"$NM" -u "$b/Contents/MacOS/UMSMC" | sort -u > "$OUT/obj/undefined.txt"
# imports from Apple's AppleSMC (resolved from the boot KC entry by the host binder); the rest are kernel KPI
apple=$(grep -cE '^__Z(N|TV)(8AppleSMC|14AppleSMCFamily)' "$OUT/obj/undefined.txt")
echo "ok   UMSMC.kext: $ft, $(stat -c %s "$b/Contents/MacOS/UMSMC") bytes, $(wc -l < "$OUT/obj/undefined.txt") undefined ($apple from AppleSMC; list in $OUT/obj/undefined.txt)"
[ "$ft" = KEXTBUNDLE ] || { echo "FAIL: filetype $ft, want KEXTBUNDLE"; exit 1; }
