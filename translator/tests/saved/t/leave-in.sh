# Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
# Part leave: 1. what a wrong signature's chance is; 2. a linker whose code is unmapped leaves its hint then, and its blocks come from files
r=0
S=/o/sys H=/o/hints M=${M:-}; E="/e/tiny/a64run $M"		# tiny: 256 bytes instead of 64 KiB
bad() { r=1; echo "BAD $*"; }
umask 022
mkdir -m 755 $S; mkdir $H; chmod 1733 $H
val() { sed -n "s/^$2 //p" "$1"; }
# 1. 20 processes with keys of their own, 65536 pairs each: 256 are expected to have the same signature, standard deviation 16. The check passes for exactly those.
t=0; for i in $(seq 20); do timeout 100 /e/a64run $M -N -J -K /g/sigs > /o/sigs.$i 2> /o/sigs.${i}e || bad "sigs $i: rc $?"; f=/o/sigs.$i; p=$(val $f passed); t=$((t + p)); echo "sigs $i: $(tr '\n' ' ' < $f)"
	[ "$p" = "$(val $f same)" ] && [ "$(val $f differ)" = 0 ] && [ "$(val $f forged)" = 0 ] && [ "$(val $f lost)" = 0 ] && [ "$(val $f bits)" = 255 ] || bad "sigs $i"
	[ "$p" -gt 160 ] && [ "$p" -lt 352 ] || bad "sigs $i: $p is not near 256"; done
echo "sigs: $t of 1310720 wrong checks passed, 5120 expected (deviation 71)"; [ $t -gt 4690 ] && [ $t -lt 5550 ] || bad "sigs: not one in 256"
[ "$(sort -u /o/sigs.*[0-9] | grep -c passed)" -gt 5 ] || bad "sigs: the keys are always the same"
# 2.
run() { local n=$1; shift; timeout -s KILL 100 $E -N -c -s -A $S -H $H -d /g/gonel /g/gone "$@" > /o/$n 2> /o/${n}e || bad "$n: rc $?"; grep -q '^GONE PASS' /o/$n || bad "$n: output"
	b=$(grep -h 'files used' /o/${n}e | grep -oE '[0-9]+ blocks' | head -n 1 | cut -d' ' -f1); h=$(ls -A $H | wc -l); echo "$n: $b blocks from files, $h hints"; grep -hE 'leaves the list|a hint|no hint|dynamic linker' /o/${n}e | sed 's/.*a64run: /   /' | cut -c1-200; }
