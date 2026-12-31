#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause-Patent
# tests/bench/guest/faultprof.sh SECS [GAP_MS] [WAIT] [DUMP]: fault attribution for P-PERF14 (tools/bench/faultprof.py).
#   Counters before and after (machdep.um.stats, fast-fault causes, uchunk, slide, DAX, kfaults, vm_stat), per-process
#   proc_taskinfo fault/COW/pagein counts before and after, and SECS seconds of machdep.um.fault_log sampling
#   (faultsamp run, which also prints "@@PERF loopstart faultsamp SECS" for perfrec.py). Then bootinfo.sh WAIT.
P=/Library/xnu-um/perf
S=${1:-35}; G=${2:-50}; W=${3:-0}; D=${4:-0}
SC="machdep.um.uchunk machdep.um.slide_pages machdep.um.slide_runs
machdep.um.dax_pages machdep.um.dax_maps machdep.um.dax_validated machdep.um.klazy machdep.um.ciofast"
snap() {
	"$P/faultsamp" stats | sed "s/@@PERF fs stats/@@PERF fs stats$1/"
	/usr/sbin/sysctl $SC 2>&1 | sed "s/^/@@PERF fs sysctl$1 /"
	/usr/bin/vm_stat | sed "s/^/@@PERF fs vmstat$1 /"
	"$P/faultsamp" tasks | sed "s/@@PERF fs task /@@PERF fs task$1 /"
}
echo "@@PERF fs begin $(/usr/sbin/sysctl -n kern.boottime | sed 's/.*sec = \([0-9]*\),.*/\1/') $(date +%s)"
snap 0
"$P/faultsamp" run "$S" "$G" "$D"
snap 1
echo "@@PERF fs end $(date +%s)"
"$P/bootinfo.sh" "$W"
