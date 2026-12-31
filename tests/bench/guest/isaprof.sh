#!/bin/sh
# isaprof.sh [START_S [SECS]]: iconservicesagent's guest CPU over Dock+START_S [60] .. +SECS [480] s on the GUI login
# (perf agent, coordinator 2026-12-25 03:4x). Read-only on Apple binaries (vmmap / sample / top / ps only).
#   - "@@PERF isa pid=P text=0xADDR": its main image's __TEXT start, so the host (scratch/perf/isaperf.py) can find
#     isa's stub process (same VA in the stub's maps) and run host perf on it over the window;
#   - "@@PERF isa window start SECS": the window (host perf runs SECS-2 s from here);
#   - vmmap -w (image ranges for the host-side image split), ps cpu time at both ends, the icon stores' file counts;
#   - top -c d: isa's Mach messages sent / received, BSD / Mach syscalls, faults, csw per 60 s; and the top 15
#     message senders system-wide per 120 s;
#   - three `sample PID 15` (symbolized user stacks) at +30, +210, +420 s.
# Files in /private/var/tmp/xnu-um-perf (bench.sh copies them to runs/<id>/guest/); summary "@@PERF isa ..." lines.
START=${1:-60}; SECS=${2:-480}
T=/private/var/tmp/xnu-um-perf; mkdir -p $T
/usr/bin/caffeinate -dimsu > /dev/null 2>&1 &
CAF=$!
n=0
while ! /bin/ps -axo uid=,ucomm= | grep -E -q '^ *501 +Dock *$'; do
	n=$((n + 1)); [ $n -gt 450 ] && { echo "@@PERF isa error no Dock after 900 s"; break; }
	sleep 2
done
echo "@@PERF isa dock up=$(/usr/sbin/sysctl -n kern.boottime | sed 's/.*sec = \([0-9]*\).*/\1/') now=$(/bin/date +%s)"
sleep $((START - 5))
PID=$(/usr/bin/pgrep -x iconservicesagent | head -1)
[ -n "$PID" ] || { echo "@@PERF isa error no iconservicesagent"; kill $CAF; exit 1; }
/usr/bin/vmmap -w "$PID" > $T/vmmap-isa.txt 2>&1
TXT=$(awk '/^__TEXT/ && /iconservicesagent/ {split($2, r, "-"); print "0x" r[1]; exit}' $T/vmmap-isa.txt)
echo "@@PERF isa pid=$PID text=$TXT"
stores() {
	for d in /Library/Caches/com.apple.iconservices.store /private/var/folders/*/*/C/com.apple.iconservices; do
		[ -d "$d" ] || continue
		echo "@@PERF isa store $1 $d files=$(/bin/ls -1 "$d" | wc -l | tr -d ' ') kib=$(/usr/bin/du -sk "$d" | cut -f1)"
	done
}
stores 0
/bin/ps -o pid=,time=,rss=,command= -p "$PID" | sed 's/^/@@PERF isa ps 0 /'
sleep 5
echo "@@PERF isa window start $SECS"
/usr/bin/top -l $((SECS / 60 + 1)) -s 60 -c d -pid "$PID" -stats pid,command,cpu,time,msgsent,msgrecv,sysbsd,sysmach,faults,csw \
    > $T/top-isa.txt 2>&1 &
TP=$!
/usr/bin/top -l $((SECS / 120 + 1)) -s 120 -c d -o msgsent -n 15 -stats pid,command,cpu,msgsent,msgrecv,sysmach \
    > $T/top-all.txt 2>&1 &
TA=$!
t=0
for at in 30 210 420; do
	[ "$at" -ge "$SECS" ] && break
	sleep $((at - t)); t=$at
	/usr/bin/sample "$PID" 15 1 -mayDie -file $T/sample-$at.txt > $T/sample-out-$at.txt 2>&1
	t=$((t + 16))
	echo "@@PERF isa sampled at=$at"
done
[ "$t" -lt "$SECS" ] && sleep $((SECS - t))
wait $TP $TA
/bin/ps -o pid=,time=,rss=,command= -p "$PID" | sed 's/^/@@PERF isa ps 1 /'
stores 1
kill $CAF
grep -E '^ *'"$PID"' ' $T/top-isa.txt | sed 's/^/@@PERF isa top /' | cut -c1-200
awk '/^PID/{n++} n>1 && NF {print "@@PERF isa topall " $0}' $T/top-all.txt | cut -c1-160 | head -40
for at in 30 210 420; do
	[ -f $T/sample-$at.txt ] || continue
	awk -v a=$at '/^Sort by top of stack/{s=1} s&&NF{print "@@PERF isa top" a " " $0}' $T/sample-$at.txt | head -30 | cut -c1-200
done
echo "@@PERF isa done"
