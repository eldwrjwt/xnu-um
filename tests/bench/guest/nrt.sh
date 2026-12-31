#!/bin/sh
# nrt.sh [PHASE_S [SETTLE_LOAD [MAXWAIT_S [OPS,.. [NBENCH]]]]]: null round trips (perf agent, "distance to native"). Waits until the
# 1-minute load is below SETTLE_LOAD [0.5] (at most MAXWAIT_S [300] s), runs `nulltrap bench` twice, then each op
# back to back for PHASE_S [16] s with 4 s idle gaps, so the host's periodic XNU_UM_SKAS_STATS dumps that fall inside
# a phase (console.log order) give the host-side split of that op alone.
P=/Library/xnu-um/perf
PH=${1:-16}; SETTLE=${2:-0.5}; MAXW=${3:-300}
OPS=$(echo "${4:-nop,getppid,task_self,reply_pair,mat,cgt_mono,gtod,pipe_pair,msg_self}" | tr , " "); NB=${5:-2}
load1() { /usr/sbin/sysctl -n vm.loadavg | /usr/bin/awk '{print $2}'; }
s0=$(/bin/date +%s)
while :; do
	l=$(load1)
	w=$(( $(/bin/date +%s) - s0 ))
	if /usr/bin/awk -v l="$l" -v s="$SETTLE" 'BEGIN { exit !(l < s) }'; then break; fi
	[ "$w" -ge "$MAXW" ] && break
	sleep 10
done
echo "@@PERF nt settle waited=${w}s load1=$l ncpu=$(/usr/sbin/sysctl -n hw.ncpu) $(/usr/sbin/sysctl -n vm.loadavg)"
$P/nulltrap list
[ "$NB" -ge 1 ] && $P/nulltrap bench 1
[ "$NB" -ge 2 ] && $P/nulltrap bench 1
sleep 4
for op in $OPS; do
	$P/nulltrap phase "$op" "$PH"
	sleep 4
done
echo "@@PERF nt done load=$(/usr/sbin/sysctl -n vm.loadavg)"