order() { grep -nE 'a hint|leaves the list' /o/$1 | head -n 1 | grep -q 'a hint' || bad "$1: the file left the list before its hint"; }
run stays stay; [ $h = 2 ] || bad "stays: $h hints"; mkdir /o/h-stays; mv $H/* /o/h-stays/
run gone; [ $h = 2 ] || bad "gone: $h hints"; order gonee; mkdir /o/h-gone; cp $H/* /o/h-gone/
# the hint for the linker is the same as from a run in which it stays
for d in stays gone; do for f in /o/h-$d/*; do python3 -I -c "import sys,struct; b=open(sys.argv[1],'rb').read(); n,p=struct.unpack_from('<II',b,12); s=sorted(struct.unpack_from('<%dI'%n,b,len(b)-4*n)); print(b[-4*n-p:-4*n].split(b'\0')[0].decode(), n, s) if b'gonel' in b else 0" $f; done > /o/list-$d; done
grep -q gonel /o/list-gone && [ "$(grep -c . /o/list-gone)" = 1 -o "$(grep -c gonel /o/list-gone)" = 1 ] && diff <(grep gonel /o/list-stays) <(grep gonel /o/list-gone) || bad "the linker's hint differs"; grep gonel /o/list-gone | cut -c1-160
linkers() { local n=0 f; for f in $H/*; do grep -q gonel $f 2> /dev/null && n=$((n + 1)); done; echo $n; }
aside() { mkdir -p /o/aside; mv $H/* /o/aside/; }
aside; run part part; [ "$(linkers)" = 0 ] || bad "part: a hint after a partial unmap"; aside
run fork fork; [ "$(grep -c 'GONE PASS' /o/fork)" = 2 ] || bad "fork: not two processes"; [ "$(linkers)" = 1 ] || bad "fork: $(linkers) hints for the linker"; aside
# the hint can not be written: the unmap works as before
chmod 555 $H; run cannot; [ $h = 0 ] && grep -q 'a hint was refused, no hint after it' /o/cannote || bad "cannot: $h hints"; chmod 1733 $H
diff /o/gone /o/cannot > /dev/null || bad "cannot: other output"
cp /o/h-gone/* $H/
timeout -s KILL 100 $E -N -c -A $S -H $H -F > /o/keep 2>&1 || bad "keeper: rc $?"; [ "$(ls $S | wc -l)" = 2 ] || bad "not two files"
all=$(($(cut -d' ' -f2 /o/list-gone | grep -E '^[0-9]+$' | head -n 1)))
run again; [ $h = 0 ] || bad "again: $h hints"; [ "$b" -gt "$all" ] || bad "again: $b blocks from files, the linker alone has $all"
grep -h 'dynamic linker: [1-9]' /o/againe && bad "again: the linker is still translated"
# a refused hint ends hints only: the linker's file is taken away, so its unmap wants a hint, which is refused; the library mapped after that still comes from its file
E="/e/tiny/a64run $M"; run lib lib /g/golib; aside
S=/o/sys-lib; mkdir -m 755 $S; run lib0 lib /g/golib; f() { grep -l golib $H/*; }; [ "$(f | wc -l)" = 1 ] || bad "lib0: no hint for the library"; mkdir -p /o/aside; for x in $H/*; do [ $x = "$(f)" ] || mv $x /o/aside/; done
timeout -s KILL 100 $E -N -c -A $S -H $H -F > /o/keeplib 2>&1 || bad "keeper: rc $?"; [ "$(ls $S | wc -l)" = 1 ] || bad "lib: not one file"
chmod 555 $H; run lib1 lib /g/golib; [ $h = 0 ] && [ "$b" -gt 0 ] || bad "lib1: $h hints, $b blocks from files"; o=$(grep -h 'translations: [0-9]* opens' /o/lib1e); echo "lib1: ${o##*translations: }"
case $o in *"a hint was refused, no hint after it"*"one was refused"*) bad "lib1: reads were ended too" ;; *"a hint was refused, no hint after it"*) ;; *) bad "lib1: no refusal" ;; esac
n=$(grep -nE 'a hint$|is on the list' /o/lib1e | tail -n 2 | head -n 1); case $n in *"a hint") ;; *) bad "lib1: the library was not mapped after the refused hint: $n" ;; esac
chmod 1733 $H; aside
us() { local t=$(date +%s%N) i; for i in $(seq 20); do $1 -N -A /o/sys-t -H $H -d /g/fd /g/d0 > /dev/null 2>&1; done; echo $((($(date +%s%N) - t) / 20000)); }
mkdir -m 755 /o/sys-t; for k in 1 2 3; do a=-; [ ! -x /old/a64run ] || { a=$(us /old/a64run); aside; }; b=$(us "/e/a64run $M"); aside; echo "first runs of d0, us each: the older build (OLD) $a, this tree $b"; done
us2() { local t=$(date +%s%N) i; for i in $(seq 40); do $1 -N -A /o/sys-t -H $H -d /g/gonel /g/gone > /dev/null 2>&1; done; echo $((($(date +%s%N) - t) / 40000)); }
for k in 1 2 3; do a=-; [ ! -x /old/a64run ] || { a=$(us2 /old/a64run); aside; }; b=$(us2 "/e/a64run $M"); echo "first runs of gone, us each: the older build (OLD) $a, this tree $b; this tree left $(linkers) hints for the linker"; [ "$(linkers)" = 40 ] || bad "gone: not 40"; aside; done
echo "peak $(cat /sys/fs/cgroup/memory.peak)"
[ $r = 0 ] && echo "LEAVETEST PASS" || echo "LEAVETEST FAIL"
exit $r
