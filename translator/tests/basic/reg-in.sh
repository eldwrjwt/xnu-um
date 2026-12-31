# Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
# Part reg: the shared region of arm64 (-R, the stand-in of host_linux.c), a small code cache, the kernel's three functions, stopped threads, signal masks.
python3 -I /t/mark64e.py || exit 1	# an arm64e program that asks for a dynamic linker; /d/reg takes that place, nothing else is loaded
r=0
run() { local n=$1 want=$2 fake=$3 text=$4; shift 4; env ${fake:+A64SR_FAKE=$fake} timeout -s KILL 60 /e/a64run -c "$@" > "/o/$n.txt" 2> "/o/$n.err"; local c=$?
	cat "/o/$n.txt"; echo "$n rc $c (expected $want)"; [ $c = "$want" ] && ! grep -q BAD "/o/$n.txt" && grep -q "$text" "/o/$n.txt" "/o/$n.err" || { r=1; tail -n 8 "/o/$n.err"; }; }
for t in run second leave; do run $t 0 1 'REG PASS' -R -d /d/reg /d/d0 $t; done
# by hand the size is found out: 6 GiB, and 8 GiB as with um_os27=1
for t in run leave; do run six$t 0 1 'region has 0x180000000 bytes' -R -d /d/reg /d/d0 $t; run big$t 0 27 'region has 0x200000000 bytes' -R -d /d/reg /d/d0 $t; done
run mainend 7 1 'REG PASS' -R -d /d/reg /d/d0 mainend
run over 126 1 'something else there' -R -d /d/reg /d/d0 over
run signs 126 signs 'region are signed, but' -R -d /d/reg /d/d0 run
run signsk 126 signs 'region are signed, but' -R -K -d /d/reg /d/d0 run
run plaink 0 1 'REG PASS' -R -K -d /d/reg /d/d0 run
# arm64e: plain region with signing off, signed region with -K, nothing else
run e 0 1 'REG PASS' -R -d /d/reg /o/pe run
run esecond 0 1 'REG PASS' -R -d /d/reg /o/pe second
run eleave 0 1 'REG PASS' -R -d /d/reg /o/pe leave
run ek 126 1 'region are plain, but' -R -K -d /d/reg /o/pe run
run esigns 126 signs 'region are signed, but' -R -d /d/reg /o/pe run
run esignsk 0 signs 'REG PASS' -R -K -d /d/reg /o/pe run
run without 0 none 'error 2,' -R -d /d/reg /d/d0 none
run nomark 126 1 'does not go with -N' -N -R -d /d/reg /d/d0 run
run jit 126 1 'does not go with -J' -J -R -d /d/reg /d/d0 run
# our test linker fd: with "region" it wants no private cache variable, without it exactly one. The stand-in's region is always filled, so with -R
# fd's line "no native shared cache" is BAD here (on XNU it is run with an empty region). bad NAME LINES...: exactly these lines are BAD.
bad() { local n=$1 want=$2; shift 2; env A64SR_FAKE=1 timeout -s KILL 60 /e/a64run "$@" > "/o/$n.txt" 2> "/o/$n.err"; local got; got=$(grep BAD "/o/$n.txt" | tr '\n' ';')
	grep -q "main came back with 42 ok" "/o/$n.txt" && [ "$got" = "$want" ] && echo "$n: as expected (${got:-nothing BAD})" || { r=1; echo "$n: WRONG, BAD lines: $got"; tail -n 4 "/o/$n.err"; }; }
bad fdregion 'no native shared cache BAD;' -R -d /d/fd /d/d0 region
run fdmessage 0 1 'MESSAGE PASS' -d /d/fd /d/d0 message
bad fdplain '' -d /d/fd /d/d0
bad fdwrongr 'stack: private shared region BAD;no native shared cache BAD;' -R -d /d/fd /d/d0
bad fdwrongp 'stack: no private shared region with -R BAD;' -d /d/fd /d/d0 region
# more code than fits: the usual code memory, made small (-S); the figures (-s) show that it was emptied, and how long the largest blocks get
for t in run one fork long heavy; do run fill$t 0 1 'FILL PASS' -S -s -R -d /d/fill /d/d0 $t; grep -h -E 'emptied|translated|block' /o/fill$t.txt /o/fill$t.err; done
run askshelper 0 1 'ASKS PASS' -S -s -R -d /d/asks /d/d0 helper; grep -h -E 'translated|largest' /o/askshelper.err
# an ordinary program that asks: stopped by name before the kernel is asked, as before
for t in gwx gjit glater gmsg; do run ord$t 126 1 'not supported yet' -R -d /d/asks /d/d0 $t; done
# the kernel's three functions behind the start string pfz=; ten times, as threads take part; at a bad address the program gets the signal
for t in 1 2 3 4 5 6 7 8 9 10; do run pfz$t 0 1 'PFZ PASS' -R -d /d/pfz /d/d0 run; done
# a program stops its own threads and reads their registers; the fault address of an access that crosses into a bad page
for t in 1 2 3 4 5; do run susp$t 0 1 'SUSP PASS' -R -d /d/susp /d/d0 run; done
run suspk 0 1 'SUSP PASS' -R -K -d /d/susp /d/d0 run
# a blocked signal that only the mask of sigsuspend or pselect lets through
for t in 1 2 3; do run sigw$t 0 1 'SIGW PASS' -R -d /d/sigw /d/d0 run; done
run sigwk 0 1 'SIGW PASS' -R -K -d /d/sigw /d/d0 run
run pfznull 139 1 'start string pfz= ok' -R -d /d/pfz /d/d0 null
grep -h -q 'emptied' /o/fillrun.txt /o/fillrun.err || { echo "fillrun: was never full"; r=1; }
grep -h "not run\|but this program runs" /o/over.err /o/signs.err /o/ek.err
echo "peak $(cat /sys/fs/cgroup/memory.peak)"; [ $r = 0 ] && echo "REGTEST PASS" || echo "REGTEST FAIL"
exit $r
