#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause-Patent
# idlemem.sh [END 300]: instrumented idle desktop for machine's native A/B (12-26 09:3x: where the n1 memory gap of the
# s6c desktop pair goes). GUI + AUTOLOGIN boot, run as root by mkcmd's runner. No app launches. Apps that login
# relaunched (Terminal, Calculator, TextEdit, Safari) are quit first, as g1ab.sh does. Snapshots at Dock, +120, +240
# and +END s after the Dock ("dock", "t120", "t240", "t300"): memmark (memmon: host memory from mem.jsonl), g1ab.sh's
# snapshot lines ("@@PERF g1 snap LABEL ..."), per-process CPU ("@@PERF g1 ps LABEL ..."), plus
#   "@@PERF im LABEL sysctl ..."  machdep.um.memsplit / native / freerep / uchunk (sysctl -n, one line each)
#   "@@PERF im LABEL vm ..."      vm.page_free_count, page_pageable_internal_count, page_pageable_external_count,
#                                 page_wire_count, page_purgeable_count
#   "@@PERF im LABEL rss ..."     ps -axm -o pid=,rss=,ucomm= | head -40 (largest resident first)
# Then "@@PERF im done". Read-only apart from quitting the relaunched apps.
P=/Library/xnu-um/perf
END=${1:-300}
snap() {
	/usr/bin/vm_stat | /usr/bin/awk -v L="$1" '/Translation faults/ {f=$3} /Pages zero filled/ {z=$4}
	    /Pages copy-on-write/ {c=$3} END {gsub(/\./, "", f); gsub(/\./, "", z); gsub(/\./, "", c);
	    printf "@@PERF g1 snap %s vm faults=%s zerofill=%s cow=%s\n", L, f, z, c}'
	for s in machdep.um.native machdep.um.fdefer machdep.um.fa machdep.um.fastfault machdep.um.kfaults machdep.um.spin_yield machdep.um.cpustate; do
		echo "@@PERF g1 snap $1 sysctl $(/usr/sbin/sysctl $s 2>&1 | tr '\n' ' ')"
	done
	echo "@@PERF g1 snap $1 stats $(/usr/sbin/sysctl -x machdep.um.stats 2>&1 | tr '\n' ' ')"
	/usr/sbin/sysctl -n machdep.um.fcensus 2>&1 | sed "s/^/@@PERF g1 snap $1 fcensus /"
	for s in pmlock uchunk; do /usr/sbin/sysctl -n machdep.um.$s 2>&1 | sed "s/^/@@PERF g1 snap $1 $s /"; done
	/bin/ps -axo pid=,ppid=,utime=,time=,ucomm= | sed "s/^/@@PERF g1 ps $1 /"
	for s in machdep.um.memsplit machdep.um.native machdep.um.freerep machdep.um.uchunk; do
		/usr/sbin/sysctl -n $s 2>&1 | sed "s/^/@@PERF im $1 sysctl $s: /"
	done
	/usr/sbin/sysctl vm.page_free_count vm.page_pageable_internal_count vm.page_pageable_external_count \
	    vm.page_wire_count vm.page_purgeable_count 2>&1 | sed "s/^/@@PERF im $1 vm /"
	/bin/ps -axm -o pid=,rss=,ucomm= | head -40 | sed "s/^/@@PERF im $1 rss /"
}
n=0
while ! /bin/ps -axo uid=,ucomm= | grep -E -q "^ *501 +Dock *$"; do
	n=$((n + 1)); [ $n -gt 2400 ] && break; sleep 0.25
done
T0=$(/bin/date +%s)
/usr/bin/perl -MTime::HiRes=time -e '$_ = qx(/usr/sbin/sysctl -n kern.boottime); /sec = (\d+), usec = (\d+)/;
    printf qq(\@\@PERF g1 dock_up %.2f\n), time - ($1 + $2 / 1e6)'
echo "@@PERF memmark dock"
snap dock
for a in Terminal Calculator TextEdit Safari; do
	if /usr/bin/pgrep -x "$a" > /dev/null; then
		echo "@@PERF g1 prelaunched $a pids $(/usr/bin/pgrep -x "$a" | tr '\n' ' ')"
		/bin/launchctl asuser 501 $P/appwin quit "$a" > /dev/null 2>&1
		w=0
		while /usr/bin/pgrep -x "$a" > /dev/null && [ $w -lt 15 ]; do sleep 1; w=$((w + 1)); done
		/usr/bin/pkill -KILL -x "$a" 2>/dev/null
	fi
done
for t in 120 240 "$END"; do
	d=$((T0 + t - $(/bin/date +%s)))
	[ $d -gt 0 ] && sleep $d
	echo "@@PERF memmark t$t"
	snap "t$t"
done
echo "@@PERF memmark end"
echo "@@PERF im done"
