#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# build.sh OUT: on Windows, in Git's bash, with the gcc of mingw-w64 (UCRT): compile what there is of the host
# program, link the tests and run them. OUT gets the objects, the programs and report.txt. Exit status 0: all compiled
# without a warning, a forgotten calling convention is found, the kernel window was free at every start, and test-os and
# test-mem passed.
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
       '-DUM_HCALL=__attribute__((sysv_abi))' -I../include -I. -Icore -Icpu -Iloader -Iuser/fast -Iuser/skas -Iarch -Ios -Ios/windows)
say "# $(gcc --version | head -n 1)"
say "## compile"
for f in loader/{apply,fixups,pac,plist,load,macho_parse,kext,kc}.c mem/mem.c arch/x86_64/arch.c \
	os/windows/{errno,memory,system,context,none,test_mem,test_window,test_cost,test_calls}.c tests/test_os.c; do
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

# Windows puts stacks and heaps of a program with "high entropy" anywhere in the first TiB or so, also into the kernel
# window, which has to lie where the kernel was linked. Without it they lie below the window.
low=-Wl,--disable-high-entropy-va

run() {         # NAME OBJECT...: link and run it
	local name=$1 r; shift
	say "## $name"
	if ! gcc -static $low -o "$out/$name.exe" "$@" -lsynchronization -lpthread > "$out/link.log" 2>&1; then
		say "does not link"
		head -n 25 "$out/link.log" | tee -a "$report"
		bad=1
		return
	fi
	(cd "$out" && timeout -k 5 120 "./$name.exe") 2>&1 | tr -d '\r' | tee -a "$report"
	r=${PIPESTATUS[0]}
	[ "$r" = 0 ] || { say "ended with status $r"; bad=1; }
}
window() {      # NAME FLAG STARTS: how often the kernel window is taken when the program starts
	local i taken=0
	gcc -static $2 -o "$out/$1.exe" "$out"/os_windows_{test_window,memory,system,errno}.c.o -lsynchronization \
		-lpthread > "$out/link.log" 2>&1 || {
		say "$1 does not link"
		head -n 25 "$out/link.log" | tee -a "$report"
		return 1
	}
	: > "$out/$1.log"
	for ((i = 0; i < $3; i++)); do
		"$out/$1.exe" >> "$out/$1.log" 2>&1 || taken=$((taken + 1))
	done
	say "$1: taken at $taken of $3 starts"
	tr -d '\r' < "$out/$1.log" | head -n 8 | tee -a "$report"
	[ $taken = 0 ]
}
say "## kernel window"
window window-high "" 100       # for comparison
window window-low $low 200 || bad=1

run test-os "$out"/tests_test_os.c.o "$out"/os_windows_{memory,system,context}.c.o
run test-mem "$out"/os_windows_{test_mem,memory,system,none,errno}.c.o "$out"/mem_mem.c.o
# what it costs; no limit is checked, only that no call fails
run test-calls "$out"/os_windows_{test_calls,memory,system,errno}.c.o
run test-cost "$out"/os_windows_{test_cost,memory,system,none,errno}.c.o "$out"/mem_mem.c.o
exit $bad
