#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause-Patent
# tests/bench/guest/cliwl.sh [REPS 3 [SETTLE_S 90 [WIN_S 20]]] (perf agent, 2026-12-25, for nthreads' shape B2 vs ring):
# a fixed CLI workload, read-only on the root (nothing is written outside /private/var/tmp, nothing is deleted).
# After SETTLE_S, one idle window, then REPS rounds of six phases. Each phase runs inside its own host perfrec window
# ("@@PERF loopstart cliwl-PHASE-rREP WIN_S": host CPU per thread and container CPU per second) and prints
#   @@PERF cliwl PHASE rREP real=S user=S sys=S      (guest /usr/bin/time -p of the whole phase)
# Phases (sized to finish well inside WIN_S - 2 s on ring mode at CPUS=3; a phase that overruns is flagged):
#   spawn   300 x fork+exec of /usr/bin/true, sequential           (process creation, exec, dyld)
#   sh8     8 parallel /bin/sh loops of 30000 iterations           (pure user CPU, 8 runnable > CPUS: concurrency)
#   find1   find /System/Library/Frameworks -xdev -type f | wc -l  (VFS lookup, getdirentries, one thread)
#   find4   4 parallel copies of find1 (same tree)                (VFS under concurrency: compare with find1)
#   tar     4 x tar -cf - /usr/share/man | cat > /dev/null, sequential (read + pipe throughput)
#   pipe8   8 parallel 'yes | head -c 128M | wc -c'                (pipe/syscall-heavy, 24 processes)
# Round 1 is the cold page-cache round; rounds 2.. are warm.
REPS=${1:-3}; SET=${2:-90}; WIN=${3:-20}
T=/usr/bin/time
O=/private/var/tmp/cliwl.$$
mkdir -p "$O" || exit 1
echo "@@PERF cliwl start reps=$REPS settle=$SET win=$WIN ncpu=$(/usr/sbin/sysctl -n hw.ncpu) dir=$O"
sleep "$SET"
echo "@@PERF loopstart cliwl-idle $WIN"
sleep "$WIN"
sh /Library/xnu-um/perf/memctr.sh idle   # memory gate: guest counters + host memmon marker (memmon.py)
ph() {   # NAME REP CMD
	echo "@@PERF loopstart cliwl-$1-r$2 $WIN"
	s=$(/bin/date +%s)
	$T -p /bin/sh -c "$3" > "$O/$1-r$2.out" 2> "$O/$1-r$2.time"
	rc=$?
	e=$(/bin/date +%s)
	r=$(awk '/^real/{print $2}' "$O/$1-r$2.time"); u=$(awk '/^user/{print $2}' "$O/$1-r$2.time")
	y=$(awk '/^sys/{print $2}' "$O/$1-r$2.time")
	over=; [ $((e - s)) -ge $((WIN - 2)) ] && over=" OVERRAN"
	echo "@@PERF cliwl $1 r$2 real=$r user=$u sys=$y rc=$rc out=$(head -c 40 "$O/$1-r$2.out" | tr '\n' ' ')$over"
	left=$((WIN - (e - s))); [ $left -gt 0 ] && sleep $left
	sleep 1
}
i=1
while [ $i -le "$REPS" ]; do
	ph spawn $i 'n=0; while [ $n -lt 300 ]; do /usr/bin/true; n=$((n + 1)); done'
	ph sh8 $i 'for k in 1 2 3 4 5 6 7 8; do /bin/sh -c "n=0; while [ \$n -lt 30000 ]; do n=\$((n + 1)); done" & done; wait'
	ph find1 $i '/usr/bin/find /System/Library/Frameworks -xdev -type f | /usr/bin/wc -l'
	ph find4 $i 'for k in 1 2 3 4; do /usr/bin/find /System/Library/Frameworks -xdev -type f | /usr/bin/wc -l & done; wait'
	ph tar $i 'for k in 1 2 3 4; do /usr/bin/tar -cf - /usr/share/man 2>/dev/null | /bin/cat > /dev/null; done'
	ph pipe8 $i 'for k in 1 2 3 4 5 6 7 8; do /usr/bin/yes | /usr/bin/head -c 134217728 | /usr/bin/wc -c & done; wait'
	sh /Library/xnu-um/perf/memctr.sh r$i
	i=$((i + 1))
done
echo "@@PERF cliwl done"
