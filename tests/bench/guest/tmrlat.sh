#!/bin/sh
# tmrlat.sh [SECS 10 [SETTLE 30]]: why the scorecard's timer-ld p99 is ~9 ms (coordinator 08:0x). CLI boot.
# The timer op (usleep 1000 us back to back, lateness = elapsed - requested) with LOAD = 2 x CPUs default-priority
# spinners, the timer thread at PRIO:
#   def  default priority (the scorecard row)
#   qos  QOS_CLASS_USER_INTERACTIVE (the UI / main-thread class)
#   rt   THREAD_TIME_CONSTRAINT_POLICY (period 1 ms, computation 100 us, constraint 500 us), as audio / display use
# plus def without load (reference). Per PRIO:
#   1. untraced: `scorebench phase timer SECS - LOAD PRIO` ("@@PERF sc timer ... prio=": p50 / p99 / max)
#   2. traced: the same for 4 s under kdrec (sched, interrupts, BSD syscalls, timer-latency events) into
#      /private/var/tmp/xnu-um-perf/kd-tmr-PRIO (bench.sh copies the dir to RUN/guest/), for the stage split
#      (scratch/perf/sb/kdtimer.py): deadline -> timer interrupt on a vCPU -> thread made runnable -> on CPU -> syscall
#      exit.
P=/Library/xnu-um/perf; T=/private/var/tmp/xnu-um-perf
SECS=${1:-10}; SETTLE=${2:-30}
N=$(/usr/sbin/sysctl -n hw.ncpu 2>/dev/null || echo 2)
LOAD=$((2 * N))
mkdir -p $T
for p in def0 def qos rt; do [ -e "$T/kd-tmr-$p.stop" ] && mv "$T/kd-tmr-$p.stop" "$T/kd-tmr-$p.stop.old.$$"; done
echo "@@PERF tmrlat begin secs=$SECS settle=$SETTLE ncpu=$N load=$LOAD"
sleep "$SETTLE"
for p in def0 def qos rt; do
	l=$LOAD; pr=$p
	[ "$p" = def0 ] && { l=0; pr=def; }
	$P/scorebench phase timer "$SECS" - "$l" "$pr" 2>&1 | sed "s/^@@PERF sc timer /@@PERF tmrlat $p untraced /"
	sleep 1
	$P/kdrec run "$T/kd-tmr-$p" 8 1024 timer > "$T/kd-tmr-$p.out" 2>&1 &
	k=$!
	sleep 1
	$P/scorebench phase timer 4 - "$l" "$pr" 2>&1 | sed "s/^@@PERF sc timer /@@PERF tmrlat $p traced /"
	: > "$T/kd-tmr-$p.stop"
	wait $k
	grep -a "@@PERF" "$T/kd-tmr-$p.out" | sed "s/^/@@PERF tmrlat $p /"
	sleep 1
done
echo "@@PERF tmrlat done"
