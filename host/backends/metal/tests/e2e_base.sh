#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause-Patent
# h24 e2e: llvmpipe's read-only base. From the tier 2 the earlier e2e runs filled (<cache dir>/llvmpipe), make seed-mesa
# builds a seed dir; a fresh VM cache with that seed must log "base verified" and add less to its own tier 2 than the
# first run did; a copy whose manifest names a wrong sha256 must log "without the base: sha256 mismatch" and still
# pass. Directories stay under O (mseed.*, mcache.*), never removed here.
# usage: e2e_base.sh <O dir> <cache dir of the earlier runs> [frames]
set -u
O=$1
C=$2
F=${3:-20}
M=$(cd "$(dirname "$0")/.." && pwd)
leaf() { for x in "$1"/llvmpipe/mesa_shader_cache_sf/*/llvmpipe; do echo "$x"; done; }
test -s "$(leaf "$C")/foz_cache.foz" || { echo "e2e-base: FAIL no tier 2 in $C/llvmpipe"; exit 1; }
d=$(mktemp -d "$O/mseed.XXXXXX")
make --no-print-directory -C "$M" seed-mesa O="$O" SEED_LLVMPIPE="$C/llvmpipe" SEED_DIR="$d" SEED_BOOT=e2e \
	SEED_HOST=e2e > "$d.log" 2>&1 || { cat "$d.log"; echo "e2e-base: FAIL make seed-mesa"; exit 1; }
cat "$d.log"
b=$(mktemp -d "$O/mseed.XXXXXX")
z=0000000000000000000000000000000000000000000000000000000000000000
cp -a "$d/mesa" "$b/mesa" && chmod u+w "$b/mesa" &&
	awk -v z=$z '/^sha256 / && !n { $2 = z; n = 1 } { print }' "$d/mesa/manifest" > "$b/mesa/manifest.new" &&
	mv -f "$b/mesa/manifest.new" "$b/mesa/manifest" &&
	chmod 0400 "$b/mesa/manifest" && chmod 0500 "$b/mesa" && chmod a-w "$b" || { echo "e2e-base: FAIL damaged copy"; exit 1; }
grep '^sha256' "$d/mesa/manifest" "$b/mesa/manifest"
p=$(mktemp -d "$O/mcache.XXXXXX")
echo "e2e-base: fresh VM cache $p with the verified base $d"
XNU_UM_METAL_CACHE=$p XNU_UM_METAL_SEED=$d "$O/test_metald" "$O/xnu-um-metald" "$F" > "$p.log" 2>&1
rc=$?
grep -E "llvmpipe|PASS|FAIL" "$p.log" | head -20
[ $rc = 0 ] || { tail -20 "$p.log"; echo "e2e-base: FAIL test_metald rc $rc (base)"; exit 1; }
grep -q "base verified" "$p.log" || { echo "e2e-base: FAIL no 'base verified'"; exit 1; }
s0=$(stat -c %s "$(leaf "$C")/foz_cache.foz")
s1=$(stat -c %s "$(leaf "$p")/foz_cache.foz" 2>/dev/null || echo 0)
echo "e2e-base: tier 2 of the first runs $s0 bytes, of the run with the base $s1 bytes"
[ "$s1" -lt "$s0" ] || { echo "e2e-base: FAIL the base did not answer (tier 2 not smaller)"; exit 1; }
q=$(mktemp -d "$O/mcache.XXXXXX")
echo "e2e-base: fresh VM cache $q with the damaged manifest $b"
XNU_UM_METAL_CACHE=$q XNU_UM_METAL_SEED=$b "$O/test_metald" "$O/xnu-um-metald" "$F" > "$q.log" 2>&1
rc=$?
grep -E "llvmpipe|PASS|FAIL" "$q.log" | head -20
[ $rc = 0 ] || { tail -20 "$q.log"; echo "e2e-base: FAIL test_metald rc $rc (damaged)"; exit 1; }
grep -q "without the base: sha256 mismatch" "$q.log" || { echo "e2e-base: FAIL no 'sha256 mismatch'"; exit 1; }
echo "e2e-base: PASS"
