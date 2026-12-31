#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause-Patent
# tests/bench/guest/leakph.sh [WARM 12 [PER 12 [SETTLE_S 90]]] (perf agent, 2026-12-25; coordinator: attribute the
# +31 KB/round of host kernel-process anon in the ring0b leak baseline). WARM rounds of the mixed leak.sh round
# (labels m1..), then PER rounds of each operation alone, with guest counters + host sampling marker after each round
# (memctr.sh LABEL; host memmon.py with --kdetail splits the kernel process's anon by mapping class):
#   s1..  spawn  300 x fork+exec of /usr/bin/true, sequential
#   t1..  thr    perfbench churn t 200 (pthread create + join in one process)
#   p1..  pipe8  8 parallel 'yes | head -c 8M | wc -c' (this also spawns 24 processes + 8 subshells)
#   f1..  file   perfbench churn f 500 (open + mmap 64 KiB + touch + munmap + close)
# Summary: python3 -I scratch/perf/sb/memsum.py phase LABEL=RUN (slope +- SE per phase, first 3 rounds dropped).
# Writes only under /private/var/tmp/leakph.PID; deletes nothing.
P=/Library/xnu-um/perf
W=${1:-12}; K=${2:-12}; SET=${3:-90}
D=/private/var/tmp/leakph.$$
mkdir -p "$D" || exit 1
echo "@@PERF leakph start warm=$W per=$K settle=$SET ncpu=$(/usr/sbin/sysctl -n hw.ncpu) dir=$D"
spawn() { n=0; while [ $n -lt 300 ]; do /usr/bin/true; n=$((n + 1)); done; }
thr() { "$P/perfbench" churn t 200 -d "$D" | grep "@@PERF churn"; }
pipe8() { for k in 1 2 3 4 5 6 7 8; do /usr/bin/yes | /usr/bin/head -c 8388608 | /usr/bin/wc -c > /dev/null & done; wait; }
file() { "$P/perfbench" churn f 500 -d "$D" | grep "@@PERF churn"; }
mixed() { spawn; thr; pipe8; file; }
sleep "$SET"
sh "$P/memctr.sh" base0
sleep 20
sh "$P/memctr.sh" base1
for ph in m:mixed:$W s:spawn:$K t:thr:$K p:pipe8:$K f:file:$K; do
	pre=${ph%%:*}; rest=${ph#*:}; fn=${rest%%:*}; nr=${rest#*:}
	i=1
	while [ $i -le "$nr" ]; do
		s=$(/bin/date +%s)
		$fn
		echo "@@PERF leakph round $pre$i $fn s=$(($(/bin/date +%s) - s))"
		sleep 3
		sh "$P/memctr.sh" "$pre$i"
		i=$((i + 1))
	done
done
sleep 20
sh "$P/memctr.sh" end
echo "@@PERF leakph done"
