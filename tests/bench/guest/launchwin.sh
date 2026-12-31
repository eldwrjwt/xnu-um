#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause-Patent
# tests/bench/guest/launchwin.sh NAME SECS N CMD [ARGS...]: run CMD N times back to back from this shell (fork + exec
# + wait each time) as a profiling window of SECS seconds for tools/bench/perfrec.py / skasprof.py, in perfbench's
# loop line format. Pick N so that the loop lasts at least SECS (1 s clock resolution, read only at both ends).
# For posix_spawn launches use `perfbench loop osascript|swiftv SECS` instead.
NAME=$1; SECS=$2; N=$3; shift 3
echo "@@PERF loopstart $NAME $SECS"
s=$(date +%s); i=0
while [ $i -lt "$N" ]; do
	"$@" > /dev/null 2>&1
	i=$((i + 1))
done
e=$(( $(date +%s) - s ))
echo "@@PERF b loop_$NAME $(( e * 1000000 / (N > 0 ? N : 1) )) us n=$N min=0 max=0 note=elapsed_${e}s"
