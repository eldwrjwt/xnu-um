#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause-Patent
# gapprof.sh [SETTLE 90 [MICROSECS 20 [FINDSECS 90]]]: where fast mode's remaining gap to native Linux sits
# (coordinator 12-27 10:0x). CLI boot under a continuous perf recording with stubs (perfrec PERFREC_CONT=1
# PERFREC_STUBS=1: shares and counts; the times are from a quiet lane boot). Three windows, each as readprof.sh's
# ("@@PERF loopstart rp-TAG SECS", "@@PERF rp mark TAG-0|TAG-1" around the command, timed by `scorebench time rp-TAG`),
# so tools/bench/flame.py, scratch/perf/rp/rpan.py and flames read them unchanged:
#   orc        scorebench phase orcstat: stat + open + read 4 KiB + close of one small file (SystemVersion.plist)
#   forkexec   scorebench phase forkexec: fork, child execve /usr/bin/true, parent waitpid
#   find-warm  find /System -xdev (as score.sh / readprof.sh), warm: one unmeasured pass first
# Each is primed once outside its window (warm host page cache, guest name / vnode caches, the binaries). Read-only:
# it writes no files. Nothing is deleted.
P=/Library/xnu-um/perf; SB=$P/scorebench
SETTLE=${1:-90}; MS=${2:-20}; FS=${3:-90}
F=/System/Library/CoreServices/SystemVersion.plist
echo "@@PERF gp begin settle=$SETTLE microsecs=$MS findsecs=$FS file=$F"
sleep "$SETTLE"
echo "@@PERF memmark idle"
$SB phase orcstat 2 "$F" | sed 's/^@@PERF sc /@@PERF gp prime /'
$SB phase forkexec 2 | sed 's/^@@PERF sc /@@PERF gp prime /'
t0=$(/bin/date +%s)
find /System -xdev > /dev/null 2>&1
echo "@@PERF gp prime find secs=$(( $(/bin/date +%s) - t0 ))"
sleep 2
echo "@@PERF profstart"
win() {   # win TAG SECS CMD...
	tag=$1; secs=$2; shift 2
	t0=$(/bin/date +%s)
	echo "@@PERF loop""start rp-$tag $secs"
	echo "@@PERF rp mark $tag-0"
	$SB time "rp-$tag" "$@"
	echo "@@PERF rp mark $tag-1"
	el=$(( $(/bin/date +%s) - t0 ))
	[ "$el" -lt "$secs" ] && sleep $((secs - el))
	sleep 2
}
win orc "$MS" $SB phase orcstat $((MS - 4)) "$F"
win forkexec "$MS" $SB phase forkexec $((MS - 4))
win find-warm "$FS" /bin/sh -c "find /System -xdev 2>/dev/null | wc -l | sed 's/^ */@@PERF rp entries find-warm /'"
echo "@@PERF profstop"
echo "@@PERF memmark end"
echo "@@PERF gp done"
