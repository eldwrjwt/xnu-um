#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause-Patent
# kmdiag.sh [WAIT]: what kernelmanagerd (the IOKit daemon) does between its launch and its KC load / check-in, which
# gates "IOKit: registry quiet". Sleeps until boottime+WAIT [40] s, then prints this boot's kernelmanagerd log lines
# (all levels) and its XPC/mach peers, then bootinfo.sh's ps. Lines are prefixed "@@PERF kmdiag".
W=${1:-40}
bt=$(sysctl -n kern.boottime | sed 's/^{ sec = \([0-9]*\),.*/\1/')
now=$(date +%s); [ $((bt + W)) -gt "$now" ] && sleep $((bt + W - now))
st=$(date -r "$bt" '+%Y-%m-%d %H:%M:%S')
echo "@@PERF kmdiag boottime $bt $st"
echo "@@PERF kmdiag log"
log show --start "$st" --info --debug --style compact --predicate 'process == "kernelmanagerd" OR process == "kernelmanager_helper" OR (process == "launchd" AND eventMessage CONTAINS "kernelmanagerd")' 2>&1 \
	| grep -v '^Timestamp' | head -400
echo "@@PERF kmdiag end"
/Library/xnu-um/perf/bootinfo.sh 0
