# Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
# Part map: files run in place (-X) and copied. 1. The helper reads a new file once more before it gets its name. 2. A file is replaced or removed while a
# program has it mapped: the program goes on with the old one, every block still comes from it. 3. A file that was cut short is refused before anything of it is used.
# Not tested, because it can not be survived: a mapped file that is cut short or written to while it is in use. Our own tools never do that.
r=0 S=/o/sys H=/o/hints P="python3 -I /t/fmt3.py"
bad() { r=1; echo "BAD $*"; }
umask 022; mkdir -m 755 $S; mkdir $H /o/kept; chmod 1733 $H; ulimit -c 0
norm() { sed -E 's/0x[0-9a-f]{6,}/ADDR/g; s/\b(pid|tid) [0-9]+/\1 N/g' "$1"; }
val() { grep -h "$2" "/o/${1}e" | grep -oE "$3" | head -n 1 | grep -oE '[0-9]+'; }
same() { diff <(norm /o/plain) <(norm /o/$1) > /dev/null || bad "$1: other output"; }
R="-J -K /g/m1e" E="timeout -s KILL 240 /e/tiny/a64run"
$E -N $R > /o/plain 2> /o/plaine || bad "plain: rc $?"
$E -N -c -s -A $S -H $H $R > /o/first 2> /o/firste || bad "first: rc $?"; same first; n=$(ls -A $H | wc -l); [ $n -gt 0 ] || bad "no hint"; cp -a $H/* /o/kept/
# 1.
timeout -s KILL 240 /e/spoil/a64run -N -c -A $S -H $H -F > /o/spoil 2>&1; echo "spoiled: rc $?, $(grep -c "gets no name: sum of a unit's code" /o/spoil) refused, $(ls -A $S | wc -l) files; $(grep -h 'hints taken' /o/spoil)"
[ "$(grep -c "gets no name: sum of a unit's code" /o/spoil)" -ge 1 ] && [ -z "$(ls -A $S)" ] || bad "spoiled: a wrong file was not found, or something of it was left"
cp -a /o/kept/* $H/; $E -N -c -A $S -H $H -F > /o/keep 2>&1 || bad "keeper: rc $?"; grep -q 'gets no name' /o/keep && bad "keeper: a good file was refused"; echo "good: $(ls -A $S | wc -l) files"
F=$(ls -S $S/*.a64 | head -n 1)
for m in copied mapped; do X= W=r--p; [ $m = copied ] || X=-X W=r-xs
	go() { local n=$1-$m; $E $X -N -c -s -A $2 $R > /o/$n 2> /o/${n}e || bad "$n: rc $?"; same $n; }
	go all $S; all=$(val all-$m 'files used' '[0-9]+ blocks') maps=$(val all-$m 'files mapped' 'mapped: [0-9]+'); echo "$m: $all blocks from files, $maps files mapped"; [ "${all:-0}" -gt 0 ] || bad "$m: nothing from files, so this tests nothing"
	[ $m = copied ] && [ "$maps" != 0 ] && bad "copied: mapped"; [ $m = mapped ] && [ "$maps" = 0 ] && bad "mapped: not mapped"
	# 2. fmt3.py looks at the maps of the process it starts, so that must be a64run itself: the time limit is around fmt3.py
	for k in 1 2 3; do for c in replace remove; do n=$c$k-$m; D=/o/s-$n; cp -a $S $D; o=$(timeout -s KILL 240 $P while $D/$(basename $F) $c $W /o/$n /e/tiny/a64run $X -N -c -s -A $D $R); b=$(val $n 'files used' '[0-9]+ blocks'); echo "$n: $o ${b:-no} blocks from files"; same $n
		[ "$o" = "$c while mapped, the old one is still there: True; rc 0" ] || bad "$n: $o"; [ "$b" = "$all" ] || bad "$n: ${b:-no} blocks, not $all"; done; done
	# 3.
	z=$(stat -c %s $F); for l in 0 100 4096 $((z / 2)) $((z - 4096)) $((z - 1)); do D=/o/s-cut$l-$m; mkdir -m 755 $D; cp -a $F $D/; truncate -s $l $D/*; go cut$l $D; n=cut$l-$m; b=$(val $n 'files used' '[0-9]+ blocks'); k=$(val $n 'files mapped' 'mapped: [0-9]+')
		echo "$n: ${b:-no} blocks from files, ${k:-no} mapped"; [ "$b" = 0 ] && [ "$k" = 0 ] || bad "$n: used"; done
done
echo "peak $(cat /sys/fs/cgroup/memory.peak)"; [ $r = 0 ] && echo "MAPTEST PASS" || echo "MAPTEST FAIL"
exit $r
