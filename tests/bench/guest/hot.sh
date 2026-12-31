#!/bin/sh
# hot.sh [PHASE_S [OPS,.. [STARVE]]]: WindowServer / daemon hot calls (perf agent, 2026-12-24): nrt.sh's settle + one
# `nulltrap bench`, a PHASE_S [12] s phase per op (host XNU_UM_SKAS_STATS split), then (STARVE [1]) the
# background-QoS starvation check `nulltrap starve 20 NBUSY` for NBUSY = 0, ncpu and 2*ncpu.
P=/Library/xnu-um/perf
PH=${1:-12}
OPS=${2:-getppid,msg_self,qos_self,ovr_pair,mkt_pair,ul_wake,ul_wait2,ul_pp,dq_async,io_get,io_miss,io_search,io_all,getppid,wq_req}
$P/nulltrap list | grep '@@PERF'
$P/nrt.sh "$PH" 0.5 300 "$OPS" 1
if [ "${3:-1}" = 1 ]; then
	N=$(/usr/sbin/sysctl -n hw.ncpu)
	for b in 0 "$N" $((N * 2)); do
		$P/nulltrap starve 20 "$b"
		sleep 4
	done
fi
echo "@@PERF hot done load=$(/usr/sbin/sysctl -n vm.loadavg)"
