#!/bin/bash
# Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
# run.sh OUT [build|test|time]...: the engine with guest memory behind a table (src/pages.h), against the engine as it is. All three unless named.
# From the environment: EXT, CPUS, JOBS, DRUN, IMAGE as for ../../build.sh, with engine/apply-pages.sh's output in $EXT/engine-pages; TIMECPU, one processor for the times (4); ROUNDS (9).
set -uo pipefail
M=$(cd "$(dirname "$0")/.." && pwd) H=$(cd "$(dirname "$0")/../.." && pwd)
[ $# -ge 1 ] || { echo "usage: run.sh OUT [build|test|time]..."; exit 2; }
mkdir -p "$1" && O=$(realpath -e "$1") || exit 2; shift
[ $# -gt 0 ] || set -- build test time
X=$(realpath -e "${EXT:-$H/../../ext}") || exit 2
for d in engine/src/dynarmic engine-pages/src/dynarmic boost/boost; do [ -d "$X/$d" ] || { echo "$X/$d is missing"; exit 2; }; done
for f in "$@"; do
	case $f in build) m=3g c=${CPUS:-6,7,14,15} ;; test) m=1g c=${CPUS:-6,7,14,15} ;; time) m=1g c=${TIMECPU:-4} ;; *) echo "no $f"; exit 2 ;; esac
	"${DRUN:-$H/../tools/drun.sh}" --name "xnu-um-a64run-pages-$f" --network none --cpuset-cpus="$c" --memory=$m --memory-swap=$m --cap-drop ALL --security-opt no-new-privileges --read-only \
		--tmpfs /tmp:size=256m -u "$(id -u):$(id -g)" -e JOBS="${JOBS:-2}" -e ROUNDS="${ROUNDS:-9}" -v "$X/engine":/dyn:ro -v "$X/engine-pages":/dynp:ro -v "$X/boost":/boost:ro \
		-v "$H/src":/src:ro -v "$H/Makefile":/Makefile:ro -v "$M":/m:ro -v "$O":/o "${IMAGE:-xnu-um-dev:latest}" bash /m/pages/$f-in.sh > "$O/$f.log" 2>&1
	r=$?
	[ $f != build ] && cat "$O/$f.log" || { grep -E 'error|\*\*\*' "$O/$f.log" | head -n 40; echo "build: rc $r, warnings $(grep -c 'warning:' "$O/$f.log"), $(grep '^peak' "$O/$f.log")"; }
	[ $r = 0 ] || exit 1
done
