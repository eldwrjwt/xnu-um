#!/bin/bash
# Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
# build.sh static|linux OUT [TEST=1]: a64run (see Makefile) in one container without network -> OUT/a64run, OUT/build.log.
# An existing OUT is continued: only what is missing or older is compiled. Take a new OUT when flags or the engine changed.
# From the environment: EXT, the folder that ext/unpack.sh and engine/apply.sh filled (../../ext beside the tree unless given); CPUS (6,7,14,15); JOBS (2);
# DRUN, the container starter (../tools/drun.sh); IMAGE (xnu-um-dev:latest).
set -uo pipefail
H=$(cd "$(dirname "$0")" && pwd)
T=${1:-} TEST=0
case $T in static) M=1280m ;; linux) M=3g ;; *) echo "usage: build.sh static|linux OUT [TEST=1]"; exit 2 ;; esac
[ -n "${2:-}" ] || { echo "usage: build.sh static|linux OUT [TEST=1]"; exit 2; }
case ${3:-} in '') ;; TEST=1) TEST=1 ;; *) echo "only TEST=1"; exit 2 ;; esac
[ "$T$TEST" != linux1 ] || { echo "TEST=1 is for static only"; exit 2; }
X=$(realpath -e "${EXT:-$H/../../ext}") || exit 2
for d in engine/src/dynarmic boost/boost zig/static zig/use zig/cxxabi; do [ -d "$X/$d" ] || { echo "$X/$d is missing: see ext/README.md"; exit 2; }; done
mkdir -p "$2" && O=$(realpath -e "$2") || exit 2
"${DRUN:-$H/../tools/drun.sh}" --name "xnu-um-a64run-$T" --network none --cpuset-cpus="${CPUS:-6,7,14,15}" --memory=$M --memory-swap=$M --cap-drop ALL --security-opt no-new-privileges --read-only \
	--tmpfs /tmp:size=256m -u "$(id -u):$(id -g)" -v "$X/engine":/dyn:ro -v "$H/src":/src:ro -v "$H/static/as":/as:ro -v "$H/static/thr":/thr:ro -v "$H/include":/inc:ro \
	-v "$X/boost":/boost:ro -v "$X/zig/static":/zlib:ro -v "$X/zig/use":/hdr:ro -v "$X/zig/cxxabi":/cxxabi:ro -v "$H/Makefile":/Makefile:ro -v "$O":/o -w /o "${IMAGE:-xnu-um-dev:latest}" \
	bash -c 'make -k -j"$1" -f /Makefile T="$2" TEST="$3"; r=$?; echo "peak $(cat /sys/fs/cgroup/memory.peak)"; exit $r' build "${JOBS:-2}" "$T" "$TEST" > "$O/build.log" 2>&1
r=$?
grep -E "error|\*\*\*|Undefined|referenced from|^  \"_" "$O/build.log" | head -n 70
echo "warnings $(grep -c 'warning:' "$O/build.log"), $(grep '^peak' "$O/build.log")"
if [ $r = 0 ] && [ "$T" = static ]; then
	# header flags; the size of the file's parts; thread variables whose start value is not all zeros (static/thr/st.c ends the program at the first use of one)
	python3 -I "$H/static/check/lc.py" "$O/a64run" && python3 -I "$H/static/check/basesec.py" "$O/a64run" && python3 -I "$H/static/check/emutls.py" "$O/a64run" "$O/map" || r=1
fi
[ $r != 0 ] || sha256sum "$O/a64run"
echo "rc $r"; exit $r
