# Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
# Part load: attaching saved files: the same output, damaged files, wrong names and places, the size limit, and the shared region.
r=0
M=${M:-}; E="/e/a64run $M"
bad() { r=1; echo "BAD $*"; }
umask 022
aside() { mkdir -p /o/aside; mv $H/* /o/aside/ 2> /dev/null; }
H=/o/hints; mkdir $H; chmod 1733 $H
keep() { timeout -s KILL 240 $E -N -c -A "$1" -H $H -F > /o/keeper 2>&1 || bad "keeper: rc $?"; [ -z "$(ls -A $H)" ] || bad "hints left"; }
# what may differ from run to run: addresses, times, numbers of processes
norm() { sed -E 's/0x[0-9a-f]{6,}/ADDR/g; s/\b(pid|tid) [0-9]+/\1 N/g' "$1"; }
# three NAME RC FOLDER ARGS...: without files, first run, second run; the program's output and exit code are the same in all three
three() { local n=$1 want=$2 dir=$3 c k; shift 3; [ -d $dir ] || mkdir -m 755 $dir
	timeout -s KILL 240 $E "$@" > "/o/$n.0" 2> "/o/$n.0e"; c=$?; [ $c = "$want" ] || bad "$n without files: rc $c"
	for k in 1 2; do timeout -s KILL 240 $E -A "$dir" -H $H -c -s "$@" > "/o/$n.$k" 2> "/o/$n.${k}e"; c=$?; if [ "${A64SR_FAKE:-}" ]; then aside; else keep "$dir"; fi; [ $c = "$want" ] || { bad "$n run $k: rc $c"; tail -n 5 -- "/o/$n.${k}e"; }
		diff <(norm "/o/$n.0") <(norm "/o/$n.$k") > "/o/$n.d$k" || { bad "$n run $k: other output"; head -n 6 "/o/$n.d$k"; }; done
	for k in 1 2; do echo "$n run $k: $(grep -h 'blocks, .* translated into' "/o/$n.${k}e" | tail -n 1 | sed 's/.*a64run: //')"; grep -h '^.*saved translations: [0-9u]' "/o/$n.${k}e" | grep -v check: | tail -n 2 | sed "s/.*a64run: /   /"; done; }
from() { grep -h 'files used' "/o/$1" | grep -oE '[0-9]+ blocks' | head -n 1 | cut -d' ' -f1; }
C=/o/cache
three d0 0 $C -N -d /g/fd /g/d0
three message 0 $C -N -d /g/fd /g/d0 message
three m1e 0 $C -N -J -K /g/m1e
three m1eoff 1 $C -N -J /g/m1e
three m1esmall 0 /o/csmall -N -S -J -K /g/m1e
printf '#! /g/p3\tscript one  two \nnothing\n' > /o/s.sh && chmod 755 /o/s.sh; cp /g/p3 /o/plain && chmod 644 /o/plain
three p3 0 $C -N /g/p3 all /g/p3 /usr/bin/true /usr/bin/env /o/s.sh /o/plain
# the kernel is asked about the same pages with and without files (message: a page is asked for again when something new of it is translated after a change of the memory map)
asked() { grep -h 'pages the kernel was asked about' "/o/$1" | grep -oE ': [0-9]+' | head -n 1; }
$E -c -N -d /g/fd /g/d0 > /o/ask0 2> /o/ask0e; $E -c -N -d /g/fd /g/d0 message > /o/ask1 2> /o/ask1e
echo "pages asked: d0$(asked ask0e) without,$(asked d0.2e) with files; message$(asked ask1e) without,$(asked message.2e) with"
[ -n "$(asked ask0e)" ] && [ "$(asked ask0e)" = "$(asked d0.2e)" ] || bad "pages asked"
for n in d0 m1e p3; do [ "$(from $n.2e)" -gt 0 ] 2>/dev/null || bad "$n: nothing came from the files"; done
stat -c '%a %s %n' $C $C/* | sed 's/[0-9a-f]\{52\}\.\([0-9]\)\.a64/...\1/'
[ "$(stat -c %a $C)" = 755 ] && ! stat -c %a $C/* | grep -qv 644 || bad "rights of the folder or the files"
[ -z "$(find $C -name '*.new')" ] || bad "a file was left half written"
# files that must not be used: every byte of one kind of damage, always with the right output and nothing taken
one() { local n=$1; shift; timeout -s KILL 240 $E -A "$@" -N -c -s -J -K /g/m1e > /o/n.$n 2> /o/n.${n}e; local c=$?; [ $c = 0 ] || bad "$n: rc $c"; diff <(norm /o/m1e.0) <(norm /o/n.$n) > /dev/null || bad "$n: other output"
	echo "$n: $(from n.${n}e) blocks from files; $(grep -h 'is not used' /o/n.${n}e | sed 's/.*not used: /refused: /' | head -n 1)"; }
none() { one "$@"; [ "$(from n.${1}e)" = 0 ] || bad "$1: was used"; }
M=$(ls -S $C/*.a64 | head -n 1)
mkdir /o/t; fresh() { D=${T:-/o/t}/$1; mkdir -m 755 $D; cp $C/*.a64 $D/; chmod 644 $D/*; F=$D/$(basename $M); }
fresh ok; one ok $D; [ "$(from n.oke)" -gt 0 ] || bad "a copy is not used"
# /tmp is mounted noexec: the kernel refuses to map a file's code there (EPERM). Copied: used all the same. Mapped: the first refusal is counted, then everything is copied, nothing is lost and saving stays on
T=/tmp fresh noexec; one noexec $D -H $H; case $E in *-X*) [ "$(from n.noexece)" = "$(from n.oke)" ] && [ "$(grep -c "does not map a file's code: error 1$" /o/n.noexece)" = 1 ] && grep -q 'files mapped: 0, mappings that the kernel refused: 1$' /o/n.noexece && ! grep -q 'one was refused' /o/n.noexece ;;
	*) [ "$(from n.noexece)" -gt 0 ] ;; esac || bad "noexec: not as it should be"
fresh mode; chmod 664 $F; none mode $D
fresh dirmode; chmod 775 $D; none dirmode $D
fresh link; ln $F $D/second; none link $D
fresh sym; mv $F $D/x; ln -s x $F; none sym $D
fresh cut; truncate -s -4096 $F; none cut $D
fresh head; printf '\x55' | dd of=$F bs=1 seek=40 conv=notrunc 2> /dev/null; none head $D
fresh tables; printf '\x55' | dd of=$F bs=1 seek=700 conv=notrunc 2> /dev/null; none tables $D
# one bit in each byte of the header, and in 40 places of the directory behind it: never used, always the right output
fresh bits; cp $F /tmp/whole; size=$(python3 -I -c "import struct,sys; print(struct.unpack_from('<I', open(sys.argv[1], 'rb').read(), 80)[0])" $F); used=0 nbits=0
for at in $(seq 0 119) $(seq 120 $((size / 40)) $((119 + size))); do cp /tmp/whole $F; chmod 644 $F; python3 -I /t/fmt2.py bit $F $at; none bits $D > /tmp/say || cat /tmp/say; nbits=$((nbits + 1)); [ "$(from n.bitse)" = 0 ] || used=$((used + 1)); done
echo "bits: $nbits places in header and directory ($size bytes), $used times used"; [ $nbits -ge 160 ] || bad "bits: too few"
clang++-19 -std=c++20 -O2 -I/crc -o /o/crctest /t/crctest.cc && /o/crctest || bad "crctest"
fresh key; for f in $D/*; do [ $f = $F ] || { cp $f /tmp/other; cp /tmp/other $F; break; }; done; none key $D
fresh code; python3 -I /t/fmt2.py flip $F unit; none code $D; grep -q ' 0 page differs, [1-9][0-9]* damaged' /o/n.codee || bad 'code: not refused for its sum'
# a mapped file's code was summed up by the helper before it got its name, and is not again: only for copied files
case $E in *-X*) ;; *) fresh code2; python3 -I /t/fmt2.py flip $F code; none code2 $D; grep -q ' 0 page differs, [1-9][0-9]* damaged' /o/n.code2e || bad 'code2: not refused for its sum' ;; esac
fresh swap; python3 -I /t/fmt2.py swap $F; one swap $D; want=$(python3 -I /t/fmt3.py rest $F); [ "$(from n.swape)" = "$want" ] && grep -q ' 2 damaged' /o/n.swape || bad "swap: not exactly the $want blocks of the other units"; grep -h 'units not used' /o/n.swape | sed 's/.*a64run: /   /'
grep -h 'units not used' /o/n.codee | sed 's/.*a64run: /   /'
ln -s $C /tmp/dirlink; none dirlink /tmp/dirlink
# the limit: longest unused first, only names of our own form
cp -r $C /tmp/lim; Z=0000000000000000000000000000000000000000000000000000000000000
S=$(cat /tmp/lim/*.a64 | wc -c); Y=$(((1048576 - S) * 3 / 5)); [ $Y -gt 50000 ] || bad "limit: $S bytes, no room for this test"	# one of them fits beside the files, two do not
for n in 1 2 3; do head -c $Y /dev/zero > /tmp/lim/$Z$n$n$n.0.a64; touch -d "2020-01-0$n" /tmp/lim/$Z$n$n$n.0.a64; done; head -c 2000000 /dev/zero > /tmp/lim/notes.txt; touch -d 2019-01-01 /tmp/lim/notes.txt
mv /tmp/lim/$(basename $M) /tmp/oldfile
timeout -s KILL 240 $E -A /tmp/lim -H $H -N -c -s -J -K /g/m1e > /tmp/a 2> /o/lim.err || bad "limit: rc"
timeout -s KILL 240 $E -A /tmp/lim -L 1 -H $H -N -c -F > /o/lim.keep 2>&1 || bad "limit: keeper"
sum=$(cat /tmp/lim/*.a64 | wc -c); echo "limit 1 MB: $sum bytes left; $(cd /tmp/lim; ls | sed 's/^[0-9a-f]\{58\}//' | tr '\n' ' ')"
[ "$sum" -le 1048576 ] && [ ! -e /tmp/lim/${Z}111.0.a64 ] && [ ! -e /tmp/lim/${Z}222.0.a64 ] && [ -e /tmp/lim/${Z}333.0.a64 ] && [ -e /tmp/lim/notes.txt ] && [ -e /tmp/lim/$(basename $M) ] || bad "the limit"
# The linker /reg/reg does these tests and ends: the program d0 has a file that is attached, but it never runs. No keeper runs here, so both runs leave the same hint about /reg/reg.
if [ -x /reg/reg ]; then for t in run second leave; do w=0; [ $t = mainend ] && w=7; export A64SR_FAKE=1; three reg$t $w $C -R -d /reg/reg /g/d0 $t; done; fi
echo "peak $(cat /sys/fs/cgroup/memory.peak)"; du -sb $C
[ $r = 0 ] && echo "LOADTEST PASS" || echo "LOADTEST FAIL"
exit $r
