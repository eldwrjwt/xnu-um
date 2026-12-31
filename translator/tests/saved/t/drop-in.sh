# Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
# Part drop: code of a signed file is replaced by mmap while threads run in it (n/drop.c). $M: empty or -X. Our own programs only.
r=0 M=${M:-} S=/o/sys H=/o/hints
bad() { r=1; echo "BAD $*"; }
umask 022; mkdir -m 755 $S; mkdir $H; chmod 1733 $H
val() { grep -h "$2" "/o/${1}e" | grep -oE "$3" | head -n 1 | cut -d' ' -f1; }
go() { local n=$1 b d; shift; timeout -s KILL 200 /e/tiny/a64run $M -N -c -s "$@" -d /g/gonel /g/drop /g/dlib1 /g/dlib2 $W > /o/$n 2> /o/${n}e || { bad "$n: rc $?"; tail -n 4 /o/${n}e; }; grep -q '^DROP PASS' /o/$n && ! grep -q BAD /o/$n || { bad "$n: output"; head -n 5 /o/$n; }
	b=$(val $n 'files used' '[0-9]+ blocks') d=$(val $n 'files used' '[0-9]+ units dropped'); echo "$n: ${b:-no} blocks from files, ${d:-0} units dropped; $(grep -h 'units not used' /o/${n}e | sed 's/.*not used: //; s/; hints.*//')";
	eval "blocks=${b:-0} dropped=${d:-0}"; }
W=; go without
go first -A $S -H $H; echo "hints: $(ls $H | wc -l)"; timeout -s KILL 200 /e/tiny/a64run -N -c -A $S -H $H -F > /o/keep 2>&1 || bad "keeper: rc $?"; grep -h 'check: helper: /' /o/keep | sed 's/.*helper: /   /' | cut -c1-230
grep -q '4 hints taken, 4 files written' /o/keep || bad "not one file for each of drop, gonel, dlib1, dlib2"
# Part 1 of drop.c replaces a library 80 times, 40 of them with four threads in it; each unit in use must have come from a file and be dropped. In part 2 a thread
# often translates the new code before its file is attached; that unit is then looked at only after the next change and is refused ("page differs").
for k in 1 2 3 4 5; do go from$k -A $S -H $H; [ $blocks -gt 0 ] && [ $dropped -ge 80 ] || bad "from$k: too little came from files, so this tests nothing"; grep -h 'is not used\|does not map' /o/from${k}e | head -n 3; done
W=fork; go fork -A $S -H $H; [ "$(grep -c '^DROP PASS' /o/fork)" = 2 ] || bad "fork: not two processes"; [ $blocks -gt 0 ] || bad "fork: nothing from files"
# with a code cache that fills up: it is emptied while files are attached
W=; go small -S -A $S -H $H
echo "peak $(cat /sys/fs/cgroup/memory.peak)"; [ $r = 0 ] && echo "DROPTEST PASS" || echo "DROPTEST FAIL"
exit $r
