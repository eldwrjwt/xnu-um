#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Runs skas_test over the engine's configuration matrix; prints only summary lines.
B=${1:-./build/x86_64}
for sp in "zygote pool=0" "fork pool=-1"; do
 for spin in 0 50000; do
  for f in precise heuristic; do
   for m in mailbox ptrace; do
    echo "== fault=$f mm=$m spin_ns=$spin spawn=$sp"
    timeout 300 $B/skas_test $f $m $sp $spin | grep -E '^(RESULT|FAIL)'
   done
  done
 done
done
