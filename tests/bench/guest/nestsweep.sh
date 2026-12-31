#!/bin/sh
# tests/bench/guest/nestsweep.sh [SETTLE_S [N [WINDOWS]]]: P-PERF32a in-boot sweep of the lazy nested fault-around
# window (machdep.um.nest_around, private test kernel k130c-n512 only). CLI boot. After SETTLE_S [90] s, for each W in
# WINDOWS ["64 128 256 512 64"]:
#   sysctl -w machdep.um.nest_around=W, 12 s quiet, then
#   a. `scorebench phase spawn 6` (posix_spawn(/usr/bin/true) + waitpid, back to back), "@@PERF ns ff W-spawn ...";
#   b. N [200] fork+execve(/usr/bin/true) from /bin/sh (`scorebench time forkexec-W ...`), "@@PERF ns ff W-fork ...";
#   c. 8 live processes (4 x sleep, 4 x osascript delay; started under W), then "@@PERF mem K" (host samples stub
#      VmPTE / VMAs / pmd2m into record.json) while they run, and again after they exit;
#   each followed by 12 s of quiet so the host's 10 s XNU_UM_SKAS_STATS dumps fall between the steps.
# "@@PERF ns ff STAGE uptime_s= <machdep.um.fastfault> stats=<machdep.um.stats hex>" around every step.
SETTLE=${1:-90}; N=${2:-200}; WS=${3:-64 128 256 512 64}
P=/Library/xnu-um/perf
B=$(/usr/sbin/sysctl -n kern.boottime | sed 's/.*sec = \([0-9]*\),.*/\1/')
ff() { echo "@@PERF ns ff $1 uptime_s=$(( $(date +%s) - B )) $(/usr/sbin/sysctl -n machdep.um.fastfault 2> /dev/null) stats=$(/usr/sbin/sysctl -x machdep.um.stats 2> /dev/null | sed 's/.*Dump://' | tr -d ' ')"; }
LOOP="i=0; while [ \$i -lt $N ]; do /usr/bin/true; i=\$((i+1)); done"
K=0
sleep "$SETTLE"
echo "@@PERF ns start windows=\"$WS\" n=$N now=$(/usr/sbin/sysctl -n machdep.um.nest_around 2>&1)"
for W in $WS; do
	/usr/sbin/sysctl -w machdep.um.nest_around=$W > /dev/null 2>&1
	G=$(/usr/sbin/sysctl -n machdep.um.nest_around 2>&1)
	echo "@@PERF ns set $W got=$G"
	[ "$G" = "$W" ] || { echo "@@PERF ns abort set $W"; break; }
	sleep 12
	ff $W-pre
	$P/scorebench phase spawn 6
	ff $W-spawn
	sleep 12
	ff $W-q1
	$P/scorebench time forkexec-$W /bin/sh -c "$LOOP"
	ff $W-fork
	sleep 12
	ff $W-q2
	j=0
	while [ $j -lt 4 ]; do
		/bin/sleep 20 &
		/usr/bin/osascript -e 'delay 20' > /dev/null 2>&1 &
		j=$((j+1))
	done
	sleep 10
	ff $W-live
	K=$((K+1)); echo "@@PERF mem $K"
	echo "@@PERF ns memk $W live $K"
	wait
	sleep 3
	ff $W-gone
	K=$((K+1)); echo "@@PERF mem $K"
	echo "@@PERF ns memk $W gone $K"
	sleep 9
done
/usr/sbin/sysctl -w machdep.um.nest_around=64 > /dev/null 2>&1
echo "@@PERF ns done"
