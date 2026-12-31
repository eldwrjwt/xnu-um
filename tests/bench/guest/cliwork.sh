#!/bin/sh
# cliwork.sh [SETTLE 30]: CLI vCPU-count check on real work (coordinator 01:2x: CPUS 2 vs 4). Boot time comes from the
# host monitor (shell=, iokit_quiet=). After SETTLE s, runs nthreads' two phases with the same commands as its
# cli-cR*.mac runs, each under /usr/bin/time -p:
#   sh8: 8 parallel shells, each counting to 30000 in shell arithmetic;
#   mix: 8 parallel loops, each running 20 x "dbench cpu 1 40 1000" (dbench = copy of nthreads' guest/out/dbench,
#        installed as /Library/xnu-um/perf/dbench).
# Prints "@@PERF cliwork PHASE real|user|sys S" and memmarks settle / sh8 / mix / end. Read-only.
P=/Library/xnu-um/perf
SETTLE=${1:-30}
echo "@@PERF memmark settle"
sleep "$SETTLE"
echo "@@PERF cliwork sh8 begin"
/usr/bin/time -p sh -c 'for k in 1 2 3 4 5 6 7 8; do /bin/sh -c "n=0; while [ \$n -lt 30000 ]; do n=\$((n + 1)); done" & done; wait' 2>&1 |
    sed 's/^/@@PERF cliwork sh8 /'
echo "@@PERF memmark sh8"
sleep 3
echo "@@PERF cliwork mix begin"
/usr/bin/time -p sh -c "for k in 1 2 3 4 5 6 7 8; do (i=0; while [ \$i -lt 20 ]; do $P/dbench cpu 1 40 1000 >/dev/null; i=\$((i + 1)); done) & done; wait" 2>&1 |
    sed 's/^/@@PERF cliwork mix /'
echo "@@PERF memmark mix"
echo "@@PERF memmark end"
echo "@@PERF cliwork done"
