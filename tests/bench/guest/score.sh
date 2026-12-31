#!/bin/sh
# score.sh [SECS 10 [SETTLE 30]]: the scheme scorecard (coordinator 2026-12-26: one script every mode runs unchanged,
# ours beside native Linux; tails 05:2x). The same file runs in the guest (CLI boot, BENCH_CMD) and on native Linux
# (tools/bench/score-native.sh sets SB = the Linux scorebench, FINDROOT = the macOS export's System tree).
#   1. SETTLE s ("@@PERF memmark idle" after it: memmon's idle memory), "@@PERF profstart".
#   2. Per op of `scorebench list`: "@@PERF loopstart sc-OP SECS" (perfrec window: host CPU per thread, perf samples),
#      `scorebench phase OP SECS-2` 1 s after it, 2 s of quiet after. Then the tail ops (anontouch msgrpc wakethr
#      wakeproc timer) again with LOAD = 2 x CPUs spinning threads ("sc-OP-ld"): more runnable threads than CPUs.
#   3. find FINDROOT (default /System) and sh8 (8 parallel shells counting to 30000, as cliwork.sh), timed by
#      `scorebench time` ("@@PERF sc time find|sh8 real= user= sys="), each in a loopstart window.
#   3b. SCEN [0] = 1 (3rd argument): the scenario set, each in a loopstart window and timed by `scorebench time`:
#      scen-compute (scorebench scen compute, 1 thread), scen-compute3 (one thread per CPU), scen-compress (LZ77 over
#      the first 2000 files under 1 MiB of FINDROOT/Library/CoreServices, sorted), scen-files (2000 4 KiB files:
#      create, stat, read, in SCENDIR [guest /private/var/tmp/perfbench/tree.scen.PID, which bench.sh trashes after
#      the boot]; nothing removed), scen-shell (/bin/sh: 300 pipelines echo | tr | wc, about 600 processes).
#   4. "@@PERF profstop", "@@PERF memmark end" (memmon's peak covers the whole pass), "@@PERF score done".
#   PRIME [1] (4th argument; coordinator 12-27 05:2x): one unmeasured pass, outside every loopstart window, before each
#      row that reads files or starts programs (find, sh8, scen-compress, scen-shell), so that both sides start with the
#      host page cache and the guest's name / vnode caches warm ("@@PERF sc prime OP real="). Rows from before this
#      change (no "@@PERF sc prime" lines) are cold-start rows: the guest arms ran first and read cold host files.
#   FILES [0] (5th argument; coordinator 12-27 18:0x): after sh8, small-file rows frd4k (open + 4 KiB read + close of
#      FINDROOT/Library/CoreServices/SystemVersion.plist, the same file on both sides) and fwr4k (open + 4 KiB write at
#      offset 0 + close of FWDIR/sb-fwr4k; FWDIR default /private/var/tmp/perfbench, native /tmp; the file is left),
#      then forkexec (fork + exec /usr/bin/true + wait).
# Lines: "@@PERF sc OP ns_per= n= secs= unit= load= [p50= p99= p999= max= nlat=] ..." (tools/bench/score.py reads them).
SB=${SB:-/Library/xnu-um/perf/scorebench}; FINDROOT=${FINDROOT:-/System}
SECS=${1:-10}; SETTLE=${2:-30}; SCEN=${3:-0}; PRIME=${4:-1}; FILES=${5:-0}
prime() {   # prime TAG CMD...: one unmeasured pass (PRIME=1), its output discarded
	[ "$PRIME" = 1 ] || return 0
	ptag=$1; shift
	t0=$(date +%s)
	"$@" > /dev/null 2>&1
	echo "@@PERF sc prime $ptag secs=$(( $(date +%s) - t0 ))"
	sleep 2
}
# CPUs this script may use: nproc (Linux: the container's cpuset), else hw.ncpu / getconf (macOS: the vCPUs)
N=$(nproc 2>/dev/null || /usr/sbin/sysctl -n hw.ncpu 2>/dev/null || getconf _NPROCESSORS_ONLN 2>/dev/null || echo 2)
LOAD=$((2 * N))
echo "@@PERF score begin secs=$SECS settle=$SETTLE ncpu=$N load=$LOAD findroot=$FINDROOT"
sleep "$SETTLE"
echo "@@PERF memmark idle"
echo "@@PERF profstart"
win() {   # win TAG: a perfrec window around the next command
	echo "@@PERF loopstart sc-$1 $SECS"
	sleep 1
}
for op in $($SB list); do
	win "$op"
	$SB phase "$op" $((SECS - 2))
	sleep 2
