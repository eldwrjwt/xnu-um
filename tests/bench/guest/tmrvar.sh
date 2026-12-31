#!/bin/sh
# tmrvar.sh [SETTLE 30]: slimxnu's variant of tmrlat.sh (12-26 09:0x): is the timer op's ~9 ms run-queue wait the
# stock dualq rule (processor_setrun: a timeshare thread woken with sched_pri below its base_pri gets no preemption)?
# CLI boot. Arms (6 spinners = 2 x 3 CPUs; "second process" = another scorebench whose own timer thread sleeps 0.5 s at
# a time, started 2 s before the sleeper and left to end by itself before the next arm):
#   a1 reference      spinners in the sleeper's process   sleeper: scorebench phase timer 4 - 6 PRIO
#   a2 other default  second process at default            sleeper: scorebench phase timer 4 - 0 PRIO
#   a3 other bg       second process under taskpolicy -b   sleeper as a2
#   a4 other utility  second process taskpolicy -c utility sleeper as a2
#   a5 fewer spinners 3 spinners in the sleeper's process  sleeper: scorebench phase timer 4 - 3 PRIO
# PRIO def and qos for each arm. Per case: untraced 4 s, then 4 s under kdrec (timer filter) into
# /private/var/tmp/xnu-um-perf/kd-var-ARM-PRIO (scratch/perf/sb/kdtimer.py: C split by wake priority, spinners'
# priorities at switch-in).
P=/Library/xnu-um/perf; T=/private/var/tmp/xnu-um-perf
SETTLE=${1:-30}
mkdir -p $T
echo "@@PERF tmrvar begin settle=$SETTLE ncpu=$(/usr/sbin/sysctl -n hw.ncpu 2>/dev/null)"
sleep "$SETTLE"
for a in a1 a2 a3 a4 a5; do
	for p in def qos; do
		c="$a-$p"
		[ -e "$T/kd-var-$c.stop" ] && mv "$T/kd-var-$c.stop" "$T/kd-var-$c.stop.old.$$"
		bg=
		case $a in
		a2) $P/scorebench phase timer 14 500000 6 def > "$T/var-$c.bg" 2>&1 & bg=$! ;;
		a3) /usr/sbin/taskpolicy -b $P/scorebench phase timer 14 500000 6 def > "$T/var-$c.bg" 2>&1 & bg=$! ;;
		a4) /usr/sbin/taskpolicy -c utility $P/scorebench phase timer 14 500000 6 def > "$T/var-$c.bg" 2>&1 & bg=$! ;;
		esac
		l=0
		[ "$a" = a1 ] && l=6
		[ "$a" = a5 ] && l=3
		[ -n "$bg" ] && sleep 2
		$P/scorebench phase timer 4 - "$l" "$p" 2>&1 | sed "s/^@@PERF sc timer /@@PERF tmrvar $c untraced /"
		$P/kdrec run "$T/kd-var-$c" 8 1024 timer > "$T/kd-var-$c.out" 2>&1 &
		k=$!
		sleep 1
		$P/scorebench phase timer 4 - "$l" "$p" 2>&1 | sed "s/^@@PERF sc timer /@@PERF tmrvar $c traced /"
		: > "$T/kd-var-$c.stop"
		wait $k
		grep -a "@@PERF" "$T/kd-var-$c.out" | sed "s/^/@@PERF tmrvar $c /"
		if [ -n "$bg" ]; then
			wait $bg
			echo "@@PERF tmrvar $c second process rc=$? $(grep -a -c '@@PERF sc' "$T/var-$c.bg") result lines"
		fi
		sleep 1
	done
done
echo "@@PERF tmrvar done"
