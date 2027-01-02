#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# build.sh OUT: on Windows, in Git's bash, with the gcc of mingw-w64 (UCRT): compile what there is of the host
# program, link test-os and test-mem and run them. OUT gets the objects, the programs and report.txt. Exit status 0:
# all compiled without a warning, a forgotten calling convention is found, and both passed.
set -uo pipefail
host=$(cd "$(dirname "$0")/../.." && pwd)
mkdir -p "${1:?usage: build.sh OUT}" || exit 2
out=$(cd "$1" && pwd)
report=$out/report.txt
: > "$report"
bad=0
say() { echo "$*" | tee -a "$report"; }

cd "$host" || exit 2
flags=(-std=gnu11 -O2 -g -Wall -Wextra -fno-strict-aliasing -D_WIN32_WINNT=0x0A00 -DOS_HERE=
       -I../include -I. -Icore -Icpu -Iloader -Iuser/fast -Iuser/skas -Iarch -Ios -Ios/windows)
say "# $(gcc --version | head -n 1)"
say "## compile"
for f in loader/{apply,fixups,pac,plist,load,macho_parse,kext,kc}.c mem/mem.c \
	os/windows/{errno,memory,system,none,test_mem}.c tests/test_os.c; do
	o=$out/$(echo "$f" | tr / _).o
	# a warning counts as a failure, but does not keep the tests from running
	if gcc "${flags[@]}" -c "$f" -o "$o" > "$o.log" 2>&1 && [ ! -s "$o.log" ]; then
		say "ok   $f"
	else
		say "FAIL $f"
		grep -E 'error|warning' "$o.log" | head -n 12 | tee -a "$report"
		bad=1
	fi
done

say "## calling convention"
for forgot in 0 1 2; do
	# an error in newer compilers anyway
	gcc "${flags[@]}" -Werror=incompatible-pointer-types -DFORGOT=$forgot -c os/windows/test_abi.c \
		-o "$out/abi$forgot.o" > "$out/abi$forgot.log" 2>&1
	r=$?
	if [ $forgot = 0 ] && [ $r != 0 ]; then
		say "FAIL does not compile"
		head -n 12 "$out/abi0.log" | tee -a "$report"
		bad=1
	elif [ $forgot != 0 ] && ! grep -q 'incompatible' "$out/abi$forgot.log"; then
		say "FAIL forgotten marker $forgot not found"
		bad=1
	else
		say "ok   $forgot"
	fi
done

run() {         # NAME OBJECT...: link and run it
	local name=$1 r; shift
	say "## $name"
	if ! gcc -static -o "$out/$name.exe" "$@" -lsynchronization -lpthread > "$out/link.log" 2>&1; then
		say "does not link"
		head -n 25 "$out/link.log" | tee -a "$report"
		bad=1
		return
	fi
	(cd "$out" && timeout -k 5 120 "./$name.exe") 2>&1 | tr -d '\r' | tee -a "$report"
	r=${PIPESTATUS[0]}
	[ "$r" = 0 ] || { say "ended with status $r"; bad=1; }
}
run test-os "$out"/tests_test_os.c.o "$out"/os_windows_{memory,system}.c.o
run test-mem "$out"/os_windows_{test_mem,memory,system,none,errno}.c.o "$out"/mem_mem.c.o
exit $bad
