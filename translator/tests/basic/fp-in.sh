# Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
# Part fp: exact registers at a fault inside a block (pf), registers a floating-point instruction has nothing to do with (frt), a register's old value after a change in place (oldval).
r=0
for p in pf frt oldval; do
	timeout -s KILL 300 /e/a64run -N /d/$p > /o/$p.txt 2> /o/$p.err; c=$?
	w=$(tail -n 1 /o/$p.txt); echo "$p rc $c: $w"
	case $c-$w in 0-*' PASS') ;; *) r=1; head -n 30 /o/$p.txt; tail -n 8 /o/$p.err ;; esac
done
echo "peak $(cat /sys/fs/cgroup/memory.peak)"; [ $r = 0 ] && echo "FPTEST PASS" || echo "FPTEST FAIL"
exit $r
