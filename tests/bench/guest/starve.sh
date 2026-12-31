#!/bin/sh
# starve.sh [SECS]: background-QoS (pri 4) progress under default-QoS spinners (perf agent, 2026-12-25), with the
# scheduler's view: `ps -M` thread priorities of the nulltrap process sampled at 1/4, 1/2 and 3/4 of each run, so we see
# whether the busy threads' timeshare priority decays (natively it should fall with usage and load) and where the
# pri-4 thread sits. NBUSY = ncpu-1, ncpu, 2*ncpu.
P=/Library/xnu-um/perf
S=${1:-20}
N=$(/usr/sbin/sysctl -n hw.ncpu)
for b in $((N - 1)) "$N" $((N * 2)); do
	echo "@@PERF loopstart starve_nb$b $((S + 1))"   # tools/bench/perfrec.py window (PERFREC=1 boots)
	$P/nulltrap starve "$S" "$b" &
	p=$!
	for q in 1 2 3; do
		sleep $((S / 4))
		/bin/ps -M -o pri,stat,utime,time -p "$p" 2>&1 | sed "s/^/@@PERF sv nbusy=$b q=$q /"
	done
	wait "$p"
	sleep 4
done
echo "@@PERF sv done load=$(/usr/sbin/sysctl -n vm.loadavg)"
