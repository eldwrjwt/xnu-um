# Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
# Part moves: mach_vm_reallocate (moves2.c). The kernel's part is the stand-in's: this shows a64run's bookkeeping, not XNU.
r=0
run() { local n=$1 want=$2 how=$3 text=$4; shift 4; env A64SR_FAKE=1 ${how:+A64_REALLOCATE=$how} timeout -s KILL 60 /e/a64run -c "$@" > "/o/$n.txt" 2> "/o/$n.err"; local c=$?
	cat "/o/$n.txt"; echo "$n rc $c (expected $want)"; [ $c = "$want" ] && ! grep -q BAD "/o/$n.txt" && grep -q "$text" "/o/$n.txt" "/o/$n.err" || { r=1; tail -n 8 "/o/$n.err"; }; }
run grow 0 '' 'MOVES PASS' -R -d /d/moves /d/d0 grow
run given 0 '' 'MOVES PASS' -R -d /d/moves /d/d0 given
run move 0 move 'MOVES PASS' -R -d /d/moves /d/d0 move
run refuse 0 refuse 'MOVES PASS' -R -d /d/moves /d/d0 refuse
run lost 0 refuse 'MOVES PASS' -R -d /d/moves /d/d0 lost
run odd 126 '' 'not whole 16 KiB pages' -R -d /d/moves /d/d0 odd
run code 126 '' 'moves its code' -R -d /d/moves /d/d0 code
echo "peak $(cat /sys/fs/cgroup/memory.peak)"; [ $r = 0 ] && echo "MOVESTEST PASS" || echo "MOVESTEST FAIL"
exit $r
