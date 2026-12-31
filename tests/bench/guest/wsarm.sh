#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause-Patent
# wsarm.sh [SETTLE 60 [ROUNDS 4 [SECS 8 [WSECS 40]]]]: fault arm (coordinator 12-27 13:5x, B): shimstudy's start-up
# working sets, existing run-time switch machdep.um.ws (0 off, 3 exec + fork; read at a task's first return to user
# after exec / fork), existing kernel (shimstudy ws7), no condition changed. Warm-up with ws=3 (every program needs two
# sample runs; learning only while on), then ROUNDS rounds of forkexec windows, ws=0 then 3 in odd rounds, 3 then 0 in
# even ones. Each window "fw<WS>r<R>" is untraced and watched by the host (scratch/perf/gc/tgwatch.py + thrcsw4.py:
# container CPU, PSI, memory, new stubs' RSS / page tables; XNU_UM_SKAS_STATS=2 gives round trips by kind). Counters
# are read just outside each window (after loopstart, before mark -0; after mark -1), one named key at a time:
#   machdep.um.stats (as_batch calls, ops, fast faults, vm faults, fault-around pages), machdep.um.fastfault (fast
#   faults by cause: ref, mod, resend = host mirror behind, nested = lazy shared region), machdep.um.ws_st, and vm_stat
#   (zero fill, COW, translation faults, pageins; global). Writes no files. Nothing is deleted.
P=/Library/xnu-um/perf; SB=$P/scorebench
SETTLE=${1:-60}; R=${2:-4}; SECS=${3:-8}; WSECS=${4:-40}
st() { /usr/sbin/sysctl -x machdep.um.stats | sed 's/.*Dump://' | tr -d ' '; }
vms() { /usr/bin/vm_stat | /usr/bin/awk -F: '/zero filled/{z=$2} /[Cc]opy-on-write/{c=$2} /Translation faults/{t=$2} /^Pageins/{p=$2} END{gsub(/[ .]/,"",z); gsub(/[ .]/,"",c); gsub(/[ .]/,"",t); gsub(/[ .]/,"",p); printf "zf=%s cow=%s tf=%s pin=%s", z, c, t, p}'; }
ctr() { echo "@@WSC $1 st=$(st) $(vms) ff=$(/usr/sbin/sysctl -n machdep.um.fastfault | tr ' ' ',') ws_st=$(/usr/sbin/sysctl -n machdep.um.ws_st | tr ' ' ',')"; }
echo "@@PERF tg begin wsarm settle=$SETTLE rounds=$R secs=$SECS ncpu=$(/usr/sbin/sysctl -n hw.ncpu) ws=$(/usr/sbin/sysctl -n machdep.um.ws)"
sleep "$SETTLE"
/usr/sbin/sysctl machdep.um.ws=3 > /dev/null
$SB phase forkexec 3 | sed 's/^@@PERF sc /@@PERF tg warm /'
$SB phase forkexec 2 | sed 's/^@@PERF sc /@@PERF tg warm /'
sleep 2
uwin() {   # uwin WS ROUND: one forkexec window with machdep.um.ws=WS
	tag=fw$1r$2
	/usr/sbin/sysctl machdep.um.ws=$1 > /dev/null
	$SB phase forkexec 1 | sed "s/^@@PERF sc /@@PERF tg prime $tag /"
	echo "@@PERF loop""start tgs-$tag $WSECS"
	ctr $tag-0
	sleep 3
	echo "@@PERF tg mark $tag-0"
	$SB phase forkexec "$SECS" | sed "s/^@@PERF sc /@@PERF tg win $tag /"
	echo "@@PERF tg mark $tag-1"
	ctr $tag-1
	sleep 4
}
r=1
while [ $r -le "$R" ]; do
	if [ $((r % 2)) = 1 ]; then uwin 0 $r; uwin 3 $r; else uwin 3 $r; uwin 0 $r; fi
	r=$((r + 1))
done
/usr/sbin/sysctl machdep.um.ws=0 > /dev/null
echo "@@WSC end ws_st=$(/usr/sbin/sysctl -n machdep.um.ws_st | tr ' ' ',')"
echo "@@PERF tg done"
