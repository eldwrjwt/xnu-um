#!/bin/bash
# Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
# build.sh OUT [programs|linux|help]...: what run.sh needs. OUT/programs: our arm64 test programs. OUT/linux: a64run for Linux, with the engine's assertions. OUT/help: that build with our own
# user number as root and helper, and one folder for each test build; only what differs is compiled again (needs linux). All three unless named. Each folder must not exist yet.
# SAVED=0: OUT/linux without saved translations, as the product is; for the basic parts of run.sh, not for OUT/help.
# One container after the other, no network. EXT, CPUS, DRUN, IMAGE: as for ../build.sh.
set -uo pipefail
M=$(cd "$(dirname "$0")" && pwd) H=$(cd "$(dirname "$0")/.." && pwd)
[ $# -ge 1 ] || { echo "usage: build.sh OUT [programs|linux|help]..."; exit 2; }
O=$(realpath -m "$1"); shift
[ $# -gt 0 ] || set -- programs linux help
X=$(realpath -e "${EXT:-$H/../../ext}") || exit 2
U=$(id -u) C=(--network none --cpuset-cpus="${CPUS:-6,7,14,15}" --cap-drop ALL --security-opt no-new-privileges --read-only -u "$(id -u):$(id -g)")
I=${IMAGE:-xnu-um-dev:latest}
for f in "$@"; do
	case $f in programs|linux|help) ;; *) echo "no $f"; exit 2 ;; esac
	[ "$f${SAVED:-1}" != help0 ] || { echo "help needs saved translations"; exit 2; }
	mkdir -p "$O" && mkdir "$O/$f" || exit 2
	case $f in
	programs) "${DRUN:-$H/../tools/drun.sh}" --name xnu-um-a64run-programs "${C[@]}" --memory=1g --memory-swap=1g --tmpfs /tmp:size=64m \
		-v "$M/programs":/p:ro -v "$M/saved/n":/n:ro -v "$M/unit":/t:ro -v "$H/src":/src:ro -v "$M":/m:ro -v "$O/$f":/o "$I" bash /m/programs-in.sh > "$O/$f/build.log" 2>&1; r=$? ;;
	linux|help) "${DRUN:-$H/../tools/drun.sh}" --name "xnu-um-a64run-$f" "${C[@]}" --memory=3g --memory-swap=3g --tmpfs /tmp:size=256m -e U="$U" -e ND="${ND:-}" -e SAVED="${SAVED:-1}" \
		-v "$X/engine":/dyn:ro -v "$H/src":/src:ro -v "$X/boost":/boost:ro -v "$H/Makefile":/Makefile:ro -v "$M":/m:ro -v "$O/linux":/linux:ro -v "$O/$f":/o -w /o "$I" \
		bash /m/build-in.sh "$f" > "$O/$f/build.log" 2>&1; r=$? ;;
	esac
	grep -E 'error|\*\*\*' "$O/$f/build.log" | head -n 40
	echo "$f: rc $r, warnings $(grep -c 'warning:' "$O/$f/build.log"), $(grep '^peak' "$O/$f/build.log")"
	[ $r = 0 ] || exit 1
done
echo "BUILD OK"
