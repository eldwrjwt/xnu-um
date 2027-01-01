#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause-Patent
# manythreads.sh PROGRAM [SECONDS 4]: the cases that showed threads of one process waiting for each other in the kernel.
# Boot once for each number of CPUs shown to macOS (XNU_UM_ALLOW_CPUS=4, 14, 32), one of them twice, all on the same
# host CPUs, with tests/bench/cpuuse.py CONTAINER LOG beside it, then: python3 -I tests/bench/scaling.py LOG LOG ...
P=${1:?program}; S=${2:-4}
for c in "draw 1 128" "draw 2 128" "prot 1 40" "map 1 40" "fault 1 40"; do
	"$P" $c "$S"
done
