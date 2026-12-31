#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Coordinator safety net: if host memory use goes above $KILL_PCT%, stop the most recently
# started xnu-um test container (image xnu-um-*), one at a time, until it is back under.
# Those containers are ephemeral guest boots/builds (--rm), so stopping one only loses that run.
set -u
KILL_PCT=${KILL_PCT:-88}
LOG=${XNU_UM_LOCKDIR:-$(cd "$(dirname "$(readlink -f "$0")")/../.." && pwd)/scratch/locks}/memwatch.log
pct() { awk '/^MemTotal:/ {t=$2} /^MemAvailable:/ {a=$2} END {print int((t-a)*100/t)}' /proc/meminfo; }
while :; do
	p=$(pct)
	if [ "$p" -gt "$KILL_PCT" ]; then
		victim=$(docker ps --format '{{.CreatedAt}}|{{.Names}}|{{.Image}}' | grep '|xnu-um-' | sort -r | head -1 | cut -d'|' -f2)
		if [ -n "$victim" ]; then
			echo "$(date '+%F %T') mem ${p}% > ${KILL_PCT}%: docker kill $victim" >>"$LOG"
			docker kill "$victim" >/dev/null 2>&1
			sleep 10
			continue
		fi
	fi
	sleep 3
done
