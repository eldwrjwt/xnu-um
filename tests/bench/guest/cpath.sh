#!/bin/sh
# tests/bench/guest/cpath.sh [APP [EXE [SETTLE_S [PROF [PRE_S [KD_S [IDLE_S [TIMER_S [GATE [WTAL_S [TSPEC [KDOPT [PROBE_S [WLIM_S]]]]]]]]]]]]]]: desktop critical-path capture (perf, coordinator 2026-12-26 16:0x).
# GUI=1 AUTOLOGIN=1 boot. Measures nothing itself; it records what the host-side analysis (scratch/perf/sb/cpath.py)
# puts on one time axis with the host's vCPU busy series (scratch/perf/sb/busyts.py):
#   1. Dock: poll every 0.5 s for uid 501's Dock; "@@PERF desktop dock uptime_s=S" and "@@PERF memmark dock".
#   2. time markers: "@@PERF memmark cpK" on the console (stamped.log offset; MEMMON puts the host time of the same line
#      in mem.jsonl) at the same moment as a `logger` line "xnu-um-cpmark K" in the unified log: aligns guest log time
#      with the host clock.
#   3. PRE_S [10] s after the Dock, APP [Safari] (EXE [Safari]): one cold and one warm `appwin launch` (WLIM_S s window limit, 5 s hold), each between
#      "@@PERF memmark l-APP-cold-0/1" and "l-APP-warm-0/1".
#   4. after SETTLE_S [20]: the unified log from boot to now at info level (`log show --info --style compact`),
#      gzip -1, to /private/var/tmp/xnu-um-perf/log-boot.txt.gz (bench.sh copies that dir to RUN/guest/), plus the
#      loginwindow KeyMilestones as in desktop.sh.
# PROF=1 (profiled boot, shares only; coordinator 16:5x "where do the ~3 CPUs go"): also
#   - "@@PERF profstart" at the start and "@@PERF profstop" before the log export (perfrec's cpu-all.json window);
#   - every 2 s `ps -axo pid=,time=,ucomm=` after a "T UPTIME_S" line, into $T/ps.txt (guest CPU per process, for
#     per-window deltas);
#   - `sample WindowServer 11 5 -mayDie` from the start (WindowServer's startup silence) into $T/sample-ws.txt, and
#     after profstop a 3 s `sample` of the settled WindowServer (sample-ws-late.txt: does sample work here at all);
#   - with each ps snapshot a line "S HEX" = `sysctl -x machdep.um.stats` (as_batch calls, as_batch ops, fast faults,
#     vm_fault faults, fault-around pages; 5 x uint64 little-endian);
#   - every 6 s `top -l 1` per-process cumulative SYSBSD / SYSMACH / FAULTS / COW / MSGSENT / CSW into $T/top.txt
#     (guest syscalls per window: each one a SIGSYS trip in a ring stub without the syscall rewrite).
# PROF=2: only the ps / um.stats and top loops (no profstart / profstop, no `sample`): counts for unprofiled boots.
# PROF=3: only the ps loop (every 3 s, no um.stats, no top): per-process guest CPU for the desktop-start profile (23:5x).
# KD_S [0] > 0 (6th argument, coordinator 19:4x: Finder's restore chain): kdrec (tests/bench/kdrec.c: sched, syscalls,
#   traps, faults, IPC, dyld) from cp0 for at most KD_S s, stopped (OUT.stop) right after the cold launch, into
#   $T/kd-cp.{raw,thr,cthr,hdr}; "@@PERF cpath kd ..." with kdrec's own "@@PERF kd done" line (events, wrapped).
# Lines: "@@PERF cpath ..." and the appwin "@@PERF app launch ..." lines. Copyright (c) 2026 xnu-um contributors.
# SPDX-License-Identifier: BSD-2-Clause-Patent
# IDLE_S [0] > 0 (7th argument, coordinator 19:5x: is there a per-stub idle cost): at the very end, after the log
#   exports and with the ps / top loops already stopped, launch nothing for IDLE_S s between
#   "@@PERF cpath idle start epoch=E uptime_s=U" and "@@PERF cpath idle end epoch=E uptime_s=U" (host thrcpu2 window).
# TIMER_S [0] > 0 (8th argument, coordinator 20:4x: "UI timer p99" in desktop pairs, the same probe as machine's
#   xdesk.sh TIMERP=1): after the idle tail, `scorebench phase timer TIMER_S 16000 0 def`, then the same with qos
#   (16 ms sleeps; "@@PERF sc timer ... p50= p99= p999= max= nlat=" in us of lateness), each line prefixed
#   "@@PERF cpath timer def|qos".
# GATE [none] (9th argument THR:WIN_S:MAX_S, coordinator 21:0x: start the timer only when the guest is quiet): before
#   the timer probe, `iostat -n 0 -w 5` until WIN_S s of consecutive 5 s samples each below THR busy CPUs (all vCPUs
#   together, (100 - idle%) x hw.ncpu / 100; guest-side, so it reads lower than the host container's CPU), at most
#   MAX_S s; "@@PERF cpath gate ok|cap|unavailable waited_s=W thr=THR last=b1,b2,..." between marks gate0 / gate1.
#   APP may be a path (/Applications/Safari.app: open -a by path, no LaunchServices name lookup).
# WTAL_S [0] > 0 (10th argument, coordinator 21:3x probe fix): from cp0 a `log stream` of loginwindow's KeyMilestones;
#   after Dock + PRE_S, wait up to WTAL_S s for "ContinueAfterTALCheckin" before the cold launch ("@@PERF cpath tal
#   seen|cap uptime_s=U waited_s=W"), and retry a launch whose open(1) failed once after 3 s (the failed line is
#   printed as "@@PERF app launch-failed ...").
# TSPEC [none] (11th argument REPS:SPIKE_US, coordinator 21:4x: the fault-spin timer decision): the def timer REPS
#   times, then qos once, with scorebench's spike lines ("@@PERF sc timer spike ... wall=EPOCH") for every lateness
#   above SPIKE_US; lines prefixed "@@PERF cpath timer def-1|def-2|...|qos-N", marks timer-def-1-0 etc.
#   0 = skip the WTAL_S wait (any 10th argument <= 0).
# KDOPT [none] (12th argument, perf 12-27 handoff census): kdrec's 5th argument (timer, vm or timer,vm; "-" = none);
#   "ff" = no kdrec option, only the ff lines. With KD_S > 0 or KDOPT ff, "@@PERF cpath ff STAGE ..." =
#   machdep.um.fastfault, machdep.um.refclr, machdep.um.fa and machdep.um.stats (hex) at the TAL line, after each launch
#   (cp-cold, cp-warm) and at the kd stop, so fast faults (absent from a trace) can be set against it.
#   Since 27 Dec 15:0x the ff lines also carry ws_st= (machdep.um.ws_st on um_ws kernels, empty on others).
# PROBE_S [0] > 0 (13th argument, coordinator 27 Dec: the guest-library CPU gap between modes): from cp0, in the
#   background, `scorebench probe PROBE_S 100 5`: every 100 ms one fixed ALU slice and one 32 MiB page-walk slice,
#   timed; every 5 s "@@PERF probe wall=EPOCH n= alu_min= alu_p50= alu_p90= walk_min= walk_p50= walk_p90=" (us).
#   Lane load / SMT moves alu, TLB and cache flushes move walk; more guest work moves neither. ~0.2% of a CPU.
# WLIM_S [80] (14th argument, coordinator 27 Dec 14:4x; was a fixed 40 until then: slimxnu's dt3-b Safari window came
#   at 41 s): appwin's window limit. Every "@@PERF app launch" line gets " limit_s=WLIM_S"; a launch whose open(1)
#   succeeded but showed no window within the limit is printed as window_ms=>LIMIT_MS (e.g. window_ms=>80000), never
#   as -1. A failed open (open_rc != 0) keeps appwin's window_ms=-1.0. Sets before this change: launches near 40 s
#   there were cut off at 40 s.
APP=${1:-Safari}; EXE=${2:-Safari}; SETTLE=${3:-20}; PROF=${4:-0}; PRE=${5:-10}; KD=${6:-0}; IDLE=${7:-0}; TMR=${8:-0}; GATE=${9:-}; WTAL=${10:-0}; TSPEC=${11:-}
KDOPT=${12:-}; [ "$KDOPT" = - ] && KDOPT=
PRB=${13:-0}
WLIM=${14:-80}
[ "$TSPEC" = - ] && TSPEC=
FF=0; [ "$KDOPT" = ff ] && { FF=1; KDOPT=; }; [ "$KD" -gt 0 ] 2> /dev/null && FF=1
ffs() { [ "$FF" = 1 ] && echo "@@PERF cpath ff $1 uptime_s=$(( $(date +%s) - B )) pid=$(/bin/sh -c 'echo $$') $(/usr/sbin/sysctl -n machdep.um.fastfault 2> /dev/null) refclr=$(/usr/sbin/sysctl -n machdep.um.refclr 2> /dev/null | tr ' ' ',') fa=$(/usr/sbin/sysctl -n machdep.um.fa 2> /dev/null | tr ' ' ',') stats=$(/usr/sbin/sysctl -x machdep.um.stats 2> /dev/null | sed 's/.*Dump://' | tr -d ' ') ws_st=$(/usr/sbin/sysctl -n machdep.um.ws_st 2> /dev/null | tr ' ' ',')"; }
AL=$(basename "$APP" .app)   # marks keep the bare name when APP is a path
P=/Library/xnu-um/perf; T=/private/var/tmp/xnu-um-perf; mkdir -p $T
/usr/bin/caffeinate -dimsu > /dev/null 2>&1 &
CAF=$!
B=$(/usr/sbin/sysctl -n kern.boottime | sed 's/.*sec = \([0-9]*\),.*/\1/')
mark() { echo "@@PERF memmark $1"; /usr/bin/logger "xnu-um-cpmark $1"; }
# appwin result line: add the limit; an open that worked but showed no window within it is "> limit", not -1
lfix() {
	sed -e "/@@PERF app launch /s/\$/ limit_s=$WLIM/" \
	    -e "/@@PERF app launch .* open_rc=0 /s/ window_ms=-1\.0 / window_ms=>$((WLIM * 1000)) /" $T/l.txt > $T/l.fix
	mv -f $T/l.fix $T/l.txt
}
PSL=; TPL=; KDP=
if [ "$KD" -gt 0 ] 2> /dev/null; then
	[ -e "$T/kd-cp.stop" ] && mv "$T/kd-cp.stop" "$T/kd-cp.stop.old.$$"
	$P/kdrec run "$T/kd-cp" "$KD" 512 $KDOPT > "$T/kd-cp.out" 2>&1 &
	KDP=$!
