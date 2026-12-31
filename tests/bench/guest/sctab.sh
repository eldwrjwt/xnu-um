#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause-Patent
# sctab.sh [SETTLE 60 [SECS 8 [KSECS 3]]]: which syscalls and Mach traps one fork+exec makes with um_ws on, and what
# each costs (coordinator 12-27 14:4x). machdep.um.ws=3 (shimstudy's ws7 kernel), warm-up, then
#   1. an untraced `scorebench phase forkexec SECS` window ("@@PERF tg mark fe-0/1", host skas stats blocks: round
#      trips per class and their mean time; @@WSC counters on each side),
#   2. the same op for KSECS under kdrec (MACH + BSD syscalls, traps, faults, sched, DYLD; no option) into
#      $T/kd-fe.{raw,thr,cthr,hdr} ("@@PERF tg mark kfe-0/1"), analysed on the host by scratch/perf/st/scan.py:
#      per call name the count per op, kernel time per call, and the issuing phase (parent, child before exec, dyld,
#      initializers, main + exit). Names and counts only; the trace keeps no paths or arguments.
# bench.sh copies $T to RUN/guest/. Nothing is deleted.
P=/Library/xnu-um/perf; SB=$P/scorebench; T=/private/var/tmp/xnu-um-perf; mkdir -p $T
SETTLE=${1:-60}; SECS=${2:-8}; KSECS=${3:-3}
wsc() { echo "@@WSC $1 st=$(/usr/sbin/sysctl -x machdep.um.stats 2> /dev/null | sed 's/.*Dump://' | tr -d ' ') ws_st=$(/usr/sbin/sysctl -n machdep.um.ws_st 2> /dev/null | tr ' ' ',') ff=$(/usr/sbin/sysctl -n machdep.um.fastfault 2> /dev/null | tr ' ' ',')"; }
echo "@@PERF tg begin sctab settle=$SETTLE secs=$SECS ksecs=$KSECS ncpu=$(/usr/sbin/sysctl -n hw.ncpu)"
sleep "$SETTLE"
/usr/sbin/sysctl machdep.um.ws=3 > /dev/null
echo "@@PERF tg ws=$(/usr/sbin/sysctl -n machdep.um.ws)"
$SB phase forkexec 3 | sed 's/^@@PERF sc /@@PERF tg warm /'
$SB phase forkexec 2 | sed 's/^@@PERF sc /@@PERF tg warm /'
sleep 3
echo "@@PERF loop""start tgs-fe 30"
sleep 3
wsc fe-0
echo "@@PERF tg mark fe-0"
$SB phase forkexec "$SECS" | sed 's/^@@PERF sc /@@PERF tg win fe /'
echo "@@PERF tg mark fe-1"
wsc fe-1
sleep 4
[ -e "$T/kd-fe.stop" ] && mv "$T/kd-fe.stop" "$T/kd-fe.stop.old.$$"
$P/kdrec run "$T/kd-fe" 40 1024 > "$T/kd-fe.out" 2>&1 &
KDP=$!
sleep 2
echo "@@PERF tg mark kfe-0"
$SB phase forkexec "$KSECS" | sed 's/^@@PERF sc /@@PERF tg win kfe /'
echo "@@PERF tg mark kfe-1"
sleep 1
: > "$T/kd-fe.stop"
wait $KDP
echo "@@PERF tg kd $(grep -a '@@PERF kd' $T/kd-fe.out | tr '\n' ' ')"
echo "@@PERF tg ws_st $(/usr/sbin/sysctl -n machdep.um.ws_st | tr ' ' ',')"
sleep 4
echo "@@PERF tg done"
