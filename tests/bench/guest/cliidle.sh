#!/bin/sh
# cliidle.sh [SETTLE 60 [IDLE 120]]: CLI boot check for the vCPU-count default (coordinator 00:0x: CPUS=2 vs CPUS=4).
# Boot time comes from the host monitor (shell=, iokit_quiet=); this script gives the quiet idle window and memory:
# memmark settle; SETTLE s; memmark idle0; "@@PERF loopstart idle IDLE" (perfrec cpu-idle.json); IDLE s; memmark idle1;
# top CPU processes; "@@PERF cliidle done". Read-only.
SETTLE=${1:-60}; IDLE=${2:-120}
echo "@@PERF memmark settle"
sleep "$SETTLE"
echo "@@PERF memmark idle0"
echo "@@PERF cliidle idle start load=$(/usr/sbin/sysctl -n vm.loadavg)"
echo "@@PERF loopstart idle $IDLE"
sleep "$IDLE"
echo "@@PERF cliidle idle end load=$(/usr/sbin/sysctl -n vm.loadavg)"
echo "@@PERF memmark idle1"
/bin/ps -axo pid,time,ucomm -r | head -8 | sed "s/^/@@PERF cliidle ps /"
echo "@@PERF cliidle done"
