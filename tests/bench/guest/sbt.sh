#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause-Patent
# tests/bench/guest/sbt.sh [N [WAIT_DOCK [SETTLE_LOAD]]]: sandbox set-up cost and libTCC's denied-tccd path.
# SETTLE_LOAD (e.g. 1.5): after the Dock wait, wait up to 900 s until the 1-minute load average is below it.
# Each phase starts with `sbtime spin 200` (calibration: does a spinning thread get a CPU?) and a top-CPU snapshot.
#   sbtime (tests/bench/sbtime.c), each in a fresh process:
#     N x `sbtime init`            sandbox_init of a small SBPL string (what xpcdelay timed at 0.03-7.3 s)
#     N x `sbtime split 5`         dlopen libsandbox / compile cold, 4 x warm / apply, each with CPU, faults, Mach msgs
#     3 x `sbtime named no-internet`
#     3 x `sbtime file PROFILE 3`  compile only: application.sb (App Sandbox base: TextEdit, Safari), WebKit's
#                                  com.apple.WebProcess.sb (every WebContent process), apsd.sb (a daemon)
#   xpcdelay tcc (libTCC itself): root plain / sandboxed TCCAccessPreflight, sandboxed TCCAccessRequest, sandboxed
#   preflight from a workloop; as uid 501 too when a user session exists (WAIT_DOCK=1 waits up to 600 s for the Dock).
# Lines: "@@PERF sbarm <label>" / "@@PERF xdarm <label>" then the tools' "@@PERF sb .." / "@@PERF xd tcc .." lines.
N=${1:-5}; WAITD=${2:-0}; SETTLE=${3:-}
P=/Library/xnu-um/perf
WK=/System/Library/Frameworks/WebKit.framework/Versions/A/Resources/com.apple.WebProcess.sb
if [ "$WAITD" = 1 ]; then
	n=0
	while ! /bin/ps -axo uid=,ucomm= | grep -E -q '^ *501 +Dock *$'; do
		n=$((n + 1)); [ $n -gt 300 ] && { echo "@@PERF sbt no Dock after 600 s"; break; }
		sleep 2
	done
	echo "@@PERF sbt dock"; sleep 20
fi
rep() { k=$1; label=$2; shift 2; i=0; while [ $i -lt "$k" ]; do echo "@@PERF sbarm $label"; "$@" 2>&1; i=$((i + 1)); done; }
snap() { echo "@@PERF sbt load $(/usr/bin/uptime | sed 's/.*load averages*: *//')"; echo "@@PERF sbt t=$(/usr/sbin/sysctl -n kern.boottime | sed 's/.*sec = \([0-9]*\).*/\1/') now=$(/bin/date +%s) schedlat $(/usr/sbin/sysctl -n machdep.um.schedlat 2>&1)"; /bin/ps -axM | awk 'NF >= 9 && !($2 in nm) {nm[$2] = $9} $5 ~ /^R/ {c[$2]++; n++} END {print "@@PERF sbt runnable_threads", n; for (p in c) print "@@PERF sbt runq", c[p], p, nm[p]}' | sort -k4 -rn | head -12; /bin/ps -axro pcpu=,ucomm= | head -6 | sed 's/^/@@PERF sbt top /'; echo "@@PERF sbarm spin"; $P/sbtime spin 200; }
l1() { /usr/sbin/sysctl -n vm.loadavg | awk '{print $2}'; }
snap
if [ -n "$SETTLE" ]; then
	n=0
	while [ "$(echo "$(l1) $SETTLE" | awk '{print ($1 < $2)}')" != 1 ] && [ $n -lt 180 ]; do sleep 5; n=$((n + 1)); done
	echo "@@PERF sbt settled load1=$(l1) after $((n * 5)) s"
fi
snap
rep "$N" init $P/sbtime init
rep "$N" split $P/sbtime split 5
rep 3 named $P/sbtime named no-internet
rep 3 file_application $P/sbtime file /System/Library/Sandbox/Profiles/application.sb 3 HOME_DIR=/Users/user _USER=user _UID=501 CPU=x86_64 TMPDIR=/private/tmp DARWIN_USER_TEMP_DIR=/private/tmp DARWIN_USER_CACHE_DIR=/private/tmp HOME_LIBRARY_PREFERENCES_DIR=/Users/user/Library/Preferences application_bundle_id=com.apple.TextEdit application_bundle=/System/Applications/TextEdit.app application_container_id=com.apple.TextEdit application_container=/Users/user/Library/Containers/com.apple.TextEdit application_darwin_user_dir=/private/tmp application_darwin_cache_dir=/private/tmp application_darwin_temp_dir=/private/tmp
rep 3 file_webprocess $P/sbtime file "$WK" 3 HOME_DIR=/Users/user _USER=user _UID=501 CPU=x86_64 TMPDIR=/private/tmp DARWIN_USER_TEMP_DIR=/private/tmp DARWIN_USER_CACHE_DIR=/private/tmp HOME_LIBRARY_PREFERENCES_DIR=/Users/user/Library/Preferences WEBKIT2_FRAMEWORK_DIR=/System/Library/Frameworks/WebKit.framework/Versions/A
rep 3 file_apsd $P/sbtime file /System/Library/Sandbox/Profiles/apsd.sb 3 HOME_DIR=/Users/user _USER=user _UID=501 CPU=x86_64 TMPDIR=/private/tmp DARWIN_USER_TEMP_DIR=/private/tmp DARWIN_USER_CACHE_DIR=/private/tmp HOME_LIBRARY_PREFERENCES_DIR=/Users/user/Library/Preferences
snap
arm() { label=$1; shift; echo "@@PERF xdarm $label"; "$@" 2>&1; }
arm root_tcc_plain_preflight $P/xpcdelay tcc 5 plain preflight
arm root_tcc_sandbox_preflight $P/xpcdelay tcc 5 sandbox preflight
arm root_tcc_sandbox_request $P/xpcdelay tcc 3 sandbox request
arm root_tcc_sandbox_preflight_wl $P/xpcdelay tcc 3 sandbox preflight kTCCServiceSystemPolicyAllFiles workloop
if /bin/launchctl print gui/501 > /dev/null 2>&1; then
	U="/bin/launchctl asuser 501 /usr/bin/sudo -u user"
	arm u501_tcc_plain_preflight $U $P/xpcdelay tcc 5 plain preflight
	arm u501_tcc_sandbox_preflight $U $P/xpcdelay tcc 5 sandbox preflight
	arm u501_tcc_sandbox_request $U $P/xpcdelay tcc 3 sandbox request
	arm u501_tcc_sandbox_preflight_wl $U $P/xpcdelay tcc 3 sandbox preflight kTCCServiceSystemPolicyAllFiles workloop
else
	echo "@@PERF sbt no gui/501 session: user arms skipped"
fi
echo "@@PERF sbt done"
