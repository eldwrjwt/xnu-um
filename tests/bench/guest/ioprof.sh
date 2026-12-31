#!/bin/sh
# ioprof.sh [PHASE_S [OPS,.. [REPS [SETTLE_S]]]]: profiled nulltrap phases (perf agent, 2026-12-25): nrt.sh's settle
# (plus SETTLE_S more seconds of sleep), then REPS rounds (default 1) over OPS. Each phase prints
# "@@PERF loopstart nt_OP PHASE_S" (nt_OP_rN when REPS > 1; tools/bench/perfrec.py: host perf + per-thread CPU for
# PHASE_S-3 s) and runs `nulltrap phase OP PHASE_S`, with 4 s idle gaps. Used for the IORegistry split (io_get
# against io_miss / msg_self) and the io_all / io_get / io_search A/Bs.
P=/Library/xnu-um/perf
PH=${1:-20}
OPS=$(echo "${2:-msg_self,io_miss,io_get}" | tr , " ")
REPS=${3:-1}
$P/nrt.sh 1 0.5 300 nop 0
[ "${4:-0}" -gt 0 ] && sleep "$4"
$P/nulltrap list | grep '@@PERF'
r=1
while [ "$r" -le "$REPS" ]; do
	for op in $OPS; do
		l=nt_$op
		[ "$REPS" -gt 1 ] && l=nt_${op}_r$r
		echo "@@PERF loopstart $l $PH"
		$P/nulltrap phase "$op" "$PH"
		sleep 4
	done
	r=$((r + 1))
done
echo "@@PERF ioprof done load=$(/usr/sbin/sysctl -n vm.loadavg)"
