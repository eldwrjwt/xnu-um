# Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
# Part pq: page queries (pq.c) and mincore (adv.c), with and without -t.
r=0
t() { local n=$1 p=$2 l=$3 e=$4; shift 4
	A64SR_FAKE=1 A64SR_GUARD=1 timeout -s KILL 60 /e/a64run "$@" -R -d "/d/$p" /d/d0 > "/o/$n.txt" 2> "/o/$n.err"; local c=$?
	cat "/o/$n.txt"; echo "$n rc $c"
	[ $c = 0 ] && grep -q "^$e PASS\$" "/o/$n.txt" && ! grep -q BAD "/o/$n.txt" && [ "$(grep -c ' ok$' "/o/$n.txt")" = "$l" ] || { r=1; echo "$n: WRONG"; tail -n 8 "/o/$n.err"; }; }
t pq1 pq 13 PQ
t pqt pq 13 PQ -t
cmp /o/pq1.txt /o/pqt.txt || r=1
t adv adv 22 ADV
echo "peak $(cat /sys/fs/cgroup/memory.peak)"; [ $r = 0 ] && echo "PQTEST PASS" || echo "PQTEST FAIL"
exit $r
