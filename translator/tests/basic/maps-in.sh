# Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
# Part maps: 16 KiB for the program over 4 KiB in the kernel: what is asked of the kernel at mapping, free and madvise, with holes in a block; -t and -U.
r=0
adv() { local n=$1; shift; A64SR_FAKE=1 A64SR_GUARD=1 timeout -s KILL 100 /e/a64run "$@" -R -d /d/adv /d/d0 > "/o/$n.txt" 2> "/o/$n.err"; local c=$?
	cat "/o/$n.txt"; echo "$n rc $c"
	[ $c = 0 ] && grep -q '^ADV PASS$' "/o/$n.txt" && ! grep -q BAD "/o/$n.txt" && [ "$(grep -c ' ok$' "/o/$n.txt")" = 22 ] || { r=1; echo "$n: WRONG"; tail -n 8 "/o/$n.err"; }
	sed -n 's/^a64run: test host: advice 5 for //p' "/o/$n.err" | cmp - /tmp/adv.want && echo "$n: the kernel got what is listed" || { r=1; echo "$n: what the kernel got: WRONG"; grep 'test host: advice' "/o/$n.err"; }; }
cat > /tmp/adv.want <<'S'
0x3000000000 size 0x1000
0x3001000000 size 0x1000
0x3002000000 size 0x5000
0x3003000000 size 0x1000
0x3004000000 size 0x4000
0x3005000064 size 0xf9c
0x3006000000 size 0x4000
0x3007000000 size 0x4000
0x3008000000 size 0x8000
0x3009000000 size 0x8000
0x300a002000 size 0x2000
0x300b000000 size 0x4000
S
adv adv
adv advprint -U
cmp /o/adv.txt /o/advprint.txt || { echo "the program's own output differs with -U"; r=1; }
a=$(grep -c '^a64run: place: REPAIRED madvise: call 75 ' /o/advprint.err) b=$(awk '/^a64run: place: FAILED call 75 error 22 / { n++ } /^a64run: place: failed call 75 error 22 kind [0-9]+: [0-9]+ times$/ { n += $(NF - 1) - 1 } END { print n + 0 }' /o/advprint.err) c=$(grep -c 'REPAIRED' /o/advprint.err)
echo "madvise: $a repaired (4), $b failed (6), $c repaired in all (4)"; [ "$a $b $c" = "4 6 4" ] || r=1
grep -m 2 REPAIRED /o/advprint.err
# frees NAME GUARD LINES A64RUN_OPTIONS -- WORDS: rt with the stand-in's deadly guard
frees() { local n=$1 g=$2 l=$3; shift 3; local o=(); while [ "$1" != -- ]; do o+=("$1"); shift; done; shift
	A64SR_FAKE=1 A64SR_GUARD=$g timeout -s KILL 100 /e/a64run "${o[@]}" -R -d /d/rt /d/d0 "$@" > "/o/$n.txt" 2> "/o/$n.err"; local c=$?
	cat "/o/$n.txt"; echo "$n rc $c"
	[ $c = 0 ] && grep -q '^RT PASS$' "/o/$n.txt" && ! grep -q BAD "/o/$n.txt" && [ "$(grep -c -E ': (alive|killed) ok$' "/o/$n.txt")" = "$l" ] || { r=1; echo "$n: WRONG"; tail -n 8 "/o/$n.err"; }; }