fi
if [ "$PROF" = 1 ]; then
	echo "@@PERF profstart"
	/usr/bin/sample WindowServer 11 5 -mayDie -file $T/sample-ws.txt > $T/sample-ws-out.txt 2>&1 &
fi
if [ "$PROF" = 3 ]; then
	( while :; do echo "T $(( $(date +%s) - B ))"; /bin/ps -axo pid=,time=,ucomm=; sleep 3; done ) > $T/ps.txt 2>&1 &
	PSL=$!
fi
if [ "$PROF" = 1 ] || [ "$PROF" = 2 ]; then
	( while :; do echo "T $(( $(date +%s) - B ))"; /bin/ps -axo pid=,time=,ucomm=
	  echo "S $(/usr/sbin/sysctl -x machdep.um.stats 2> /dev/null | sed 's/.*Dump://')"; sleep 2; done ) > $T/ps.txt 2>&1 &
	PSL=$!
	( while :; do echo "T $(( $(date +%s) - B ))"
	  /usr/bin/top -l 1 -n 600 -stats pid,sysbsd,sysmach,faults,cow,msgsent,csw,command 2> /dev/null | sed -n '/^PID/,$p'
	  sleep 6; done ) > $T/top.txt 2>&1 &
	TPL=$!
fi
LSP=
if [ "$WTAL" -gt 0 ] 2> /dev/null; then
	/usr/bin/log stream --style compact --predicate 'process == "loginwindow" AND category == "KeyMilestone"' \
	    > $T/tal-stream.txt 2>&1 &
	LSP=$!
