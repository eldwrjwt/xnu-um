# Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
# Part fmt: format 2 by the way it is really used: a program leaves a hint, the keeper writes, the next start reads.
# All with one user number, so giving up root is not tested here. Our own programs only.
r=0
M=${M:-} E="/e/a64run $M" S=/o/sys H=/o/hints
P="python3 -I /t/fmt3.py"
bad() { r=1; echo "BAD $*"; }
umask 022
norm() { sed -E 's/0x[0-9a-f]{6,}/ADDR/g; s/\b(pid|tid) [0-9]+/\1 N/g' "$1"; }
from() { grep -h 'files used' "$1" | grep -oE '[0-9]+ blocks' | head -n 1 | cut -d' ' -f1; }
new() { S=/o/sys-$1; mkdir -m 755 $S; }
keep() { timeout -s KILL 200 $E -N -c -A $S -H $H -F > /o/keep.$1 2>&1 || bad "keeper $1: rc $?"; [ -z "$(ls -A $H)" ] || bad "$1: hints left"; [ -z "$(find $S -name '*.new')" ] || bad "$1: half a file"; grep -h 'check: helper: /' /o/keep.$1 | sed 's/.*helper: /   /' | cut -c1-230; }
run() { local n=$1; shift; timeout -s KILL 200 $E -N -c -s -A $S -H $H "$@" > /o/$n 2> /o/${n}e; }
same() { diff <(norm /o/$1) <(norm /o/$2) > /dev/null || bad "$2: other output"; }
mkdir $H; chmod 1733 $H
aside() { mkdir -p /o/aside; mv $H/* /o/aside/ 2> /dev/null; }
# 1. three starts: to a hint, from the files, and no third hint
three() { local n=$1 k c; shift; new $n
	timeout -s KILL 200 $E -N "$@" > /o/$n.0 2> /o/$n.0e; local c0=$?
	for k in 1 2 3; do run $n.$k "$@"; c=$?; [ $c = $c0 ] || bad "$n run $k: rc $c, not $c0"; same $n.0 $n.$k; echo "$n run $k: $(from /o/$n.${k}e) blocks from files, $(ls -A $H | wc -l) hints"
		[ $k = 1 ] && [ -z "$(ls -A $H)" ] && bad "$n: no hint"; [ $k = 1 ] && mkdir /o/h-$n && cp $H/* /o/h-$n/; [ $k -gt 1 ] && [ -n "$(ls -A $H)" ] && bad "$n run $k: a hint again"; keep $n.$k; done
	[ "$(from /o/$n.2e)" -gt 0 ] 2> /dev/null || bad "$n: nothing from the files"; $P show $S/*.a64; }
three d0 -d /g/fd /g/d0
three message -d /g/fd /g/d0 message
three m1e -J -K /g/m1e
three p3 /g/p3 all /g/p3 /usr/bin/true /usr/bin/env /g/p3 /g/p3
# 2. pieces: the starts of m1e in 12 hints, one after another: up to 8 files, then one for all; every block once; the program runs from them each time
E="/e/small/a64run $M"; new pieces; F=$(ls -S /o/h-m1e/* | head -n 1); $P split $F 12 /o/split
for f in /o/split/*; do n=$(basename $f); cp $f $H/; keep p$n; echo "after $n: $(ls $S | wc -l) files"; run pieces.$n -J -K /g/m1e || bad "pieces $n: rc $?"; same m1e.0 pieces.$n; aside; done
$P show $S/*.a64 | tee /o/show.pieces; grep -q ' 0 twice' /o/show.pieces || bad "blocks twice"
a=$(tail -n 1 /o/show.pieces | cut -d' ' -f2); b=$($P show /o/sys-m1e/*.a64 | tail -n 1 | cut -d' ' -f2); [ "$a" = "$b" ] || bad "pieces hold $a blocks, one file $b"
# as after an end between rename and removal: the file for all, and the pieces that are in it
cp -r $S /o/sys-twice; S=/o/sys-twice; one=$(ls $S | head -n 1); for k in 3 4 5; do cp $S/$one $S/${one%.0.a64}.$k.a64 2> /dev/null; done; run twice -J -K /g/m1e || bad "twice: rc $?"; same m1e.0 twice; echo "twice: $(from /o/twicee) blocks from files"; [ "$(from /o/twicee)" -gt 0 ] || bad "twice: nothing used"; aside
E="/e/a64run $M"
# 3. too little that is new: no hint, and a hint all the same gives no file
new little; $P split $F 100 /o/little; cp /o/little/00 $H/; keep little0; cp /o/little/01 $H/; keep little1; [ $(ls $S | wc -l) = 1 ] || bad "a further file for little"
# 4. damage. In a unit: it is not used, the rest is; in the directory: nothing of the file is used, a hint follows, and the new file is good
cp -r /o/sys-m1e /o/sys-unit; S=/o/sys-unit; for f in $S/*; do $P flip $f unit; done; run unit -J -K /g/m1e || bad "unit: rc $?"; same m1e.0 unit; echo "damaged units: $(from /o/unite) blocks used, $(grep -h 'units not used' /o/unite | grep -oE '[0-9]+ damaged')"; [ "$(from /o/unite)" = 0 ] || bad "a damaged unit was used"; aside
cp -r /o/sys-m1e /o/sys-dir; S=/o/sys-dir; for f in $S/*; do $P flip $f directory; done; run dir -J -K /g/m1e || bad "directory: rc $?"; same m1e.0 dir; [ "$(from /o/dire)" = 0 ] || bad "a file with a damaged directory was used"; [ -n "$(ls -A $H)" ] || bad "directory: no hint"
keep dir; run dir2 -J -K /g/m1e; same m1e.0 dir2; echo "after the repair: $(from /o/dir2e) blocks from files"; [ "$(from /o/dir2e)" -gt 0 ] || bad "directory: not repaired"; aside
# 4b. the same in the code of every unit. Only for copied files: nobody sums up a mapped file's code but the helper, before the file gets its name (map-in.sh)
[ -n "$M" ] || { cp -r /o/sys-m1e /o/sys-code; S=/o/sys-code; for f in $S/*; do $P flip $f code; done; run code -J -K /g/m1e || bad "code: rc $?"; same m1e.0 code; echo "damaged code: $(from /o/codee) blocks used, $(grep -h 'units not used' /o/codee | grep -oE '[0-9]+ damaged')"; [ "$(from /o/codee)" = 0 ] && ! grep -q ' 0 damaged' /o/codee || bad "damaged code was used"; aside; }
# 4c. how a file is mapped: never with write; without -X only to be read
S=/o/sys-m1e; o=$($P maps /o/maps $E -N -A $S -H $H -J -K /g/m1e); echo "maps: $o"; case "$M $o" in "-X forms r--p r-xs ;"*"rc 0") ;; " forms r--p ;"*"rc 0") ;; *) bad "maps: $o" ;; esac; same m1e.0 maps; aside
# 4d. a file is replaced by another one, by rename, while a program runs from it. The other one is damaged in a place that both forms look at, or only copied files
KIND=code; [ -z "$M" ] || KIND=unit
cp -r /o/sys-m1e /o/sys-ren; S=/o/sys-ren; (sleep 0.03; for k in $(seq 20); do for f in $S/*.a64; do cp $f $S/x.tmp; $P flip $S/x.tmp $KIND; mv $S/x.tmp $f; done; sleep 0.002; done) & run ren -J -K /g/m1e || bad "ren: rc $?"; wait; same m1e.0 ren; echo "replaced while it ran: $(from /o/rene) blocks from files"; aside
# 5. the file is cut short while it is mapped. Only for copied files: a mapped one is one that nobody can cut short
[ -n "$M" ] || for k in 1 2 3; do cp -r /o/sys-m1e /o/sys-cut$k; S=/o/sys-cut$k; $P cut $(ls -S $S/*.a64 | head -n 1) /o/cut$k $E -N -c -s -A $S -H $H -J -K /g/m1e > /o/cutrc$k; cat /o/cutrc$k; grep -q '^cut while mapped 0$' /o/cutrc$k || bad "cut: $(cat /o/cutrc$k)"; same m1e.0 cut$k; grep -h 'units not used' /o/cut${k}e | sed 's/.*not used: /   /; s/;.*//'; aside; done
# 6. twenty programs end together: one file for each image, one time
new twenty; for k in $(seq 20); do $E -N -A $S -H $H -d /g/fd /g/d0 > /o/t$k 2>&1 & done; wait; echo "twenty: $(ls -A $H | wc -l) hints"; keep twenty > /dev/null; echo "twenty: $(ls $S | wc -l) files, $(grep -hc 'nothing written' /o/keep.twenty) times nothing written"; [ "$(ls $S | wc -l)" = "$(ls /o/sys-d0 | wc -l)" ] || bad "twenty: other files"
# 7. the keeper is killed at any time; what is there then is always good, and the next one goes on
E="/e/small/a64run $M"; new kill; for k in $(seq 12); do cp /o/split/$(printf %02d $((k - 1))) $H/; timeout -s KILL 0.0$((k * 7 % 90 + 10)) $E -N -A $S -H $H -F > /dev/null 2>&1; done
run killed -J -K /g/m1e || bad "killed: rc $?"; same m1e.0 killed; aside; echo "killed: $(ls $S | grep -c 'a64$') files, $(ls $S | grep -c new) unfinished, $(from /o/killede) blocks from files, $(grep -h 'not usable' /o/killede | grep -oE '[0-9]+ not usable')"
grep -q ' 0 not usable' /o/killede || bad "killed: a file is not usable"; sleep 1; n=0; for p in /proc/[0-9]*; do [ "$(readlink $p/exe)" = ${E%% *} ] && n=$((n + 1)); done; echo "killed: $n workers left"; E="/e/a64run $M"
# 8. memory: private, the largest seen; without files, from files
for n in d0 m1e; do S=/o/sys-$n; case $n in d0) A="-d /g/fd /g/d0" ;; m1e) A="-J -K /g/m1e" ;; esac
	echo "$n without: $($P where /o/mem $E -N $A)"; echo "$n from files: $($P where /o/mem $E -N -A $S -H $H $A)"; mkdir -p -m 755 /o/none-$n; echo "$n leaves a hint: $($P where /o/mem $E -N -A /o/none-$n -H $H $A)"; aside
	for k in 1 2 3; do echo "$n private KiB, rc: without $($P peak /o/mem $E -N $A), from files $($P peak /o/mem $E -N -A $S -H $H $A)"; done; aside; done