frees rt 1 55 --
sed -n 's/^a64run: test host: free of //p' /o/rt.err | grep '^0x3000[0-9a-f]\{6\} ' | sort | uniq -c | awk '{ print $2, $4, $1 }' > /o/rt.sizes
cmp /o/rt.sizes - <<'S' && echo "what the kernel got: as listed" || { r=1; echo "what the kernel got: WRONG"; cat /o/rt.sizes; }
0x3000000000 0x1000 4
0x3000100000 0x1000 4
0x3000200000 0x5000 4
0x3000300000 0x1000 4
0x3000400000 0x4000 4
0x3000500000 0x2000 4
0x3000600000 0x4000 4
0x3000700000 0x4000 4
0x3000800000 0x8000 4
0x3000900000 0x1000 4
0x3000900000 0x4000 4
0x3000a00000 0x4000 8
0x3000b02000 0x2000 3
0x3000c00000 0x4000 4
0x3000d00000 0x8000 4
S
frees rtprint 1 55 -U --
cmp /o/rt.txt /o/rtprint.txt || { echo "the program's own output differs with -U"; r=1; }
a=$(grep -c '^a64run: place: REPAIRED free: ' /o/rtprint.err) b=$(grep -c '^a64run: place: HOLE in a free: ' /o/rtprint.err) c=$(grep -c '^a64run: place: on, pid [0-9]*, /d/d0, started by hand, program at 0x' /o/rtprint.err)
echo "lines: $a repaired (20), $b holes (31), $c on (1)"; [ "$a $b $c" = "20 31 1" ] || r=1
grep -m 2 'REPAIRED' /o/rtprint.err; grep -m 2 'HOLE' /o/rtprint.err
grep 'HOLE' /o/rtprint.err | grep -v 'in what was asked' && { echo "a hole that a64run added"; r=1; }
frees behind map 4 -- behind
grep -q 'nothing could be mapped' /o/behind.err && { echo "behind: no mapping of the other thread"; r=1; }
frees under gone 4 -- under
[ "$(grep -c 'guard, nothing is mapped at 0x3000000000$' /o/under.err)" = 4 ] || { echo "under: not the guard"; r=1; }
frees cut cut 4 -U -- cut
[ "$(grep -c 'free of 0x3000400000 size 0x1000$' /o/cut.err)" = 4 ] && [ "$(grep -c '^a64run: place: STALE: the list had the block at 0x3000400000 ' /o/cut.err)" = 4 ] || { echo "cut: not the 4 KiB that are there"; r=1; }
run() { local n=$1; shift; A64SR_FAKE=1 timeout -s KILL 60 /e/a64run "$@" -R -d /d/maps /d/d0 > "/o/$n.txt" 2> "/o/$n.err"; local c=$?
	echo "$n rc $c"; [ $c = 0 ] && grep -q 'MAPS PASS' "/o/$n.txt" || { r=1; cat "/o/$n.txt"; tail -n 8 "/o/$n.err"; }; }
run plain
run trace -t
cmp /o/plain.txt /o/trace.txt || { echo "the program's own output differs with -t"; r=1; }
run places -U
cmp /o/plain.txt /o/places.txt || { echo "the program's own output differs with -U"; r=1; }
grep '^a64run: place: ' /o/places.err
grep -q -E '^a64run: place: /d/d0, started by hand: [0-9]+ kinds of new mappings, 0 kinds of requests, [1-9][0-9]* mappings now, 0 checks left out$' /o/places.err || { echo "places: not the expected line"; r=1; }
grep -E '^a64run: place: new: (trap|call) [1-9]' /o/places.err && { echo "places: a call of the program gave such a mapping"; r=1; }
grep -c 'map ' /o/plain.err && { echo "a map line without -t"; r=1; }
line() { grep -q -E "^a64run: map $1; program 0x[0-9a-f]+ cache (0|0x[0-9a-f]+) from $2\$" /o/trace.err && echo "line ok: $1" || { echo "line MISSING: $1; from $2"; r=1; }; }
H='0x[1-9a-f][0-9a-f]*' S='size 0x4000 mask 0'
line "trap 15: asked 0x3000010000 got $H $S flags 0x1 = 0" "$H"
line "trap 15: asked 0x3000020000 got 0x3000020000 $S flags 0 = 0" "$H"
line "trap 15: asked 0x3000020000 got none $S flags 0 = 0x3" "$H"
line "trap 15: asked unreadable got none $S flags 0x1 = 0x1" "$H 0x1234"
line "trap 10: asked 0x3000030000 got 0x3000030000 $S flags 0 = 0" ".*"
line "trap 10: asked unreadable got none $S flags 0x1 = 0x1" ".*"
line "message 4811: asked 0x3000040000 got $H $S flags 0x1 = 0" ".*"
line "message 4811: asked 0x3000050000 got 0x3000050000 $S flags 0 = 0" ".*"
line "message 4811: asked 0x3000050000 got none $S flags 0 = 0x3" ".*"
line "message 4800: asked 0x3000060000 got $H $S flags 0x1 = 0" ".*"
line "call 197: asked 0x3000070000 got $H $S flags 0x1002 = 0" ".*"
line "call 197: asked 0x3000080000 got 0x3000080000 $S flags 0x1012 = 0" ".*"
line "call 197: asked 0x3000090000 got none $S flags 0x2 = 0x9" ".*"
n=$(grep -c '^a64run: map ' /o/trace.err); echo "$n map lines"; [ "$n" = 13 ] || r=1
echo "peak $(cat /sys/fs/cgroup/memory.peak)"; [ $r = 0 ] && echo "MAPTEST PASS" || echo "MAPTEST FAIL"
exit $r
