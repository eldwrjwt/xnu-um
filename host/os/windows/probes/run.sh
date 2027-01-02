#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# run.sh OUT: compile the probes with clang and run them, on Windows in Git's bash. OUT gets the programs and
# report.txt. A probe reports facts and judges nothing: the exit status is 1 only if one does not compile. A probe that
# crashes or hangs is a fact too; its line says so.
set -uo pipefail
here=$(cd "$(dirname "$0")" && pwd)
out=${1:?usage: run.sh OUT}
mkdir -p "$out" || exit 2
report=$out/report.txt
: > "$report"
bad=0
say() { echo "$*" | tee -a "$report"; }

say "# $(clang --version | head -n 1)"
for p in layout segbase memory fault whp frame pages; do
	say ""
	say "## $p"
	more=()
	[ $p != pages ] || more=(-DOS_HERE= "-I$here/.." "-I$here/../.." "$here/../memory.c" "$here/../system.c")
	if ! clang -std=gnu11 -O2 -Wall -Wextra -o "$out/p_$p.exe" "$here/p_$p.c" ${more[@]+"${more[@]}"} \
		-lsynchronization > "$out/$p.log" 2>&1; then
		say "does not compile"
		head -n 25 "$out/$p.log" | tee -a "$report"
		bad=1
		continue
	fi
	cat "$out/$p.log"
	timeout -k 5 120 "$out/p_$p.exe" 2>&1 | tr -d '\r' | tee -a "$report"
	r=${PIPESTATUS[0]}
	[ "$r" = 0 ] || say "ended with status $r"
done
exit $bad