# 9. fifty short programs, one after another: without files, first time with hints, with the files
new fifty; loop() { local t=$(date +%s%N) k; for k in $(seq 50); do $E -N "$@" -d /g/fd /g/d0 > /dev/null 2>&1; done; echo "$((($(date +%s%N) - t) / 50000)) us each"; }
echo "fifty without: $(loop)"; echo "fifty first time: $(loop -A $S -H $H), $(ls -A $H | wc -l) hints"; t=$(date +%s%N); keep fifty > /dev/null; echo "the keeper for them: $((($(date +%s%N) - t) / 1000)) us"; echo "fifty from files: $(loop -A $S -H $H), $(ls -A $H | wc -l) hints"; echo "fifty without: $(loop)"
# 10. another thread has the engine's lock and never gives it back: the program ends all the same, with its own result, soon, and leaves no hint
new hold; for o in "" -s; do t=$(date +%s%N); timeout -s KILL 20 /e/hold/a64run $M -N $o -A $S -H $H -d /g/fd /g/d0 > /o/hold$o 2> /o/hold${o}e; c=$?; t=$((($(date +%s%N) - t) / 1000)); echo "lock held $o: rc $c after $t us, $(ls -A $H | wc -l) hints"
	[ $c = 0 ] && [ $t -lt 1500000 ] && [ -z "$(ls -A $H)" ] || bad "lock held $o"; same d0.0 hold$o; done; grep -q 'keeps the engine' /o/hold-se && grep -h 'keeps the engine' /o/hold-se || bad "lock held: it was not held"
