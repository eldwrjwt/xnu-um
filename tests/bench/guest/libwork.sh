#!/bin/sh
# tests/bench/guest/libwork.sh [REPS 3 [CHUNKS 400]]: fixed library work per mode (coordinator 27 Dec 04:2x): is the fast-mode
# rise in ordinary library code a cache/TLB effect of kernel work on the guest's own CPU? `scorebench libwork` with working
# sets 256 KiB and 2 MiB, and between timed chunks (i) nothing, (ii) getppid, (iii) open+close plus a page fault; REPS
# passes in alternating order (forward, backward, ...), each case 3 rounds. CPU time is measured only around the library
# part. Lines: "@@PERF libwork ..." (scorebench), "@@PERF lw pass P order fwd|rev". Settles 30 s first. CLI boot.
SB=/Library/xnu-um/perf/scorebench
REPS=${1:-3}; CH=${2:-400}
echo "@@PERF lw begin reps=$REPS chunks=$CH ncpu=$(/usr/sbin/sysctl -n hw.ncpu 2>/dev/null)"
sleep 30
CASES="256:0 256:1 256:2 2048:0 2048:1 2048:2"
REV=$(for c in $CASES; do echo "$c"; done | sed -n '1!G;h;$p')
p=0
while [ $p -lt "$REPS" ]; do
	p=$((p + 1))
	if [ $((p % 2)) = 1 ]; then L=$CASES; o=fwd; else L=$REV; o=rev; fi
	echo "@@PERF lw pass $p order $o"
	for c in $L; do
		$SB libwork "$CH" "${c%%:*}" "${c##*:}" 3
	done
done
echo "@@PERF lw done"
