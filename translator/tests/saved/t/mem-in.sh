# Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
# Part mem: what the private memory is made of (memlog.c), d0 and m1e, without files, with an empty folder, and from files. Our own programs only.
r=0 P="python3 -I /t/fmt3.py"
bad() { r=1; echo "BAD $*"; }
norm() { grep -v '^a64run: ' "$1" | sed -E 's/0x[0-9a-f]{6,}/ADDR/g; s/\b(pid|tid) [0-9]+/\1 N/g'; }
umask 022
gcc -O2 -Wall -Wextra -fPIC -shared -fno-builtin -o /o/memlog.so /t/memlog.c -ldl || { echo "MEM FAIL build"; exit 1; }
log() { local n=$1; shift; timeout -s KILL 200 env LD_PRELOAD=/o/memlog.so MEMLOG=/o/$n.log /e/a64run ${M:-} -N "$@" > /o/$n.out 2> /o/$n.err; c=$?; [ -s /o/$n.log ] || bad "$n: no log"; }
for n in d0 m1e; do case $n in d0) A="-d /g/fd /g/d0" ;; m1e) A="-J -K /g/m1e" ;; esac
	S=/o/sys-$n H=/o/hints-$n; mkdir $S $H; chmod 1733 $H; F="-A $S -H $H"
	timeout -s KILL 100 /e/a64run ${M:-} -N $A > /o/plain-$n 2> /o/plain-${n}e; a=$?
	timeout -s KILL 100 /e/a64run ${M:-} -N $F $A > /dev/null 2>&1; timeout -s KILL 100 /e/a64run ${M:-} -N $F -F > /o/keep-$n 2>&1 || bad "$n: keeper"
	for k in 1 2 3; do
		log $n-without$k $A; [ $c = $a ] || bad "$n without: rc $c, not $a"
		log $n-files$k $F $A; [ $c = $a ] || bad "$n from files: rc $c, not $a"
		for w in without files; do diff <(norm /o/plain-$n) <(norm /o/$n-$w$k.out) > /dev/null || bad "$n $w: other output"; done
		echo "== $n, round $k"; python3 -I /t/memlog.py /e/a64run without /o/$n-without$k.log files /o/$n-files$k.log || bad "$n: table"
	done
	python3 -I /t/parts3.py $S/*.a64
	for k in 1 2 3 4 5; do echo "$n as measured before, KiB, rc: without $($P peak /o/mem /e/a64run ${M:-} -N $A), from files $($P peak /o/mem /e/a64run ${M:-} -N $F $A)"; done
done
echo "peak $(cat /sys/fs/cgroup/memory.peak)"
[ $r = 0 ] && echo "MEM PASS" || echo "MEM FAIL"
exit $r
