#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause-Patent
# tests/bench/guest/lwlog.sh NAME START END [NAME START END ...] (perf agent, 2026-12-25): read-only export of this
# root's unified log for past windows, to find why a process exited (coordinator: the Safari cold-launch exits in Db
# and xa). START/END are guest local time as YYYY-MM-DD_HH:MM:SS. Per window: /private/var/tmp/NAME.txt (log show,
# compact, info+debug, every process) and the lines about Safari, launchd, the kernel, crash reporting, termination
# and jetsam as "@@PERF lwlog NAME ..." (at most 150). Also lists the crash-report folders. Runs after the
# measurements (lw1.sh LW_LOG), so it does not touch any timing.
while [ $# -ge 3 ]; do
	N=$1; S=$(echo "$2" | tr _ ' '); E=$(echo "$3" | tr _ ' '); O=/private/var/tmp/$N.txt; shift 3
	/usr/bin/log show --style compact --info --debug --start "$S" --end "$E" > "$O" 2>&1
	echo "@@PERF lwlog $N lines=$(wc -l < "$O" | tr -d ' ') window $S .. $E"
	grep -a -i -E "Safari\[|com\.apple\.Safari|ReportCrash|launchd\[1\].*(Safari|exit|signal)|kernel.*(Safari|exit|signal|exception|corpse)|crash|exited|terminat|exit reason|jetsam|memorystatus|signal [0-9]|exception|abort" "$O" \
		| grep -a -v -i "SafariNotificationAgent\[" | head -150 | sed "s/^/@@PERF lwlog $N /"
done
for d in /Library/Logs/DiagnosticReports /Users/*/Library/Logs/DiagnosticReports /private/var/db/DiagnosticReports; do
	[ -d "$d" ] && /bin/ls -la "$d" 2>&1 | tail -20 | sed "s|^|@@PERF lwlog reports $d |"
done
