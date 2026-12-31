#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause-Patent
# tests/bench/guest/findwin.sh SECS [DIR]: a profiling window for tools/bench/perfrec.py / skasprof.py around
# `find DIR -xdev -type f | wc -l` (the find_system_xdev throughput test), in perfbench's loop line format.
SECS=${1:-70}; DIR=${2:-/System}
echo "@@PERF loopstart find $SECS"
s=$(date +%s)
n=$(/usr/bin/find "$DIR" -xdev -type f 2>/dev/null | /usr/bin/wc -l | tr -d ' ')
e=$(( $(date +%s) - s ))
[ "$n" -gt 0 ] 2>/dev/null || n=1
echo "@@PERF b loop_find $(( e * 1000000 / n )) us n=$n min=0 max=0 note=elapsed_${e}s"