done
for op in anontouch msgrpc wakethr wakeproc timer; do
	$SB list | grep -qx "$op" || continue
	win "$op-ld"
	$SB phase "$op" $((SECS - 2)) - "$LOAD"
	sleep 2
done
prime find /bin/sh -c "find $FINDROOT -xdev | wc -l"
win find
$SB time find /bin/sh -c "find $FINDROOT -xdev 2>/dev/null | wc -l | sed 's/^ */@@PERF sc find entries=/'"
sleep 2
prime sh8 /bin/sh -c 'for k in 1 2 3 4 5 6 7 8; do /bin/sh -c "n=0; while [ \$n -lt 1000 ]; do n=\$((n + 1)); done" & done; wait'
win sh8
$SB time sh8 /bin/sh -c 'for k in 1 2 3 4 5 6 7 8; do /bin/sh -c "n=0; while [ \$n -lt 30000 ]; do n=\$((n + 1)); done" & done; wait'
sleep 2
if [ "$FILES" = 1 ]; then
	FW=${FWDIR:-/private/var/tmp/perfbench}; mkdir -p "$FW"
	win frd4k
	$SB phase frd4k $((SECS - 2)) "$FINDROOT/Library/CoreServices/SystemVersion.plist"
	sleep 2
	win fwr4k
	$SB phase fwr4k $((SECS - 2)) "$FW/sb-fwr4k"
	sleep 2
	win forkexec
	$SB phase forkexec $((SECS - 2))
	sleep 2
	# process start, same program on both sides (coordinator 28 Dec 08:1x): thread create+join, fork+exit,
	# posix_spawn of scorebench itself
	for op in thrcj forkexit spawnself; do
		win $op
		$SB phase $op $((SECS - 2))
		sleep 2
	done
fi
if [ "$SCEN" = 1 ]; then
	# scenario set (coordinator 2026-12-27): the same source / file tree on both sides, timed by `scorebench time`
	TD=${SCENDIR:-/private/var/tmp/perfbench/tree.scen.$$}; mkdir -p "$TD"
	find "$FINDROOT/Library/CoreServices" -type f -size -1024k 2>/dev/null | sort | head -n 2000 > "$TD/list.txt"
	echo "@@PERF scen list files=$(wc -l < "$TD/list.txt" | tr -d ' ') dir=$TD"
	win scen-compute
	$SB time scen-compute $SB scen compute 400000000 1
	sleep 2
	win scen-compute3
	$SB time scen-compute3 $SB scen compute 400000000 "$N"
	sleep 2
	prime scen-compress $SB scen compress "$TD/list.txt"
	win scen-compress
	$SB time scen-compress $SB scen compress "$TD/list.txt"
	sleep 2
	win scen-files
	$SB time scen-files $SB scen files "$TD/files" 2000
	sleep 2
	prime scen-shell /bin/sh -c 'i=0; while [ $i -lt 30 ]; do echo $i | tr 0-9 a-j | wc -c > /dev/null; i=$((i + 1)); done'
	win scen-shell
	$SB time scen-shell /bin/sh -c 'i=0; while [ $i -lt 300 ]; do echo $i | tr 0-9 a-j | wc -c > /dev/null; i=$((i + 1)); done'
	sleep 2
fi
echo "@@PERF profstop"
echo "@@PERF memmark end"
echo "@@PERF score done"
