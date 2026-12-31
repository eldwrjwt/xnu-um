# Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
# Part exec: a64run as exec starts it for an arm64 program; the stand-in plays the kernel (host_linux.c, A64SR_FAKE=exec).
r=0
# run NAME RC FAKE TEXT PROGRAM WORDS...: the words are all the program's, its own name first
run() { local n=$1 want=$2 fake=$3 text=$4 prog=$5; shift 5
	(exec -a "$1" env -i A64SR_FAKE=$fake A64_APPLE0=security_config=0x0 ${SETID:+A64SR_SETID=1} ${BOX:+A64SR_SANDBOX=1} ${CODE:+A64SR_CODE=$CODE} ${STATS:+A64SR_STATS=1} A64_PROG=$prog A64_DYLD=${DY:-/d/reg} $'\x01YLD_X=1' timeout -s KILL 60 bash -c 'exec -a "$@"' x "$1" ${BIN:-/e/a64run} "${@:2}") > "/o/$n.txt" 2> "/o/$n.err"
	local c=$?
	cat "/o/$n.txt"; echo "$n rc $c (expected $want)"
	[ $c = "$want" ] && ! grep -q "${BADOK:-BAD}" "/o/$n.txt" && grep -q "$text" "/o/$n.txt" "/o/$n.err" || { r=1; echo "$n: WRONG"; tail -n 8 "/o/$n.err"; }; }
for t in run second leave; do run $t 0 exec 'REG PASS' /d/d0 /d/d0 $t; done
run mainend 7 exec 'REG PASS' /d/d0 /d/d0 mainend
# exec's page: the machine's facts reach the program without a question; after call 536 the kernel is asked again; in a sandbox a64run needs no answer from the kernel
run facts 0 exec 'REG PASS' /d/d0 /d/d0 facts
run again 0 exec 'REG PASS' /d/d0 /d/d0 again
for t in run second box; do BOX=1 run box$t 0 exec 'REG PASS' /d/d0 /d/d0 $t; done
BOX=1 CODE=region run boxcode 0 exec 'REG PASS' /d/d0 /d/d0 second
BOX=1 DY=/d/fd run boxempty 0 execempty 'stack: private shared region ok' /d/d0 /d/d0
# facts missing or wrong: stopped by name, never the old way
run old 126 execold 'older than this a64run' /d/d0 /d/d0 run
run short 126 execshort 'page about the start has version 1' /d/d0 /d/d0 run
run version 126 execversion 'page about the start has version 2' /d/d0 /d/d0 run
run size 126 execsize 'gives the shared region 0x180004000 bytes' /d/d0 /d/d0 run
# a kernel from before the size: 6 GiB, as always
run before 0 exec26 'REG PASS' /d/d0 /d/d0 run
run beforeleave 0 exec26 'REG PASS' /d/d0 /d/d0 leave
for t in run second leave; do run big$t 0 exec27 'REG PASS' /d/d0 /d/d0 $t; done
run signs 126 execsigns 'region are signed, but' /d/d0 /d/d0 run
# words that look like options of a64run are the program's (reg then does its default run); a64run says nothing at all
run options 0 exec 'REG PASS' /d/d0 /d/d0 -t -c
grep -q 'a64run' /o/options.err && { echo "options: a64run took them"; r=1; }
# the filled region: no private cache variable; the stand-in's region makes fd's line "no native shared cache" BAD, as in reg-in.sh
BADOK='private shared region BAD' DY=/d/fd run fdregion 1 exec 'main came back with 42 ok' /d/d0 /d/d0 region
# the empty region, not root: a private cache, the variable is there
DY=/d/fd run fdempty 0 execempty 'stack: private shared region ok' /d/d0 /d/d0
DY=/d/fd run fdmessage 0 execempty 'MESSAGE PASS' /d/d0 /d/d0 message
# a set-id program: its caller reads no more than its name; the same three ends of an ordinary program say more
export DY=/d/fd
for w in 'undefined 132' 'nomemory 139' 'rwx 126'; do
	set -- $w
	run loud$1 $2 execempty 'no page linking in the kernel ok' /d/d0 /d/d0 $1
	grep -q -E '0x[0-9a-f]{5}' /o/loud$1.err || { echo "loud$1: no address in the message"; r=1; }
	SETID=1 run quiet$1 $2 execempty 'no page linking in the kernel ok' /d/d0 /d/d0 $1
	[ $1 = rwx ] && echo 'a64run: d0: stopped' > /o/want.txt || : > /o/want.txt
	grep -v -E '^timeout: the monitored command dumped core' /o/quiet$1.err | cmp - /o/want.txt || { echo "quiet$1: says more"; r=1; }
	echo "quiet$1 says: $(cat /o/quiet$1.err)"
