#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause-Patent
# N runs per configuration of skas_test; prints min / median per BENCH line (machine may be loaded).
B=${B:-./build/x86_64}; N=${N:-5}
echo "loadavg before: $(cat /proc/loadavg)"
for cfg in "precise mailbox 0" "heuristic mailbox 0" "precise ptrace 0" "precise mailbox 50000"; do
  echo "== $cfg"
  for i in $(seq $N); do timeout 300 $B/skas_test $cfg | grep '^BENCH'; done | python3 -c '
import sys, re, statistics
d = {}
for l in sys.stdin:
    m = re.match(r"BENCH (.*?)\s+([0-9.]+) us/", l)
    if m: d.setdefault(m.group(1).strip(), []).append(float(m.group(2)))
for k, v in d.items():
    print("%-34s min %8.2f  median %8.2f us  (n=%d)" % (k, min(v), statistics.median(v), len(v)))'
done
echo "loadavg after: $(cat /proc/loadavg)"
