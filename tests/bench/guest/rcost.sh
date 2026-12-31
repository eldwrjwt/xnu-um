#!/bin/sh
# rcost.sh [REPS 3 [SETTLE 30]]: the perf recorder's own cost (coordinator 2026-12-26 06:3x), CLI boot. After SETTLE s,
# "@@PERF profstart", then REPS rounds of find4 (cliwl.sh: 4 parallel find /System/Library/Frameworks -xdev -type f |
# wc -l) and sh8 (8 parallel shells counting to 30000), each under /usr/bin/time -p:
#   "@@PERF rcost PHASE rREP real|user|sys S". Then "@@PERF profstop", "@@PERF rcost done". Read-only.
# Boots differ only in the host recorder (scratch/perf/rcost-chain.sh: none / kernel process / with stubs / stubs at
# 199 Hz); the guest side is identical.
REPS=${1:-3}; SETTLE=${2:-30}
sleep "$SETTLE"
echo "@@PERF profstart"
i=1
while [ $i -le "$REPS" ]; do
	/usr/bin/time -p /bin/sh -c 'for k in 1 2 3 4; do /usr/bin/find /System/Library/Frameworks -xdev -type f | /usr/bin/wc -l & done; wait' 2>&1 >/dev/null |
	    sed "s/^/@@PERF rcost find4 r$i /"
	sleep 2
	/usr/bin/time -p /bin/sh -c 'for k in 1 2 3 4 5 6 7 8; do /bin/sh -c "n=0; while [ \$n -lt 30000 ]; do n=\$((n + 1)); done" & done; wait' 2>&1 |
	    sed "s/^/@@PERF rcost sh8 r$i /"
	sleep 2
	i=$((i + 1))
done
echo "@@PERF profstop"
echo "@@PERF rcost done"