grep -h 'pages the kernel was asked' /o/d0.1e /o/d0.2e /o/message.1e /o/message.2e /o/p3.1e /o/p3.2e | sort | uniq -c | sed 's/a64run: check: //'
# 11. the folder for hints without the right to read it, as for other users: the hint is there all the same
new noread; chmod 1333 $H; run noread -d /g/fd /g/d0 || bad "noread: rc $?"; ls $H > /dev/null 2>&1 && bad "noread: the folder can be read, so this tests nothing"; chmod 1733 $H; echo "no right to read: $(ls -A $H | wc -l) hints"; [ "$(ls -A $H | wc -l)" = 2 ] || bad "noread: no hints"; same d0.0 noread; aside
# 12. a program that may not write files: ends as always, no hint
new nofile; (ulimit -f 0; exec timeout -s KILL 60 $E -N -A $S -H $H -d /g/fd /g/d0) 2> >(cat > /o/nofilee) | cat > /o/nofile; c=${PIPESTATUS[0]}; echo "file size limit 0: rc $c, $(ls -A $H | wc -l) hints"; [ $c = 0 ] && [ -z "$(ls -A $H)" ] || bad "nofile"; same d0.0 nofile; aside
# 13. what is new can not be saved at all: one hint, a file that says so, no hint again. tiny: 256 bytes instead of 64 KiB
E="/e/tiny/a64run $M"; new cannot; $P without $F /o/sys-m1e/*.a64 /o/cannot.hint; cp /o/cannot.hint $H/x; keep cannot0; a=$(ls $S | wc -l)
for k in 1 2 3; do run cannot.$k -J -K /g/m1e || bad "cannot: rc $?"; n=$(ls -A $H | wc -l); g=0; [ $k = 1 ] || g=$($P again $H $S/*.a64); echo "can not be saved, start $k: $n hints with $g of those starts, $(ls $S | wc -l) files"; [ $k = 1 ] && [ $n != 1 ] && bad "cannot: no hint at the first start, so this tests nothing"; [ "$g" = 0 ] || bad "cannot: a hint again for what a file says can not be saved"; keep cannot$k; done
[ $a = 1 ] && [ "$(ls $S | wc -l)" -gt 1 ] || bad "cannot: no file that says so"; E="/e/a64run $M"
# 14. a folder full of folders that can not be removed: hints are still found
new full; for k in $(seq 1100); do mkdir -p $H/$(printf %04d $k)/x; done; cp /o/h-d0/* $H/; timeout -s KILL 200 $E -N -c -A $S -H $H -F 2>&1 | cat > /o/full; echo "1100 folders: $(grep -h 'hints taken' /o/full | sed 's/.*helper: //'), $(ls $S | wc -l) files, $(ls $H | wc -l) left"; [ "$(ls $S | wc -l)" = 2 ] || bad "full: no files"; aside
# m1e waits for its threads with a system call only when they are not done yet, so a run can have two blocks more than another.
# 15. one damaged unit: a hint, one new file for all, nothing damaged any more, every block is there
cp -r /o/sys-m1e /o/sys-one; S=/o/sys-one; $P flip $S/*.a64 first; run one.1 -J -K /g/m1e || bad "one: rc $?"; same m1e.0 one.1; echo "one damaged unit: $(from /o/one.1e) blocks from files, $(ls -A $H | wc -l) hints"; [ "$(ls -A $H | wc -l)" = 1 ] || bad "one: no hint"
keep one; run one.2 -J -K /g/m1e || bad "one: rc $?"; same m1e.0 one.2; echo "after it: $(from /o/one.2e) blocks from files, $(ls -A $H | wc -l) hints, $(ls $S | wc -l) files"; [ "$(from /o/one.2e)" -ge "$(from /o/m1e.2e)" ] && [ -z "$(ls -A $H)" ] && grep -q ' 0 damaged' /o/one.2e || bad "one: not repaired"; aside
# 16. what the keeper costs for the largest program here: first file, and one file made of all with every unit read
K="python3 -I /t/fmt4.py cost"; new cost; echo "keeper with nothing to do: $($K /o/cost0 $E -N -c -A $S -H $H -F)"; cp $F $H/; echo "keeper, first file: $($K /o/cost1 $E -N -c -A $S -H $H -F)"; ls -l $S | tail -n 1 | cut -c1-60
$P flip $S/*.a64 first; run cost2 -J -K /g/m1e; echo "keeper, one file for all: $($K /o/cost3 $E -N -c -A $S -H $H -F)"; grep -q 'joined into one' /o/cost3 || bad "cost: not a file for all"; aside
echo "peak $(cat /sys/fs/cgroup/memory.peak)"
[ $r = 0 ] && echo "FMT3TEST PASS" || echo "FMT3TEST FAIL"
exit $r
