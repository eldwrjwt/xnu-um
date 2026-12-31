#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause-Patent. Copyright (c) 2026 xnu-um contributors.
# agentkick: start the xnu-um GUI agents (org.xnu-um.umresize, org.xnu-um.umclipd) as soon as the console user's
# GUI domain has loaded them, instead of waiting for launchd's speculative RunAtLoad launch, which comes 40-90 s
# after Finder on a busy 2-vCPU guest (gpu STATUS round 18, boots 207-208).
# Installed as /Library/xnu-um/agentkick.sh (root:wheel 0755), run once at boot by the LaunchDaemon
# org.xnu-um.agentkick.plist from private/var/db/ManagedConfigurationFiles/BackgroundTaskServices/LaunchDaemons/
# (bootstrapped with the system domain). It only kickstarts two fixed labels in the console user's domain; the
# agents stay launchd jobs of that domain (KeepAlive, user context). Cost: one stat per second until login.
B=$(/usr/sbin/sysctl -n kern.boottime | /usr/bin/sed 's/.* sec = \([0-9]*\).*/\1/')
i=0
while [ $i -lt 900 ]; do
	u=$(/usr/bin/stat -f %u /dev/console 2>/dev/null)
	if [ -n "$u" ] && [ "$u" != 0 ]; then
		if /bin/launchctl kickstart "gui/$u/org.xnu-um.umresize" 2>/dev/null; then
			/bin/launchctl kickstart "gui/$u/org.xnu-um.umclipd" 2>/dev/null
			echo "agentkick: uid $u, kicked at uptime $(( $(/bin/date +%s) - B )) s"
			exit 0
		fi
	fi
	sleep 1
	i=$((i + 1))
done
echo "agentkick: no console user with the xnu-um agents in 900 s"
exit 0
