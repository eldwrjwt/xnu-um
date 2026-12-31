#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause-Patent
# tests/bench/guest/xpcd.sh [N [WAIT_DOCK]]: XPC error delivery after a look-up that fails (rootfs tt3: iconservicesagent's
# libTCC waited 31.35 s for XPC_ERROR_CONNECTION_INVALID after its sandbox denied com.apple.tccd). Runs `xpcdelay`
# (tests/bench/xpcdelay.c) N [20] times per arm:
#   root (system domain):  plain   com.apple.xnu-um.nonexistent  sync / async
#                          sandbox com.apple.tccd.system (PRIV)  sync / async   (profile denies the look-up)
#                          (no arm against the live tccd: it never answers the probe message, and a sync send has no timeout)
#                          and the denied / nonexistent sync cases again from a serial queue and a dispatch workloop
#                          and the denied case, 3 times, with 16 blocks parked (usleep 45 s) on the default global queue
#   uid 501 (gui/501, only when a user session exists; WAIT_DOCK=1 waits up to 600 s for the Dock first):
#                          sandbox com.apple.tccd                 sync / async   (isa's case)
#                          plain   com.apple.xnu-um.nonexistent   sync
# Each arm prints "@@PERF xd ..." per iteration and "@@PERF b xd_<mode>_<sync|async>_{reply,handler}_ms" summaries,
# preceded by "@@PERF xdarm <label>".
N=${1:-20}; WAITD=${2:-0}
P=/Library/xnu-um/perf
arm() { label=$1; shift; echo "@@PERF xdarm $label"; "$@" 2>&1; }
if [ "$WAITD" = 1 ]; then
	n=0
	while ! /bin/ps -axo uid=,ucomm= | grep -E -q '^ *501 +Dock *$'; do
		n=$((n + 1)); [ $n -gt 300 ] && { echo "@@PERF xd no Dock after 600 s"; break; }
		sleep 2
	done
	echo "@@PERF xd dock"; sleep 20
fi
arm root_timers_first $P/xpcdelay timers 10 1000
arm root_plain_nonexist_sync   $P/xpcdelay com.apple.xnu-um.nonexistent "$N" plain sync
arm root_plain_nonexist_async  $P/xpcdelay com.apple.xnu-um.nonexistent "$N" plain async
arm root_sandbox_tccsys_sync   $P/xpcdelay com.apple.tccd.system "$N" sandbox sync 1
arm root_sandbox_tccsys_async  $P/xpcdelay com.apple.tccd.system "$N" sandbox async 1
arm root_sandbox_tccsys_sync_queue    $P/xpcdelay com.apple.tccd.system "$N" sandbox sync 1 queue
arm root_sandbox_tccsys_sync_workloop $P/xpcdelay com.apple.tccd.system "$N" sandbox sync 1 workloop
arm root_plain_nonexist_sync_workloop $P/xpcdelay com.apple.xnu-um.nonexistent "$N" plain sync 0 workloop
arm root_sandbox_tccsys_async_sleep16 $P/xpcdelay com.apple.tccd.system 3 sandbox async 1 main 16
arm root_sandbox_tccsys_sync_wl_sleep16 $P/xpcdelay com.apple.tccd.system 3 sandbox sync 1 workloop 16
arm root_timers_late $P/xpcdelay timers 20 1000
if /bin/launchctl print gui/501 > /dev/null 2>&1; then
	arm u501_sandbox_tcc_sync   /bin/launchctl asuser 501 /usr/bin/sudo -u user $P/xpcdelay com.apple.tccd "$N" sandbox sync
	arm u501_sandbox_tcc_async  /bin/launchctl asuser 501 /usr/bin/sudo -u user $P/xpcdelay com.apple.tccd "$N" sandbox async
	arm u501_sandbox_tccsys_sync_workloop /bin/launchctl asuser 501 /usr/bin/sudo -u user $P/xpcdelay com.apple.tccd.system "$N" sandbox sync 1 workloop
	arm u501_plain_nonexist_sync /bin/launchctl asuser 501 /usr/bin/sudo -u user $P/xpcdelay com.apple.xnu-um.nonexistent "$N" plain sync
else
	echo "@@PERF xd no gui/501 session: user arms skipped"
fi
echo "@@PERF xd done"
