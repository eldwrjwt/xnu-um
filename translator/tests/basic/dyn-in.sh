# Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
# Part dyn: programs with our own dynamic linker (fd.c), refusals by name, instructions against the reference (ref/insn.txt), signatures; then p3-in.sh.
r=0
run() { local n=$1 want=$2; shift 2; timeout -s KILL 240 /e/a64run -N "$@" > "/o/$n.txt" 2> "/o/$n.err"; local c=$?; [ $c = "$want" ] || r=1; echo "$n rc $c (expected $want)"; }
run d0 0 -c -d /d/fd /d/d0
run unsigned 126 -d /d/fd /d/d0 unsigned /d/fd.o
run rwx 126 -d /d/fd /d/d0 rwx
run codewrite 126 -d /d/fd /d/d0 codewrite
run message 0 -c -d /d/fd /d/d0 message
run oldmessage 126 -d /d/fd /d/d0 oldmessage
run unknownmessage 126 -d /d/fd /d/d0 unknownmessage
run codemessage 126 -d /d/fd /d/d0 codemessage
run wxmessage 126 -d /d/fd /d/d0 wxmessage
run entrymessage 126 -d /d/fd /d/d0 entrymessage
cp /d/d0 /o/own && chmod u+w /o/own
run writeopen 126 -d /d/fd /d/d0 writeopen /o/own
run writeshared 126 -d /d/fd /d/d0 writeshared /o/own
run writefirst 126 -d /d/fd /d/d0 writefirst /o/own
run writemapped 126 -d /d/fd /d/d0 writemapped /o/own
run writecut 126 -d /d/fd /d/d0 writecut /o/own
why() { grep -q "a64run: .*$2" "/o/$1.err" && ! grep -q 'a64run stopped BAD' "/o/$1.txt" "/o/$1.err" || { r=1; echo "$1: not the expected reason"; }; }
why unsigned 'no signature was registered for this file'
why rwx 'writable and executable at once'
why codewrite 'writable and executable at once'
run m1e 0 -c -J -K /d/m1e
# Signing off, the default: exactly the two checks of real signing fail, as for plain arm64 below.
run m1eoff 1 -c -J /d/m1e
grep ' BAD' /o/m1eoff.txt | grep -v '^SELFCHECK\|^M1' > /o/m1eoff.bad
printf '%s\n' 'bad pointer signature refused BAD' 'pac really signs BAD' | cmp -s - /o/m1eoff.bad || { r=1; echo "m1eoff: not exactly the two expected lines"; }
if true; then	# every form of the instructions, twice each: pacga is fixed without -K and random with it
	for n in 1 2; do run pacoff$n 0 /d/pac off; run pacon$n 0 -K /d/pac on; done
	cat /o/pacoff1.txt /o/pacon1.txt
	cmp /o/pacoff1.txt /o/pacoff2.txt || r=1
	! cmp -s /o/pacon1.txt /o/pacon2.txt || { r=1; echo "pacga with -K is the same in two processes"; }
fi
why unknownmessage 'Mach message 4829'
why oldmessage 'Mach message 4800 (trap 31'
why codemessage 'executable that was not mapped as code'
why wxmessage 'writable and executable at once'
why entrymessage 'memory entry over its code'
why writeopen 'opened this file for writing'
why writeshared 'mapped shared with the right to write'
why writefirst 'has this file open for writing'
why writemapped 'mapped this file shared'
why writecut 'opened this file and cut it to nothing'
grep -h 'searches for writable' /o/d0.err /o/m1e.err || r=1
for n in writeopen writeshared writefirst writemapped writecut; do grep -q '^write: files open, signature registered ok' /o/$n.txt || r=1; done
cmp /d/d0 /o/own || r=1
grep -h 'pages the kernel was asked about' /o/d0.err /o/message.err
[ "$(grep -h 'pages the kernel was asked about' /o/d0.err /o/message.err | grep -c ': [1-9]')" = 2 ] || r=1
grep -q 'MESSAGE PASS' /o/message.txt || r=1
# Plain arm64: the pointer keys are off, so exactly the two checks of real signing must fail (and with them the summary lines).
run m1 1 -c -J /d/m1
grep ' BAD' /o/m1.txt | grep -v '^SELFCHECK\|^M1' > /o/m1.bad
printf '%s\n' 'bad pointer signature refused BAD' 'pac really signs BAD' | cmp -s - /o/m1.bad || { r=1; echo "m1: not exactly the two expected lines"; }
run jit 126 /d/m1e
why jit 'writable and executable at once'
if true; then	# the signature comparison as a plain function; the size and hash come from Python's own reading
	clang-19 -O1 -Wall -Wextra -o /o/sigtest /t/sigtest.c && /o/sigtest $(python3 -I /t/sigargs.py /d/m1e) || r=1
fi
grep -hE ' BAD|PASS|FAIL|hello|^message|^the (second|new)' /o/d0.txt /o/message.txt; for n in unsigned rwx codewrite jit oldmessage unknownmessage codemessage wxmessage entrymessage writeopen writeshared writefirst writemapped writecut; do tail -n 1 "/o/$n.err"; done
grep -hE ' BAD|M1 |PASS|FAIL|hello' /o/m1e.txt /o/m1.txt
echo "m1e lines as in the reference: $(grep -Fxf /ref/insn.txt /o/m1e.txt | grep -cE ' [0-9a-f]{16}$') of $(grep -cE ' [0-9a-f]{16}$' /ref/insn.txt)"
if [ -f /d/p3 ]; then . /b/p3-in.sh; fi
[ "$(grep -Fxf /ref/insn.txt /o/m1e.txt | grep -cE ' [0-9a-f]{16}$')" = "$(grep -cE ' [0-9a-f]{16}$' /ref/insn.txt)" ] || { r=1; echo "m1e: not all lines of the reference"; }
echo "peak $(cat /sys/fs/cgroup/memory.peak)"; [ $r = 0 ] && echo "DYNTEST PASS" || echo "DYNTEST FAIL"
exit $r
