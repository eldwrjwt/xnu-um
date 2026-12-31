#!/bin/sh
# ovr1.sh [PHASE_S]: does a nulltrap ovr_pair phase (QOS_OVERRIDE_DISPATCH + RESET from a dispatch worker) leave a
# vCPU busy after the process exits? (perf agent, 2026-12-25: in hot1 A one vCPU stayed in XNU code and one in user
# code from the ovr_pair phase on.) Settle, CPU snapshot, the qos_self and ovr_pair phases with 20 s idle after each,
# CPU snapshots after each (ps sorted by CPU, top threads of the busiest process).
P=/Library/xnu-um/perf
PH=${1:-12}
NB=${2:-0}   # ovr1.sh PH 1: one full `nulltrap bench` first (as hot1 A's nrt.sh did, wq_req included)
snap() {
	echo "@@PERF ovr snap $1 load=$(/usr/sbin/sysctl -n vm.loadavg)"
	/bin/ps -A -o pid,pcpu,time,comm -r | head -8 | sed "s/^/@@PERF ovr ps $1 /"
	top=$(/bin/ps -A -o pid= -r | head -1 | tr -d ' ')
	/bin/ps -M -o pri,stat,utime,time -p "$top" 2>&1 | head -12 | sed "s/^/@@PERF ovr th $1 /"
}
$P/nrt.sh 1 0.5 300 nop 0
sleep 10
snap base
if [ "$NB" = 1 ]; then
	$P/nulltrap bench 1
	sleep 20
	snap bench
fi
for op in qos_self ovr_pair; do
	$P/nulltrap phase "$op" "$PH"
	sleep 20
	snap "$op"
done
sleep 20
snap end
echo "@@PERF ovr done"
