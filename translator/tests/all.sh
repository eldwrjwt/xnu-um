#!/bin/bash
# Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
# all.sh BUILD OUT: every part of run.sh, one after the other. One line with the rc for each; goes on after a failure; rc 1 if one failed. A part that is left out says so (rc 3).
# PARTS="unmap big ..." for some of them only (dropx = drop with x).
set -uo pipefail
M=$(cd "$(dirname "$0")" && pwd)
[ $# = 2 ] || { echo "usage: all.sh BUILD OUT"; exit 2; }
O=$(realpath -m "$2"); mkdir -p "$O" || exit 2
all=0 n=0 out=0
for p in ${PARTS:-dyn jit reg exec maps pq moves push fp unit map big lazy exechint later unmap own grow sums drop fmt refuse load leave mem sumsx dropx fmtx refusex loadx leavex memx help byexec pages}; do
	x=; case $p in sumsx|dropx|fmtx|refusex|loadx|leavex|memx) x=x ;; esac
	bash "$M/run.sh" "${p%$x}" "$1" "$O" $x > "$O/$p.txt" 2>&1; r=$?
	echo "$(date -u +%T) $p rc $r $(grep -h '^peak\|SKIPPED' "$O/$p.txt" | tail -n 1)"
	case $r in 0) n=$((n + 1)) ;; 3) out=$((out + 1)) ;; *) all=1 ;; esac
done
echo "$n passed, $out left out, $([ $all = 0 ] && echo 'ALL PASS' || echo 'FAIL')"; exit $all
