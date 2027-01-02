#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# fakeroot.sh SOURCES OUT: the folder of build headers that xnu/build needs as UNIXNU_FAKEROOT. Not XNU's own headers:
# xnu/build/compile.sh installs those itself. SOURCES: the folder of fetch.sh. No network.
#   AvailabilityVersions   its own install: availability.pl, Availability*.h
#   libplatform            its public and private headers
#   libdispatch            os/*.h as the kernel sees them (unifdef)
#   UniXNU                 TargetConditionals.h, which an SDK has
set -euo pipefail
src=$(realpath "$1") out=$(realpath -m "$2")
[ ! -e "$out/.done" ] || { echo "fakeroot.sh: $out is there"; exit 0; }
tmp=$out.build
mkdir -p "$out" "$tmp"
make -C "$src/AvailabilityVersions" install OBJROOT="$tmp/obj" SYMROOT="$tmp/sym" DSTROOT="$out" \
	CMAKE="$(command -v cmake)" NINJA="$(command -v ninja)" > "$tmp/availability.log" 2>&1 ||
	{ tail -n 30 "$tmp/availability.log" >&2; exit 1; }
tree() { mkdir -p "$2"; cp -R "$1/." "$2/"; }
tree "$src/libplatform/include" "$out/usr/local/include"
tree "$src/libplatform/private" "$out/usr/local/include"
tree "$src/libplatform/private/platform" "$out/System/Library/Frameworks/Kernel.framework/Versions/A/PrivateHeaders/platform"
mkdir -p "$out/usr/local/include/os" "$out/usr/include"
for h in "$src"/libdispatch/os/*.h; do
	unifdef -DKERNEL=1 -DOS_FIREHOSE_SPI=1 -DOS_VOUCHER_ACTIVITY_SPI_TYPES=1 -UOS_VOUCHER_ACTIVITY_SPI \
		-o "$out/usr/local/include/os/${h##*/}" "$h" || [ $? = 1 ]      # 1: something was left out
done
cp "$src/UniXNU/scripts/linux/TargetConditionals.h" "$out/usr/include/"
[ -x "$out/usr/local/libexec/availability.pl" ] || { echo "fakeroot.sh: no availability.pl" >&2; exit 1; }
touch "$out/.done"
echo "fakeroot.sh: $(find "$out" -type f | wc -l) files in $out"