fi
mark cp0
[ "$PRB" -gt 0 ] 2> /dev/null && { echo "@@PERF cpath probe start secs=$PRB"; $P/scorebench probe "$PRB" 100 5 & }
n=0
while ! /bin/ps -axo uid=,ucomm= | grep -E -q '^ *501 +Dock *$'; do
	n=$((n + 1)); [ $n -gt 1200 ] && { echo "@@PERF cpath error no Dock after 600 s"; break; }
	sleep 0.5
done
echo "@@PERF memmark dock"
echo "@@PERF desktop dock uptime_s=$(( $(date +%s) - B )) procs=$(/bin/ps -axo pid= | wc -l | tr -d ' ')"
mark cp1
sleep "$PRE"
if [ -n "$LSP" ]; then
	n=0
	while ! grep -q ContinueAfterTALCheckin $T/tal-stream.txt 2> /dev/null; do
		n=$((n + 1)); [ $n -gt "$WTAL" ] && break
		sleep 1
	done
	kill $LSP 2> /dev/null
	echo "@@PERF cpath tal $(grep -q ContinueAfterTALCheckin $T/tal-stream.txt && echo seen || echo cap) uptime_s=$(( $(date +%s) - B )) waited_s=$n"
	ffs tal
	LSP=
fi
mark cp2
for k in cold warm; do
	ffs "pre-$k"
	echo "@@PERF memmark l-$AL-$k-0"
	/bin/launchctl asuser 501 $P/appwin launch "$APP" "$EXE" "$WLIM" 5 > $T/l.txt 2>&1; lfix
	if [ "$WTAL" -gt 0 ] 2> /dev/null && grep -q 'open_rc=[1-9]' $T/l.txt; then
		# LaunchServices refusal (-600 right after the cold quit, 26 Dec srwoff): one retry after 3 s
		sed 's/@@PERF app launch /@@PERF app launch-failed /' $T/l.txt
		sleep 3
		/bin/launchctl asuser 501 $P/appwin launch "$APP" "$EXE" "$WLIM" 5 > $T/l.txt 2>&1; lfix
	fi
	echo "@@PERF memmark l-$AL-$k-1"
	cat $T/l.txt
	$P/appwin quit "$EXE"
	mark "cp-$k"
	ffs "cp-$k"
	if [ -n "$KDP" ]; then
		ffs kdstop
		: > "$T/kd-cp.stop"
		wait $KDP
		echo "@@PERF cpath kd $(grep -a '@@PERF kd' $T/kd-cp.out | tr '\n' ' ')"
		KDP=
	fi
	sleep 5
