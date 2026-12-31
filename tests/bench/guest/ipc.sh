#!/bin/sh
# ipc.sh [SECS 20 [SETTLE 30]]: Mach IPC round-trip split (coordinator 04:3x, P-PERF19 rank 2). CLI boot.
#   1. SETTLE s; nulltrap bench getppid / msg_self / msg_rpc / msg_rpc2 (7 batches each: ns per op, Mach traps and
#      context switches per op from task_info).
#   2. Per op in getppid msg_self msg_rpc msg_rpc2: "@@PERF loopstart OP SECS" (perfrec: host CPU per thread, cgroup CPU,
#      perf cpu-clock samples when PERFREC_PERF=1) around `nulltrap phase OP SECS-2` (it outlives perfrec's SECS-3 window, so the closing /proc snapshot still sees its stub) (n, ns per op, traps, csw per op).
#   3. Per op in msg_rpc msg_rpc2: a 3 s kdebug trace (kdrec: sched, Mach traps, IPC) of `nulltrap phase OP 4`, into
#      /private/var/tmp/xnu-um-perf/kd-OP (bench.sh copies that dir to RUN/guest/): who ran where, stack handoffs,
#      make-runnable + IPI against same-CPU switches.
#   4. "@@PERF ipc done".
P=/Library/xnu-um/perf; T=/private/var/tmp/xnu-um-perf
SECS=${1:-20}; SETTLE=${2:-30}
mkdir -p $T
# the run root keeps /private/var/tmp between boots: move a stale kd-OP.stop aside (kept, renamed) or kdrec stops at once
for op in msg_rpc msg_rpc2; do [ -e "$T/kd-$op.stop" ] && mv "$T/kd-$op.stop" "$T/kd-$op.stop.old.$$"; done
sleep "$SETTLE"
$P/nulltrap bench 1 2>&1 | grep -a -E " nt_(getppid|msg_self|msg_rpc|msg_rpc2) " | sed 's/^/@@PERF ipc bench /'
for op in getppid msg_self msg_rpc msg_rpc2; do
	echo "@@PERF loopstart $op $SECS"
	sleep 1
	$P/nulltrap phase $op $((SECS - 2)) 2>&1 | sed 's/^/@@PERF ipc /'
	sleep 2
done
for op in msg_rpc msg_rpc2; do
	$P/kdrec run "$T/kd-$op" 6 1024 > "$T/kd-$op.out" 2>&1 &
	k=$!
	sleep 1
	$P/nulltrap phase $op 3 2>&1 | sed 's/^/@@PERF ipc traced /'
	: > "$T/kd-$op.stop"
	wait $k
	grep -a "@@PERF" "$T/kd-$op.out"
done
echo "@@PERF profstop"   # perfrec PERFREC_CONT=1: the recorder stops here, while the VM is still up
echo "@@PERF ipc done"
