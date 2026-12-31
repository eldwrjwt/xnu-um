#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause-Patent
# perf idle phase (tools/bench/bench.sh), run first by the CMD job, i.e. at "root shell" time:
#   idle.sh NET T1 T2
# - polls the IOKit registry until the platform expert device reports `busy 0` (registry quiet), every 2 s;
# - NET=1: polls `ipconfig getifaddr en0` until en0 has an address;
# - at T1 and T2 seconds (0 = skip): prints "@@PERF mem K" (the host monitor samples host memory on that line),
#   then vm_stat and the process count. Exits after T2 (and, with NET=1, once en0 is up or after 180 s).
# Output lines start with @@PERF so tools/bench/monitor.py can find them between kernel printf lines.
NET=${1:-0}; T1=${2:-30}; T2=${3:-120}
s=$(date +%s); q=0; n=0; m1=0; m2=0; l=
echo "@@PERF idle start net=$NET t1=$T1 t2=$T2"
memsnap() {
	echo "@@PERF mem $1"
	/usr/bin/vm_stat | sed "s/^/@@PERF vm $1 /"
	echo "@@PERF procs $1 $(/bin/ps ax | wc -l)"
	for o in machdep.um.slide_runs machdep.um.slide_fallback machdep.um.slide_pages machdep.um.slide_inuse vm.page_free_count vm.page_wire_count vm.pages; do
		/usr/sbin/sysctl $o 2>&1 | sed "s/^/@@PERF sysctl $1 /"
	done
}
while :; do
	t=$(( $(date +%s) - s ))
	if [ $q = 0 ]; then
		l=$(/usr/sbin/ioreg -d1 -w0 2>/dev/null | grep IOPlatformExpertDevice)
		case "$l" in *"busy 0 "*) echo "@@PERF mark quiet t=$t $l"; q=1 ;; esac
	fi
	if [ "$NET" = 1 ] && [ $n = 0 ]; then
		a=$(/usr/sbin/ipconfig getifaddr en0 2>/dev/null)
		[ -n "$a" ] && { echo "@@PERF mark en0 t=$t $a"; n=1; }
	fi
	if [ "$T1" -gt 0 ] && [ $m1 = 0 ] && [ $t -ge "$T1" ]; then memsnap 1; m1=1; fi
	if [ "$T2" -gt 0 ] && [ $m2 = 0 ] && [ $t -ge "$T2" ]; then memsnap 2; m2=1; fi
	if [ $t -ge "$T2" ] && { [ "$NET" != 1 ] || [ $n = 1 ] || [ $t -ge 180 ]; }; then break; fi
	sleep 2
done
[ $q = 0 ] && echo "@@PERF mark quiet-never t=$t $l"
[ "$NET" = 1 ] && [ $n = 0 ] && echo "@@PERF mark en0-never t=$t"
echo "@@PERF idle done t=$t"
