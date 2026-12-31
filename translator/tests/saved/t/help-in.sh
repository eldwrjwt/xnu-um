# Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
# Part help: hints, keeper and worker, all with one user number (so giving up root is NOT tested here)
r=0
E=/e/a64run S=/o/sys H=/o/hints
bad() { r=1; echo "BAD $*"; }
umask 022
aside() { mkdir -p /o/aside; mv $H/* /o/aside/ 2> /dev/null; }
mkdir -m 755 $S /o/keep; mkdir $H; chmod 1733 $H
norm() { sed -E 's/0x[0-9a-f]{6,}/ADDR/g; s/\b(pid|tid) [0-9]+/\1 N/g' "$1"; }
keep() { timeout -s KILL 200 $E -N -c -A $S -H $H -F 2>&1 | cat > /o/keep.$1; local c=${PIPESTATUS[0]}; [ $c = 0 ] || bad "keeper $1: rc $c"; echo "$1: $(grep -h 'hints taken' /o/keep.$1 | sed 's/.*helper: //')"; grep -h 'a64run: helper:' /o/keep.$1 | grep -v taken | head -n 3
	[ -z "$(ls -A $H)" ] || { bad "$1: hints left"; ls -A $H; }; [ -z "$(find $S -name '*.new')" ] || bad "$1: half a file"; }
from() { grep -h 'files used' "$1" | grep -oE '[0-9]+ blocks' | head -n 1 | cut -d' ' -f1; }
sums() { (cd $S; sha256sum -- *.a64 2> /dev/null); }
prog() { local n=$1; shift; local o=$1; shift
	timeout -s KILL 200 $E -N $o "$@" > /o/$n.0 2> /o/$n.0e; local c0=$?
	timeout -s KILL 200 $E -N $o -s -A $S -H $H "$@" > /o/$n.1 2> /o/$n.1e; local c1=$?
	echo "$n: $(ls -A $H | wc -l) hints, $(cat $H/* | wc -c) bytes"; [ -n "$(ls -A $H)" ] || bad "$n: no hint"
	[ -z "$(ls -A $S)" ] || [ $n != d0 ] || bad "$n: the program wrote into root's folder"
	mkdir -p /o/keep/$n; cp $H/* /o/keep/$n/
	keep $n
	timeout -s KILL 200 $E -N $o -s -A $S -H $H "$@" > /o/$n.2 2> /o/$n.2e; local c2=$?
	[ $c0 = $c1 ] && [ $c0 = $c2 ] || bad "$n: rc $c0 $c1 $c2"
	diff <(norm /o/$n.0) <(norm /o/$n.1) > /dev/null && diff <(norm /o/$n.0) <(norm /o/$n.2) > /dev/null || bad "$n: other output"
	echo "$n: $(from /o/$n.2e) blocks from the helper's files"; [ "$(from /o/$n.2e)" -gt 0 ] || bad "$n: nothing from files"
	echo "$n: $(ls -A $H | wc -l) hints at the second start"; python3 -I /t/fmt2.py stat $H $S/*.a64 | head -n 6; mkdir -p /o/keep/$n-2; cp $H/* /o/keep/$n-2/ 2> /dev/null; keep ${n}again
	timeout -s KILL 200 $E -N $o -s -A $S -H $H "$@" > /o/$n.3 2> /o/$n.3e; echo "$n: $(ls -A $H | wc -l) hints at the third start"; aside; }
prog d0 "-c" -d /g/fd /g/d0
python3 -I /t/fmt2.py stat /o/keep/d0 $S/*.a64 | head -n 6
prog m1e "-J -K" /g/m1e
prog p3 "" /g/p3 all /g/p3 /usr/bin/true /usr/bin/env /g/p3 /g/p3
stat -c '%a %s %n' $S $S/* | sed 's/[0-9a-f]\{52\}\.\([0-9]\)\.a64/...\1/'
stat -c %a $S/* | grep -qv 644 && bad "mode of a file"
# the same hints once more into an empty folder: the same files
sums > /o/s1; mkdir -m 755 /o/sys2; T=$S; S=/o/sys2
for n in d0 d0-2 m1e m1e-2 p3 p3-2; do cp /o/keep/$n/* $H/ 2> /dev/null; keep x$n > /dev/null; done
sums > /o/s2; S=$T; diff /o/s1 /o/s2 > /dev/null && echo "the same hints give the same files" || { echo "the same hints give other files:"; diff /o/s1 /o/s2 | cut -c1-90 | head -n 8; }
# two hints for the same file at once
S=/o/sys3; mkdir -m 755 $S; F=$(ls -S /o/keep/d0/* | head -n 1); cp $F $H/one; cp $F $H/two; keep twice; [ $(ls $S | wc -l) = 1 ] || bad "twice: $(ls $S | wc -l) files"
# hints that must give nothing; every one alone in its own turn, nothing may be written
S=/o/sys4; mkdir -m 755 $S
cp /g/d0 /o/mine; chmod 644 /o/mine; cp /g/d0 /o/open; chmod 664 /o/open; cp /g/d0 /o/private; chmod 600 /o/private; ln -s /g/d0 /o/link; mkfifo /o/pipe; cp /g/d0 $'/o/new\nline'; chmod 644 $'/o/new\nline'
python3 -I /t/hints2.py $F /o/bad
for f in /o/bad/*; do n=$(basename $f); cp $f $H/; keep $n > /o/out; [ -z "$(ls -A $S)" ] && echo "$n: nothing written" || { bad "$n: was accepted"; mv $S/* /o/keep/; }; grep BAD /o/out; done
mkdir $H/folder; mkfifo $H/pipe; ln -s /g/d0 $H/link; ln $F $H/hard; keep odd; [ -z "$(ls -A $S)" ] || bad "odd things in the folder were accepted"
S=/o/sys6; mkdir -m 755 $S; cp $F $H/; keep plain > /dev/null; sums > /o/p1; mv $S/* /o/keep/; cp /o/bad3/sigsize $H/; keep sigsize; sums > /o/p2; diff /o/p1 /o/p2 > /dev/null && echo "a wrong signature size: the same file" || { [ ! -s /o/p2 ] && echo "a wrong signature size: nothing written" || bad "sigsize: another file"; }
# starts that are not code: a right file, or none, and the program still runs from it
S=/o/sys5; mkdir -m 755 $S; cp /o/bad2/* $H/; keep wild; timeout 200 $E -N -c -s -A $S -d /g/fd /g/d0 > /o/wild 2> /o/wilde; diff <(norm /o/d0.0) <(norm /o/wild) > /dev/null || bad "wild: other output"
[ "$(from /o/wilde)" -gt 0 ] || bad "wild: nothing used"; echo "wild: $(from /o/wilde) blocks from files, $(grep -h 'units not used' /o/wilde | sed 's/.*not used: //; s/;.*//')"
# the shared cache: a stand-in with one page of code. The program enters it, the worker too; a hint with another header's hash gives nothing
L=/opt/unixnu-linux; $L/llvm/bin/clang -target arm64e-apple-macos26.0 -march=armv8.5-a+pauth -O2 -ffreestanding -fno-builtin -fno-stack-protector -Wall -Wextra -Werror -fno-pic -static -I/gd -c /t/regcache.c -o /tmp/p.o &&
	$L/CommandLineTools/usr/bin/ld -arch arm64e -platform_version macos 26.0 26.0 -dylinker -dylinker_install_name /own/regcache -e _start -adhoc_codesign -o /o/regcache /tmp/p.o 2> /dev/null || bad "regcache does not build"
S=/o/sys7; mkdir -m 755 $S; export A64SR_FAKE=cache
reg() { timeout -s KILL 60 $E -R -c -s -A $S -H $H -d /o/regcache /g/d0 > /o/reg.$1 2> /o/reg.$1e; local c=$?; [ $c = 0 ] && grep -q '^REGCACHE PASS' /o/reg.$1 || bad "region $1: rc $c"; }
rkeep() { timeout -s KILL 60 $E -c -A $S -H $H -F 2>&1 | cat > /o/keep.$1; echo "$1: $(grep -h 'hints taken' /o/keep.$1 | sed 's/.*helper: //')"; grep -h 'check: helper' /o/keep.$1 | sed 's/.*a64run: //'; }
reg 1; python3 -I /t/fmt2.py stat $H; for f in $H/*; do python3 -I /t/hints.py --region $f && cp $f /o/reghint; done; [ -e /o/reghint ] || bad "no hint about the region"
rkeep region; reg 2; echo "region: $(from /o/reg.2e) blocks from files, $(ls -A $H | wc -l) hints at the second start"; ls -l $S | tail -n +2 | awk '{print $1, $5}'
aside; T=$S; S=/o/sys8; mkdir -m 755 $S; python3 -I /t/hints.py --otherheader /o/reghint > $H/x; rkeep otherheader; [ -z "$(ls -A $S)" ] || bad "a hint with another header's hash was accepted"
cp /o/reghint $H/; (unset A64SR_FAKE; export A64SR_FAKE=none; timeout 60 $E -A $S -H $H -F > /tmp/n 2>&1; tail -n 1 /tmp/n); [ -z "$(ls -A $S)" ] || bad "a region hint without a region was accepted"
unset A64SR_FAKE; aside
# off: no folder, wrong mode
chmod 755 $H; cp $F /o/x; mv $H /o/h2; keepoff() { timeout 60 $E -N -A $S -H $1 -F > /o/off 2>&1; echo "off $1: rc $? $(head -n 1 /o/off)"; }; keepoff /o/h2; keepoff /o/none; for m in 777 775 770 757; do chmod $m /o/h2; echo "mode $m:"; keepoff /o/h2; grep -q 'wrong owner or mode' /o/off || bad "a folder with mode $m was taken"; done
# a worker that closes its pipe and stays: ended after 8 s (MOST_TIME 2 in this build), nothing written, nobody left
S=/o/sys9; mkdir -m 755 $S; mkdir $H; chmod 1733 $H; cp $F $H/; t0=$SECONDS; timeout -s KILL 60 /e/sleep/a64run -N -c -A $S -H $H -F > /o/sleep 2>&1; c=$?; t=$((SECONDS - t0))
echo "sleeping worker: rc $c after $t s, $(grep -h 'hints taken' /o/sleep | sed 's/.*helper: //')"; [ $c = 0 ] && [ $t -ge 7 ] && [ $t -le 20 ] || bad "sleeping worker: rc $c, $t s"
[ -z "$(ls -A $S)" ] || bad "sleeping worker: something was written"
n=0; for p in /proc/[0-9]*; do [ "$(readlink $p/exe)" = /e/sleep/a64run ] && n=$((n + 1)); done; [ $n = 0 ] || bad "$n workers left"
[ ! -e /o/none ] || bad "a64run made the folder"
echo "peak $(cat /sys/fs/cgroup/memory.peak)"
[ $r = 0 ] && echo "HELPTEST PASS" || echo "HELPTEST FAIL"
exit $r
