#!/bin/bash
# Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
# run.sh PART BUILD OUT [x]: one test on BUILD (build.sh's OUT) -> OUT/PART and OUT/PART.log. rc 0 only if the test's own last word is PASS.
# Basic, on BUILD/linux: dyn jit reg exec maps pq moves push fp unit; nosave only when BUILD/linux was built with SAVED=0.
# Saved translations, on BUILD/help: map unmap own exechint later big lazy grow help byexec pages; sums drop fmt refuse load leave mem, these seven also with x: files are mapped, -X (then PARTx).
# From the environment: CPUS (4,12; own wants four), EXT and DRUN as for ../build.sh; NOFILES: programs of byexec's list, or marks of refuse's, that are to stay without files (none);
# OLD: a folder with an older a64run, for leave (times) and byexec (its files must not be used), left out unless given; REF: a folder with an a64run to compare with, needed by pages.
# One container, no network, only our own programs.
set -uo pipefail
M=$(cd "$(dirname "$0")" && pwd) H=$(cd "$(dirname "$0")/.." && pwd)
[ $# = 3 ] || { [ $# = 4 ] && [ "$4" = x ]; } || { echo "usage: run.sh PART BUILD OUT [x]"; exit 2; }
P=$1 B=$(realpath -e "$2") && E=$(realpath -e "${EXT:-$H/../../ext}/engine") || exit 2
W=$(realpath -m "$3") O=$(realpath -m "$3")/$P${4:-}
[ ! -e "$O" ] && [ ! -e "$O.log" ] || { echo "$O exists"; exit 2; }
T=1800 F= S=$M/saved V=()
basic() { IN=/b/$P-in.sh PASS=$1 D=$B/linux V+=(-v "$M/basic":/b:ro -v "$M/programs/linked":/g:ro -v "$B/programs":/d:ro -v "$M/unit":/t:ro); }
saved() { IN=/t/$P-in.sh PASS=$1 D=$B/help V+=(-v "$S/${2:-t}":/t:ro -v "$S/t2":/f:ro -v "$S/n":/n:ro -v "$B/programs":/g:ro -v "$M/programs/linked":/gd:ro); }
case $P in
dyn) basic DYNTEST; V+=(-v "$M/ref":/ref:ro -v "$H/src":/src:ro) ;;
jit) basic JITTEST ;;
nosave) basic NOSAVETEST ;;
reg) basic REGTEST ;;
exec) basic EXECTEST; V+=(-v "$H/src":/src:ro) ;;
maps) basic MAPTEST ;;
pq) basic PQTEST ;;
moves) basic MOVESTEST ;;
push) basic PUSHTEST; V+=(-v "$H/static/as":/as:ro -v "$H/static/thr":/thr:ro) ;;
fp) basic FPTEST ;;
unit) basic UNITTEST; V+=(-v "$H/src":/src:ro -v "$H/static/as":/as:ro -v "$H/static/thr":/thr:ro -v "$E":/dyn:ro) ;;
map) saved MAPTEST ;;
unmap) saved UNMAPTEST; T=5400 ;;
own) saved OWNTIME; T=3600 ;;
exechint) saved EXECHINT ;;
later) saved LATER ;;
big) saved BIGTEST t2 ;;
lazy) saved LAZYTEST t2 ;;
grow) saved "GROW RUN" t2; T=2700 ;;
sums) saved SUMSTEST ;;
fmt) saved FMT3TEST ;;
refuse) saved FMT4TEST ;;
load) saved LOADTEST ;;
leave) saved LEAVETEST ;;
mem) saved MEM ;;
drop) saved DROPTEST ;;
help) saved HELPTEST ;;
byexec) saved BYEXEC; V+=(-v "$B/programs/fd":/usr/lib/dyld:ro -v "$O/db":/private/var/db/xnu-um) ;;
pages) saved PAGES; [ -x "${REF:-}/a64run" ] || { echo "pages: SKIPPED, REF is not given"; exit 3; }; V+=(-v "$(realpath -e "$REF")":/x:ro) ;;
*) echo "no part $P"; exit 2 ;;
esac
case $P in sums|drop|fmt|refuse|load|leave|mem)
	[ -z "${4:-}" ] || F=-X
	V+=(-v "$B/programs":/reg:ro -v "$E/src/dynarmic/backend/x64":/crc:ro -v "$O/private":/private) ;;
*) [ -z "${4:-}" ] || { echo "$P has no x"; exit 2; } ;;
esac
case $P in leave|byexec) [ -z "${OLD:-}" ] || V+=(-v "$(realpath -e "$OLD")":/old:ro) ;; esac
[ -x "$D/a64run" ] && [ -x "$B/programs/d0" ] || { echo "$D or $B/programs is not built"; exit 2; }
mkdir -p "$W" "$O" || exit 2
case $P in byexec) mkdir "$O/db" ;; sums|drop|fmt|refuse|load|leave|mem) mkdir -p "$O/private/var/db/xnu-um" ;; esac
see=
[ $P != grow ] || { python3 -I "$S/forksee.py" "$O.log" > "$O.see" 2>&1 & see=$!; }
{ date -u +"start %FT%TZ"; sha256sum "$D/a64run"
timeout $T "${DRUN:-$H/../tools/drun.sh}" --name "xnu-um-a64run-test" --network none --cpuset-cpus="${CPUS:-4,12}" --memory=2g --memory-swap=2g --cap-drop ALL --security-opt no-new-privileges \
	--read-only --tmpfs /tmp:size=128m -u "$(id -u):$(id -g)" -e M=$F -e NOFILES="${NOFILES:-}" -v "$D":/e:ro "${V[@]}" -v "$O":/o "${IMAGE:-xnu-um-dev:latest}" bash $IN
echo "rc $?"; date -u +"end %FT%TZ"; } 2>&1 | tee "$O.log" | cut -c1-700
[ -z "$see" ] || { wait $see; cat "$O.see"; }
[ "$PASS" = "GROW RUN" ] && PASS="GROW RUN OK" || PASS="$PASS PASS"
grep -q "^$PASS" "$O.log" && grep -q '^rc 0$' "$O.log"
