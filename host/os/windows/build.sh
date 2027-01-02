#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# build.sh OUT: on Windows, in Git's bash, with the gcc of mingw-w64 (UCRT): compile the host program and the tests, run
# the tests, then the host program with a small kernel. OUT gets the objects, the programs and report.txt. Exit status
# 0: all compiled without a warning, a forgotten calling convention is found, the kernel window was free at every start,
# test-os and test-mem passed, and so did the small kernel.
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
# the host program; what else the one for Linux has is in os/windows/none.c or has no user here yet
hostsrc="main.c mem/mem.c arch/x86_64/arch.c arch/x86_64/irq.S cpu/cpu.c cpu/hstack.c core/abort.c \
	core/bootext.c core/dev.c core/exitrep.c core/opsize.c core/runtime.c core/stubs.c loader/apply.c \
	loader/fixups.c loader/kc.c loader/kext.c loader/load.c loader/macho_parse.c loader/pac.c loader/plist.c \
	os/windows/arch.c os/windows/context.c os/windows/crash.c os/windows/entry.S os/windows/errno.c \
	os/windows/memory.c os/windows/none.c os/windows/system.c"
say "## compile"
for f in $hostsrc os/windows/{test_mem,test_window,test_cost,test_calls}.c tests/test_os.c; do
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

# The host program, and a small kernel of our own in it: tests/kernel-smoke, built here with LLVM, for a host whose gs
# belongs to the system. The link editor makes no kernel images, so it is a library, which the loader takes as well.
say "## xnu-um"
if gcc -static $low -o "$out/xnu-um.exe" $(for f in $hostsrc; do echo "$out/$(echo "$f" | tr / _).o"; done) \
	-lsynchronization -lpthread > "$out/link.log" 2>&1; then
	say "ok   links"
else
	say "FAIL does not link"
	head -n 40 "$out/link.log" | tee -a "$report"
	exit 1
fi
say "## kernel-smoke"
PATH=$PATH:/c/Program\ Files/LLVM/bin
say "# $(clang --version | head -n 1)"
k=$host/../tests/kernel-smoke
kflags=(-target x86_64-apple-macos26.0 -O2 -ffreestanding -fno-builtin -nostdlib -fno-stack-protector -fno-stack-check
	-fno-common -mkernel -DSMOKE_NO_IMPORTS -DUM_GS_IS_TAKEN -I../include -Wall -Werror)
kobj=()
for f in kernel.c arch_x86_64.c switch_x86_64.S cxx.cpp libkern_fake.cpp; do
	lang=()
	[[ $f = *.cpp ]] && lang=(-std=c++20 -fapple-kext -fno-exceptions -fno-rtti -nostdinc++)
	clang "${kflags[@]}" "${lang[@]}" -c "$k/$f" -o "$out/smoke-$f.o" > "$out/smoke.log" 2>&1 || {
		say "FAIL $f"
		head -n 20 "$out/smoke.log" | tee -a "$report"
		exit 1
	}
	kobj+=("$out/smoke-$f.o")
done
if ! ld64.lld -arch x86_64 -platform_version macos 26.0 26.0 -dylib -install_name /smoke -o "$out/smoke.kernel" \
	"${kobj[@]}" > "$out/link.log" 2>&1; then
	say "FAIL does not link"
	head -n 20 "$out/link.log" | tee -a "$report"
	exit 1
fi
smoke() {       # NAME STATUS LINE CPUS BOOT-ARGS: it must end with this status and have said LINE
	local r
	say "## kernel-smoke $1"
	(cd "$out" && timeout -k 5 60 ./xnu-um.exe --kernel smoke.kernel --cpus "$4" --mem 512M --boot-args "$5" -v) \
		2>&1 | tr -d '\r\000' > "$out/smoke.log"
	r=${PIPESTATUS[0]}
	head -n 120 "$out/smoke.log" | tee -a "$report"
	if [ "$r" = "$2" ] && grep -q "$3" "$out/smoke.log"; then
		say "ok   status $r"
	else
		say "FAIL status $r, expected $2 and \"$3\""
		bad=1
	fi
}
export XNU_UM_SHARE_KERNEL=0        # the kernel is copied into guest RAM, not shown there from its file
smoke "one CPU" 0 "kernel-smoke: PASS" 1 smoke=1
smoke "three CPUs" 0 "kernel-smoke: PASS" 3 smoke=1
for i in 1 2 3 4 5 6 7 8; do smoke "again $i" 0 "kernel-smoke: PASS" 3 smoke=1 > /dev/null; done
# these end in the crash report
smoke "kfault refused" 139 "kfault returned nonzero" 2 "smoke=1 smoke_kfault_fatal=1"
smoke "ktrap refused" 132 "ktrap returned nonzero" 2 "smoke=1 smoke_ktrap_fatal=1"
smoke "trap in ktrap" 132 "fatal signal 4" 2 "smoke=1 smoke_ktrap_nested=1"
say "## not expected to work yet: the kernel from its file"
(cd "$out" && XNU_UM_SHARE_KERNEL=1 timeout -k 5 60 ./xnu-um.exe --kernel smoke.kernel --cpus 1 --mem 512M) 2>&1 |
	tr -d '\r\000' | head -n 40 | tee -a "$report"
say "## all: $([ $bad = 0 ] && echo passed || echo FAILED)"
exit $bad
