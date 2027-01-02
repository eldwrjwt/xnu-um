# Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
# Inside the container of run.sh: loops in all forms in turn, ROUNDS times, on one processor; then the instruction tests' whole run time in the two forms.
mkdir -p /o/time; cd /o/time; r=0
grep -m1 'model name' /proc/cpuinfo; grep -H . /sys/kernel/mm/transparent_hugepage/enabled
for i in $(seq "${ROUNDS:-9}"); do
	/o/prog/loops-native > native.$i || r=1
	/o/today/host direct /o/prog/loops -s > today.$i 2> today.$i.err || r=1
	/o/pages/host table /o/prog/loops -s > table.$i 2> table.$i.err || r=1
	/o/pages/host direct /o/prog/loops -s > pdirect.$i 2> pdirect.$i.err || r=1
	for p in insn frt; do for m in "today direct" "pages table"; do set -- $m
		s=$(date +%s%N); /o/$1/host $2 /o/prog/$p > /dev/null 2>&1 || r=1; echo "$p $2 $(($(date +%s%N) - s))" >> whole.$i; done; done
done
python3 -I /m/pages/sum.py /o/time || r=1
[ $r = 0 ] && echo "PAGESTIME PASS" || echo "PAGESTIME FAIL"; exit $r
