#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause-Patent
# natspeed.sh [PAUSE 8] [SETTLE 90] [REP 0]: guest half of the native-speed check (coordinator 12-26 11:0x):
# tests/bench/natspeed.c "all", file chains in /private/var/tmp/xnu-um-perf, PAUSE s before each timed loop so the host
# reads the stub's smaps (scratch/perf/sb/nsmaps.sh). Sleeps SETTLE s first (AGENTS.md: settle before measuring; the
# boot's daemons still compete for the vCPUs until about 90 s). REP > 0: afterwards, natspeed-rep icallrep REP (the
# icall-0.06 loop back to back for about REP s, a long window for a host sampler; ns3). No system calls inside the
# timed loops.
P=/Library/xnu-um/perf; T=/private/var/tmp/xnu-um-perf
mkdir -p $T
sleep "${2:-90}"
echo "@@PERF ns start $(date +%T) settle ${2:-90}"
$P/natspeed all $T "${1:-8}"
if [ "${3:-0}" -gt 0 ] && [ -x $P/natspeed-rep ]; then
	$P/natspeed-rep icallrep "$3"
fi
echo "@@PERF ns end $(date +%T)"
