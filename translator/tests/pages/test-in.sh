# Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
# Inside the container of run.sh: the same programs with and without the table; the answers must be the same, and insn's those of ref/insn.txt.
mkdir -p /o/test; cd /o/test; r=0
one() { local n=$1 h=$2 m=$3 p=$4 c; timeout -s KILL 300 /o/$h/host "$m" /o/prog/$p -s > "$n.txt" 2> "$n.err"; c=$?; echo "$n rc $c: $(tail -n 1 "$n.txt") $(tail -n 1 "$n.err")"; [ $c = 0 ] || r=1; }
for p in check insn frt oldval; do
	one $p-today today direct $p; one $p-pdirect pages direct $p; one $p-table pages table $p; one $p-tableck pagesck table $p; one $p-same same direct $p
	for k in pdirect table tableck same; do cmp <(grep -v '^mode: ' $p-today.txt) <(grep -v '^mode: ' $p-$k.txt) || { r=1; echo "$p: $k answers differently"; }; done
done
grep -h ' BAD' ./*.txt | sort | uniq -c
grep -q '^mode: table' check-table.txt && grep -q '^CHECK PASS' check-table.txt && grep -q '^FRT PASS' frt-table.txt && grep -q '^OLDVAL PASS' oldval-table.txt && grep -q '^SELFCHECK PASS' insn-table.txt || r=1
want=$(grep -cE ' [0-9a-f]{16}$' /m/ref/insn.txt) got=$(grep -Fxf /m/ref/insn.txt insn-table.txt | grep -cE ' [0-9a-f]{16}$')
echo "insn lines as in the reference: $got of $want"; [ "$got" = "$want" ] || r=1
[ $r = 0 ] && echo "PAGESTEST PASS" || echo "PAGESTEST FAIL"; exit $r
