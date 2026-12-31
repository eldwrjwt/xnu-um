# Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
# Part sums: two units of the same page (two pieces of one file), and the page is replaced by mmap between and under them (n/drop.c). The sum of a page is
# kept for its next unit and must be made again after every replacement. $M: empty or -X. Our own programs only.
r=0 M=${M:-} S=/o/sys H=/o/hints
bad() { r=1; echo "BAD $*"; }
umask 022; mkdir -m 755 $S; mkdir $H; chmod 1733 $H
num() { grep -h "$2" "/o/${1}e" | grep -oE "$3 [0-9]+|[0-9]+ $3" | grep -oE '[0-9]+' | sort -n | tail -n 1; }
go() { local n=$1; shift; timeout -s KILL 200 /e/tiny/a64run $M -N -c -s "$@" -d /g/gonel /g/drop /g/dlib1 /g/dlib2 $W > /o/$n 2> /o/${n}e || { bad "$n: rc $?"; tail -n 4 /o/${n}e; }; grep -q '^DROP PASS' /o/$n && ! grep -q BAD /o/$n || { bad "$n: output"; head -n 5 /o/$n; }
	made=$(num $n 'pages compared' 'made for it') kept=$(num $n 'pages compared' 'from before') dropped=$(num $n 'files used' 'units dropped') made=${made:-0} kept=${kept:-0} dropped=${dropped:-0}
	echo "$n: $dropped units dropped; sums made $made, kept ones used $kept; $(grep -h 'units not used' /o/${n}e | sed 's/.*not used: //; s/; hints.*//')"; }
keep() { timeout -s KILL 200 /e/tiny/a64run -N -c -A $S -H $H -F > /o/keep$1 2>&1 || bad "keeper $1: rc $?"; grep -h 'hints taken' /o/keep$1; }
W=first; go one -A $S -H $H; keep 1
W=; go two -A $S -H $H; keep 2
n=$(ls $S | grep -c '\.1\.a64$'); echo "second pieces: $n"; [ $n -ge 2 ] || bad "not two units for each library's page"
for k in 1 2 3; do go from$k -A $S; [ $dropped -ge 80 ] && [ $made -ge 80 ] && [ $kept -ge 40 ] || bad "from$k: a page is replaced 80 times, so at least 80 sums must be made; and most of the time a second unit must use one"; done
W=forkbusy; for k in 1 2 3; do go busy$k -A $S; echo "busy$k: $(grep -E '^(children|calls)' /o/busy$k | tr '\n' ' ')"; grep -q '^children right 40$' /o/busy$k && [ $dropped -ge 19 ] || bad "busy$k: 40 children, and 19 of the 20 changes at the gate take away a unit that a thread or the caller has loaded"; done
W=fork; go fork -A $S; [ "$(grep -c '^DROP PASS' /o/fork)" = 2 ] || bad "fork: not two processes"
echo "peak $(cat /sys/fs/cgroup/memory.peak)"; [ $r = 0 ] && echo "SUMSTEST PASS" || echo "SUMSTEST FAIL"
exit $r