done
sleep "$SETTLE"
mark cp3
if [ -n "$PSL" ]; then
	kill $PSL $TPL 2> /dev/null
fi
if [ "$PROF" = 1 ]; then
	echo "@@PERF profstop"
	# does `sample` work at all here (16:5x boot: the startup sample never wrote its file): 3 s of the settled WindowServer
	/usr/bin/sample WindowServer 3 5 -mayDie -file $T/sample-ws-late.txt > $T/sample-ws-late-out.txt 2>&1
	echo "@@PERF cpath prof ps-lines=$(wc -l < $T/ps.txt | tr -d ' ') top-lines=$(wc -l < $T/top.txt | tr -d ' ') sample-ws-bytes=$(wc -c < $T/sample-ws.txt 2> /dev/null | tr -d ' ') sample-ws-late-bytes=$(wc -c < $T/sample-ws-late.txt 2> /dev/null | tr -d ' ')"
fi
/usr/bin/log show --info --style compact --start "$(date -r "$B" '+%Y-%m-%d %H:%M:%S')" \
    --end "$(date '+%Y-%m-%d %H:%M:%S')" 2>&1 | /usr/bin/gzip -1 > $T/log-boot.txt.gz
echo "@@PERF cpath log-boot bytes=$(wc -c < $T/log-boot.txt.gz | tr -d ' ') lines=$(/usr/bin/gzip -dc $T/log-boot.txt.gz | wc -l | tr -d ' ')"
/usr/bin/log show --style compact --start "$(date -r "$B" '+%Y-%m-%d %H:%M:%S')" \
    --predicate 'process == "loginwindow" AND category == "KeyMilestone"' 2> /dev/null | grep 'login state' > $T/lw.txt
