#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause-Patent
# tests/bench/guest/memctr.sh LABEL (perf agent, 2026-12-25, memory gate): guest-side memory counters, then the host
# sampling marker. Prints
#   @@PERF memctr LABEL zone_size=B zone_used=B wired=P free=P active=P inactive=P spec=P purge=P comp_occ=P
#                       comp_stored=P tasks=N threads=N files=N
#   @@PERF memmark LABEL      (tools/bench/memmon.py on the host samples cgroup / per-process memory on this line)
# Pages are 4 KiB. zone_* from zprint's "TOTAL SIZE" / "TOTAL USED" (all zones; "zprint -s -w", the form memwired.sh
# showed working; "-L" printed nothing). tasks / threads are live counts from ps (kern.num_tasks / num_threads are
# the limits, 1024 / 2560, not counts). files = kern.num_files (open file structs). Read-only.
L=${1:?label}
z=$(/usr/bin/zprint -s -w 2>/dev/null)
zs=$(echo "$z" | awk -F= '/TOTAL SIZE/{gsub(/ /,"",$2); print $2}')
zu=$(echo "$z" | awk -F= '/TOTAL USED/{gsub(/ /,"",$2); print $2}')
v=$(/usr/bin/vm_stat 2>/dev/null)
vp() { echo "$v" | awk -F: -v k="$1" '$1 == k {gsub(/[ .]/, "", $2); print $2}'; }
sc() { /usr/sbin/sysctl -n "$1" 2>/dev/null || echo "?"; }
echo "@@PERF memctr $L zone_size=${zs:-?} zone_used=${zu:-?} wired=$(vp 'Pages wired down') free=$(vp 'Pages free')" \
    "active=$(vp 'Pages active') inactive=$(vp 'Pages inactive') spec=$(vp 'Pages speculative')" \
    "purge=$(vp 'Pages purgeable') comp_occ=$(vp 'Pages occupied by compressor') comp_stored=$(vp 'Pages stored in compressor')" \
    "tasks=$(/bin/ps -A -o pid= | wc -l | tr -d ' ') threads=$(($(/bin/ps -A -M | wc -l) - 1)) files=$(sc kern.num_files)"
echo "@@PERF memmark $L"
sleep 2   # let the host sampler read before the next phase starts
