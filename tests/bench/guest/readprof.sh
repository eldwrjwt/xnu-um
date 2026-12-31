#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause-Patent
# readprof.sh [SETTLE 30 [FINDSECS 160]]: where the scorecard's file-read rows go (coordinator 12-27 04:4x). CLI boot,
# run as root by mkcmd's runner, under a continuous perf recording with stubs (perfrec PERFREC_CONT=1 PERFREC_STUBS=1:
# shares and counts, not timings). Every window: "@@PERF loopstart rp-TAG SECS" (perfrec: host CPU per thread kind in
# cpu-rp-TAG.json), "@@PERF rp mark TAG-0|TAG-1" around the command (flame window, also in marks.tsv), guest vm_stat
# before and after ("@@PERF rp vm TAG-0|1 key=value ..."), the command timed by `scorebench time rp-TAG`. Windows marked
# kd also run kdrec (tests/bench/kdrec.c; syscalls, traps, faults, sched; "vm" adds the map entry of each fault) into
# /private/var/tmp/xnu-um-perf/kd-rp-TAG (bench.sh copies it to RUN/guest/). Order (cold before warm):
#   find-us   kd  find /usr/share -xdev (cold subtree: per-entry counts of a cold find)
#   find-cold     find /System -xdev (as score.sh: the scorecard's find row, cold in the guest)
#   find-warm     the same again
#   find-sub  kd  find /System/Library/CoreServices -xdev (warm: per-entry counts of a warm find)
#   list          the scorecard's list: the first 2000 files under 1 MiB of /System/Library/CoreServices, sorted
#   cmp-cold  kd  scorebench scen compress LIST (read() of each file into one 1 MiB buffer + LZ77; cold file data)
#   cmp-warm      the same again
#   cmp-warm2 kd  the same again (warm counts)
# Read-only apart from its own files in /private/var/tmp/xnu-um-perf. Nothing is deleted.
P=/Library/xnu-um/perf; T=/private/var/tmp/xnu-um-perf; SB=$P/scorebench
SETTLE=${1:-30}; FS=${2:-160}
mkdir -p $T
echo "@@PERF rp begin settle=$SETTLE findsecs=$FS"
sleep "$SETTLE"
echo "@@PERF memmark idle"
echo "@@PERF profstart"
vms() {   # vms TAG: guest vm_stat as one line
	/usr/bin/vm_stat | /usr/bin/awk -v t="$1" -F: 'NR > 1 { v = $2; gsub(/[ .]/, "", v); k = $1; gsub(/[ "]+/, "_", k);
	    s = s " " k "=" v } END { print "@@PERF rp vm " t s }'
}
win() {   # win TAG SECS KD CMD...: one window; KD = kd (kdrec, no option), kdvm (kdrec vm) or - (none)
	tag=$1; secs=$2; kd=$3; shift 3
	k=
	if [ "$kd" != "-" ]; then
		[ -e "$T/kd-rp-$tag.stop" ] && mv "$T/kd-rp-$tag.stop" "$T/kd-rp-$tag.stop.old.$$"
		opt=; [ "$kd" = "kdvm" ] && opt=vm
		$P/kdrec run "$T/kd-rp-$tag" "$secs" 512 $opt > "$T/kd-rp-$tag.out" 2>&1 &
		k=$!
		sleep 2
	fi
	t0=$(/bin/date +%s)
	echo "@@PERF loop""start rp-$tag $secs"
	vms "$tag-0"
	echo "@@PERF rp mark $tag-0"
	$SB time "rp-$tag" "$@"
	echo "@@PERF rp mark $tag-1"
	vms "$tag-1"
	if [ -n "$k" ]; then
		: > "$T/kd-rp-$tag.stop"
		wait $k
		grep -a "@@PERF" "$T/kd-rp-$tag.out" | sed "s/^/@@PERF rp kd $tag /"
	fi
	el=$(( $(/bin/date +%s) - t0 ))
	[ "$el" -lt "$secs" ] && sleep $((secs - el))
	sleep 2
}
win find-us 60 kd /bin/sh -c "find /usr/share -xdev 2>/dev/null | wc -l | sed 's/^ */@@PERF rp entries find-us /'"
win find-cold "$FS" - /bin/sh -c "find /System -xdev 2>/dev/null | wc -l | sed 's/^ */@@PERF rp entries find-cold /'"
win find-warm "$FS" - /bin/sh -c "find /System -xdev 2>/dev/null | wc -l | sed 's/^ */@@PERF rp entries find-warm /'"
win find-sub 60 kd /bin/sh -c "find /System/Library/CoreServices -xdev 2>/dev/null | wc -l | sed 's/^ */@@PERF rp entries find-sub /'"
find /System/Library/CoreServices -type f -size -1024k 2>/dev/null | sort | head -n 2000 > "$T/rp-list.txt"
echo "@@PERF rp list files=$(wc -l < "$T/rp-list.txt" | tr -d ' ')"
win cmp-cold 30 kdvm $SB scen compress "$T/rp-list.txt"
win cmp-warm 30 - $SB scen compress "$T/rp-list.txt"
win cmp-warm2 30 kdvm $SB scen compress "$T/rp-list.txt"
echo "@@PERF profstop"
echo "@@PERF memmark end"
echo "@@PERF rp done"