done
unset DY
SETID=1 run quietrun 0 exec 'REG PASS' /d/d0 /d/d0 run
[ ! -s /o/quietrun.err ] || { echo "quietrun: says something"; r=1; }
# a program that may run signed pages only: every other place refuses to become code (host_linux.c, strict_code)
for t in run second leave; do CODE=region run code$t 0 exec 'REG PASS' /d/d0 /d/d0 $t; done
CODE=region DY=/d/fd run codefd 0 execempty 'FD PASS' /d/d0 /d/d0
CODE=small run codesmall 126 exec 'region for translated code' /d/d0 /d/d0 run
# more code than the region holds; nothing outside it can become code, so it was emptied and used again
for t in run one fork long heavy; do STATS=1 CODE=16 DY=/d/fill run fill$t 0 exec 'FILL PASS' /d/d0 /d/d0 $t; grep -h -E 'emptied|largest' /o/fill$t.err; done
grep -q emptied /o/fillrun.err || { echo "fillrun: was never full"; r=1; }
CODE=region DY=/d/fill run fillbig 0 exec 'FILL PASS' /d/d0 /d/d0 run
for t in unmap protect over free rights; do BADOK='not stopped' CODE=16 DY=/d/fill run no$t 126 exec 'its translated code is there' /d/d0 /d/d0 $t; done
# it asks for memory for generated code. The kernel says no: it gets that answer. The kernel says yes: stopped by name, nothing translated
CODE=16 DY=/d/asks run asksrefused 0 exec 'ASKS PASS' /d/d0 /d/d0 refused
CODE=16 DY=/d/asks run askshelper 0 exec 'ASKS PASS' /d/d0 /d/d0 helper
for t in gwx gx glater gtrap gprot gmsg gremap; do BADOK='not stopped' CODE=grant DY=/d/asks run asks$t 126 exec 'nothing there is translated' /d/d0 /d/d0 $t; done
BADOK='not stopped' CODE=grant DY=/d/asks run asksgjit 126 exec 'that is not turned on' /d/d0 /d/d0 gjit
for t in advise inherit mbehave; do BADOK='not stopped' CODE=16 DY=/d/asks run asks$t 126 exec 'its translated code is there' /d/d0 /d/d0 $t; done
# without the region the engine can not start: a64run stops by name
CODE=none run codenone 126 exec 'no memory for translated code: the kernel refused mprotect with error 13' /d/d0 /d/d0 run
# started by hand with the same build: as before
A64SR_FAKE=1 timeout -s KILL 60 /e/a64run -c -R -d /d/reg /d/d0 run > /o/hand.txt 2>&1; c=$?
grep -q 'REG PASS' /o/hand.txt && [ $c = 0 ] && echo "hand rc 0 REG PASS" || { r=1; echo "hand: WRONG rc $c"; tail /o/hand.txt; }
# a deadly fault says what the kernel has there; with -U also which requests touched the place
grep -q -E "^a64run: .*: the kernel's rights for the 4 KiB pages from (0|0x[0-9a-f]+):( (-|[0-7])){4}$" /o/loudnomemory.err || { echo "loudnomemory: no line about the pages"; r=1; }
A64SR_FAKE=1 timeout -s KILL 60 /e/a64run -U -R -d /d/fd /d/d0 nomemory > /o/last.txt 2>&1; c=$?
grep -E '^a64run: (place: .*(requests before the end|touched the 16 KiB page)|.*rights for the 4 KiB pages)' /o/last.txt
[ $c = 139 ] && grep -q -E '^a64run: place: [0-8] of the last [1-9][0-9]* requests to free or protect touched the 16 KiB page at (0|0x[0-9a-f]+)$' /o/last.txt || { r=1; echo "last: WRONG rc $c"; tail /o/last.txt; }
# the measuring build, started by the kernel: it takes no options there, so it is linked here with its switch on
sed 's/^bool g_places = false;/bool g_places = true;/' /src/place.c > /o/place.c
grep -c '^bool g_places = true;' /o/place.c
clang-19 -std=gnu17 -O2 -g1 -fno-strict-aliasing -Wall -Wextra -I/src -c /o/place.c -o /o/place.o && clang++-19 -pthread -o /o/a64runp $(find /e/o -name '*.o' ! -path '*/our/place.o') /o/place.o || r=1
for t in run second leave facts; do
	BIN=/o/a64runp run p$t 0 exec 'REG PASS' /d/d0 /d/d0 $t
	grep -q -E '^a64run: place: on, pid [0-9]+, /d/d0, started by the kernel, program at 0x' /o/p$t.err || { echo "p$t: no first line"; r=1; }
done
BIN=/o/a64runp DY=/d/fd run pfd 0 execempty 'FD PASS' /d/d0 /d/d0
grep -h -E '^a64run: place: (FAILED|  kind|failed|pages)' /o/p*.err | cut -c1-260 | head -n 12
[ "$(sed -n -E 's/^a64run: place: FAILED (call [0-9]+ error [0-9]+) .* (kind [0-9]+ from)( 0){12}$/\1 \2/p' /o/pfd.err | tr '\n' ' ')" = 'call 294 error 22 kind 0 from call 550 error 45 kind 1 from call 26 error 1 kind 2 from ' ] && grep -q -E "^a64run: place: pages: the program's [1-9][0-9]*, a64run's" /o/pfd.err || { echo "pfd: not its three failed calls or no pages"; r=1; }
grep -q -E '^a64run: place: FAILED call 294 error 22 .* kind [0-9]+ from 0x[1-9a-f]' /o/pleave.err || { echo "pleave: no failed call with its caller"; r=1; }
echo "peak $(cat /sys/fs/cgroup/memory.peak)"; [ $r = 0 ] && echo "EXECTEST PASS" || echo "EXECTEST FAIL"
exit $r
