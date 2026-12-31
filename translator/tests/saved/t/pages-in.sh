# Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
# Part pages: a build to compare with (/x, REF) and ours without files (/e), and ours from files: how often the kernel is asked about a page, blocks, and private memory.
# It fails only when a program's output or exit code differs; the figures are for reading. Our own programs only.
r=0 P="python3 -I /t/fmt3.py" S=/o/sys H=/o/hints
bad() { r=1; echo "BAD $*"; }
norm() { grep -v '^a64run: ' "$1" | sed -E 's/0x[0-9a-f]{6,}/ADDR/g; s/\b(pid|tid) [0-9]+/\1 N/g'; }
line() { echo "$1: $(grep -h 'asked about before' $2 | sed 's/.*translation: /pages asked, different ones: /; s/ different ones$//'); $(grep -hE '^a64run: [0-9]+ blocks' $2 | sed 's/^a64run: //')"; }
umask 022
for n in d0 m1e; do case $n in d0) A="-d /g/fd /g/d0" ;; m1e) A="-J -K /g/m1e" ;; esac
	mkdir $S-$n $H-$n; chmod 1733 $H-$n; F="-A $S-$n -H $H-$n"
	timeout -s KILL 100 /x/a64run -N -c -s $A > /o/x-$n 2> /o/x-${n}e; a=$?
	timeout -s KILL 100 /e/a64run -N -c -s $A > /o/e-$n 2> /o/e-${n}e; b=$?
	timeout -s KILL 100 /e/a64run -N -c -s $F $A > /o/h-$n 2> /o/h-${n}e; c=$?
	timeout -s KILL 100 /e/a64run -N -c $F -F > /o/k-$n 2>&1 || bad "$n: keeper rc $?"
	timeout -s KILL 100 /e/a64run -N -c -s $F $A > /o/f-$n 2> /o/f-${n}e; d=$?
	[ "$a $b $c $d" = "$a $a $a $a" ] || bad "$n: rc $a $b $c $d"
	for k in e h f; do diff <(norm /o/x-$n) <(norm /o/$k-$n) > /dev/null || bad "$n: other output: $k"; done
	line "$n ref" /o/x-${n}e; line "$n ours, no folder" /o/e-${n}e; line "$n ours, leaves hints" /o/h-${n}e; line "$n ours, from files" /o/f-${n}e; grep -h 'files used' /o/f-${n}e
	for k in 1 2 3 4 5; do echo "$n private KiB, rc: ref $($P peak /o/mem /x/a64run -N $A), ours $($P peak /o/mem /e/a64run -N $A), from files $($P peak /o/mem /e/a64run -N $F $A)"; done
done
# translation time in us of m1e, sorted; the builds take turns, and the first one changes. ours+: with a folder, so that places are noted
us() { grep -h 'instructions translated into' /o/time | grep -oE 'in [0-9]+ us' | cut -d' ' -f2; }
mkdir /o/empty /o/emptyh; chmod 1733 /o/emptyh; : > /o/us.x; : > /o/us.e; : > /o/us.p
one() { case $1 in x) /x/a64run -N -s -J -K /g/m1e ;; e) /e/a64run -N -s -J -K /g/m1e ;; p) /e/a64run -N -s -A /o/empty -H /o/emptyh -J -K /g/m1e ;; esac > /dev/null 2> /o/time || bad "time $1"; us >> /o/us.$1; }
for k in 1 2 3; do for w in x e p e p x p x e; do one $w; done; done
for w in x e p; do echo "translation us $w: $(sort -n /o/us.$w | tr '\n' ' ')"; done
# the fork test: 100 children beside 4 busy threads
printf '#! /g/p3\tscript one  two \nnothing\n' > /o/s.sh; chmod 755 /o/s.sh; cp /g/p3 /o/plain; chmod 644 /o/plain
for k in 1 2 3; do for w in x e; do t=$(date +%s%N); timeout -s KILL 300 /$w/a64run -N /g/p3 all /g/p3 /usr/bin/true /usr/bin/env /o/s.sh /o/plain > /o/p3.$w 2> /o/p3e.$w; c=$?; [ $c = 0 ] && grep -q 'P3 PASS' /o/p3.$w || bad "p3 $w: rc $c"
	echo "p3 $w: $((($(date +%s%N) - t) / 1000000)) ms, rc $c"; done; done
echo "peak $(cat /sys/fs/cgroup/memory.peak)"
[ $r = 0 ] && echo "PAGES PASS" || echo "PAGES FAIL"
exit $r
