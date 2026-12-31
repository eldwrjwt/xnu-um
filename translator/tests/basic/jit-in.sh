# Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
# Part jit: programs that make their own code (-G), a small code cache that fills up, and what stays refused.
TC=/opt/unixnu-linux/CommandLineTools/usr/bin
/opt/unixnu-linux/llvm/bin/clang -target arm64-apple-macos26.0 -O2 -ffreestanding -fno-builtin -fno-stack-protector -Wall -Wextra -Werror -fno-pic -static -c /g/jit.c -o /tmp/jit.o &&
	"$TC/ld" -arch arm64 -platform_version macos 26.0 26.0 -static -e _start -adhoc_codesign -o /o/jit /tmp/jit.o || exit 1
python3 -I /t/signhard.py /o/jit /o/jith || exit 1
r=0
run() { local n=$1 want=$2; shift 2; timeout -s KILL 200 /e/a64run -N "$@" > "/o/$n.txt" 2> "/o/$n.err"; local c=$?; echo "$n rc $c (expected $want)"; [ $c = "$want" ] || { r=1; tail -n 5 "/o/$n.txt" "/o/$n.err"; }; }
run all 0 -G -s /o/jit all
run fill 0 -G -S -s /o/jit fill
run fill2 0 -G -S -s /o/jit fill
run signals 0 -G -S -s /o/jit signals
run restart 0 -G -s /o/jit restart
run off 126 /o/jit all
for n in plain anon protect inherit; do run $n 126 -G /o/jit $n; tail -n 1 /o/$n.err; done
run hard 126 -G /o/jith all
run hardexec 126 -G /o/jit exec /o/jith
cat /o/hardexec.txt
for n in hard hardexec; do cat /o/$n.err; grep -q 'is hardened' /o/$n.err && grep -q 'writable and executable at once' /o/$n.err || { r=1; echo "$n: other reason"; }; done
grep -q 'before exec ok' /o/hardexec.txt || r=1
cat /o/all.txt /o/fill.txt /o/signals.txt /o/restart.txt; grep emptied /o/signals.err || { r=1; echo 'signals: the cache was never full'; }; cat /o/all.err /o/fill.err /o/fill2.err | tail -n 8
grep -q 'emptied [1-9]' /o/fill.err || { r=1; echo "the cache was never full"; }
grep -q ' BAD' /o/all.txt /o/fill.txt /o/fill2.txt /o/signals.txt /o/restart.txt && r=1
echo "peak $(cat /sys/fs/cgroup/memory.peak)"; [ $r = 0 ] && echo "JITTEST PASS" || echo "JITTEST FAIL"
exit $r
