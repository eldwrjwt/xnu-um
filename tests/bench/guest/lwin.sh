#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause-Patent
# tests/bench/guest/lwin.sh [DUR_S [STEP_S [WAIT_DOCK]]]: guest load window for the run-queue overload study (GUI load
# 58 -> 408 on 3 vCPUs, 2026-12-24). Pair it with a host that prints the SKAS profile periodically
# (XNU_UM_SKAS_STATS=10: per-vCPU wall split) and scratch/perf/cgcpu.py on the host (container / host CPU).
# Every STEP_S [20] s for DUR_S [420] s from the Dock (+0 s; WAIT_DOCK [1] waits up to 600 s):
#   "@@PERF lw t=<uptime s> load=<1 5 15> schedlat=<machdep.um.schedlat>", the top 5 processes by CPU (ps -r),
#   `sbtime spin 200` (does a spinning thread get a CPU?) and `sbtime init` (sandbox_init of a small profile).
# No thread-enumerating tools (ps -M, sample): a host crash (EXIT=139) followed a ps -axM census on prom6.
DUR=${1:-420}; STEP=${2:-20}; WAITD=${3:-1}
P=/Library/xnu-um/perf
if [ "$WAITD" = 1 ]; then
	n=0
	while ! /bin/ps -axo uid=,ucomm= | grep -E -q '^ *501 +Dock *$'; do
		n=$((n + 1)); [ $n -gt 300 ] && { echo "@@PERF lw no Dock after 600 s"; break; }
		sleep 2
	done
	echo "@@PERF lw dock"
fi
up() { b=$(/usr/sbin/sysctl -n kern.boottime | sed 's/^{ sec = \([0-9]*\),.*/\1/'); echo $(( $(/bin/date +%s) - b )); }
s0=$(/bin/date +%s)
while [ $(( $(/bin/date +%s) - s0 )) -le "$DUR" ]; do
	echo "@@PERF lw t=$(up) load=$(/usr/sbin/sysctl -n vm.loadavg | tr -d '{}' | awk '{print $1, $2, $3}') schedlat=$(/usr/sbin/sysctl -n machdep.um.schedlat 2>&1)"
	/bin/ps -axro pcpu=,ucomm= | head -5 | tr -s ' ' | sed 's/^/@@PERF lw top /'
	echo "@@PERF sbarm spin"; $P/sbtime spin 200
	echo "@@PERF sbarm init"; $P/sbtime init
	sleep "$STEP"
done
echo "@@PERF lw done"
