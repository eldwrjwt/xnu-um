#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause-Patent
# tests/bench/guest/leak.sh [ROUNDS 36 [SETTLE_S 90]] (perf agent, 2026-12-25, memory gate leak test, CLI boot):
# the same round repeated ROUNDS times; after each round, guest counters + host sampling marker (memctr.sh), so the
# host side (tools/bench/memmon.py) and guest side (zones, wired/free pages, tasks, threads, files) can be fit for
# growth over the rounds. A round:
#   spawn  300 x fork+exec of /usr/bin/true, sequential
#   thr    perfbench churn t 200     200 pthread create + join in one process
#   pipe8  8 parallel 'yes | head -c 8M | wc -c'
#   file   perfbench churn f 500     500 x open + mmap 64 KiB + touch + munmap + close
# Writes only under /private/var/tmp/leak.PID (one 64 KiB file); deletes nothing.
P=/Library/xnu-um/perf
N=${1:-36}; SET=${2:-90}
D=/private/var/tmp/leak.$$
mkdir -p "$D" || exit 1
echo "@@PERF leak start rounds=$N settle=$SET ncpu=$(/usr/sbin/sysctl -n hw.ncpu) mem=$(/usr/sbin/sysctl -n hw.memsize) dir=$D"
sleep "$SET"
sh "$P/memctr.sh" base0
sleep 20
sh "$P/memctr.sh" base1
i=1
while [ $i -le "$N" ]; do
	s=$(/bin/date +%s)
	n=0; while [ $n -lt 300 ]; do /usr/bin/true; n=$((n + 1)); done
	"$P/perfbench" churn t 200 -d "$D" | grep "@@PERF churn"
	for k in 1 2 3 4 5 6 7 8; do /usr/bin/yes | /usr/bin/head -c 8388608 | /usr/bin/wc -c > /dev/null & done; wait
	"$P/perfbench" churn f 500 -d "$D" | grep "@@PERF churn"
	e=$(/bin/date +%s)
	echo "@@PERF leak round $i s=$((e - s))"
	sleep 3
	sh "$P/memctr.sh" r$i
	i=$((i + 1))
done
sleep 20
sh "$P/memctr.sh" end
echo "@@PERF leak done"