echo "@@PERF cpath lw lines=$(wc -l < $T/lw.txt | tr -d ' ') boottime=$B"
if [ "$IDLE" -gt 0 ] 2> /dev/null; then
	mark idle0
	echo "@@PERF cpath idle start epoch=$(date +%s) uptime_s=$(( $(date +%s) - B )) procs=$(/bin/ps -axo pid= | wc -l | tr -d ' ')"
	sleep "$IDLE"
	echo "@@PERF cpath idle end epoch=$(date +%s) uptime_s=$(( $(date +%s) - B )) procs=$(/bin/ps -axo pid= | wc -l | tr -d ' ')"
	mark idle1
fi
if [ "$TMR" -gt 0 ] 2> /dev/null && [ -n "$GATE" ]; then
	GTH=${GATE%%:*}; GR=${GATE#*:}; GWIN=${GR%%:*}; GMAX=${GR#*:}
	mark gate0
	g0=$(date +%s)
	r=$(/usr/sbin/iostat -n 0 -w 5 -c $(( GMAX / 5 + 2 )) 2> /dev/null | awk -v nc="$(/usr/sbin/sysctl -n hw.ncpu)" \
	    -v th="$GTH" -v need="$(( GWIN / 5 ))" '
	    $1 ~ /^[0-9.]+$/ && NF >= 3 { n++; if (n == 1) next      # first line: averages since boot
	        b = (100 - $(NF - 3)) * nc / 100; last = last (last == "" ? "" : ",") sprintf("%.2f", b)
	        if (b < th) ok++; else ok = 0
	        if (ok >= need) { print "ok last=" last; done = 1; exit } }
	    END { if (!done) print (n > 1 ? "cap last=" last : "unavailable last=") }')
	echo "@@PERF cpath gate ${r%% *} waited_s=$(( $(date +%s) - g0 )) thr=$GTH win_s=$GWIN max_s=$GMAX ${r#* }"
	mark gate1
fi
if [ "$TMR" -gt 0 ] 2> /dev/null; then
	TA=16000; PRS="def qos"
	if [ -n "$TSPEC" ]; then   # REPS:SPIKE_US: def REPS times, then qos once, each printing lateness > SPIKE_US
		TA="16000:${TSPEC#*:}"; PRS=; i=0
		while [ $i -lt "${TSPEC%%:*}" ]; do PRS="$PRS def"; i=$((i + 1)); done
		PRS="$PRS qos"
	fi
	j=0
	for pr in $PRS; do
		j=$((j + 1)); [ -n "$TSPEC" ] && sfx="-$j" || sfx=
		mark "timer-$pr$sfx-0"
		$P/scorebench phase timer "$TMR" "$TA" 0 "$pr" 2>&1 | sed "s/^/@@PERF cpath timer $pr$sfx /"
		mark "timer-$pr$sfx-1"
	done
fi
kill $CAF 2> /dev/null
echo "@@PERF cpath done uptime_s=$(( $(date +%s) - B ))"
