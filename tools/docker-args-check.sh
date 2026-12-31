#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# docker-args-check.sh FILE: allowlist check of extra `docker run` options for a guest container (proposed
# tools/docker-args-check.sh, used by run-macos.sh XNU_UM_DOCKER_ARGS_FILE; docker agent, 2026-12-25).
# FILE holds one option per line, always in --name=value form (or a bare --no-healthcheck). Exit 0 if every line is
# allowed; otherwise print "docker-args-check: refused: LINE (why)" for the first bad line and exit 1.
# Allowed: --label, --cpus, --cpuset-cpus, --cpu-shares, --pids-limit, --memory-reservation, --blkio-weight,
#   --device-{read,write}-{bps,iops} (a /dev/<name> path), --health-cmd/-interval/-retries/-timeout/-start-period,
#   --no-healthcheck, --stop-timeout, --env=XDOCKER_CFG=/k/<path>, and --volume=SRC:/xdv/N[:ro|:rw] where SRC is an
#   existing absolute directory outside the system and docker paths.
# Also --network=none, and no other network. Everything else is refused, e.g. --privileged, --pid/--ipc/--uts/--userns/--cgroupns=host, --cap-add,
# --security-opt, --device, --user, --mount, -p/--publish, --memory (run-macos owns the cap), and the docker socket.
set -u
f=${1:?usage: docker-args-check.sh FILE}
num='^[0-9]+$'; dec='^[0-9]+(\.[0-9]+)?$'; size='^[0-9]+[bkmgBKMG]?$'; dur='^[0-9]+(ms|s|m|h)$'
refuse() { echo "docker-args-check: refused: $1 ($2)" >&2; exit 1; }
homes=$(cd -P "$(getent passwd "$(id -u)" | cut -d: -f6)/.." 2>/dev/null && pwd)   # where the home folders are
sysdir() {   # a resolved host path that a guest container must never get
	case "$1" in
	/|/etc|/etc/*|/proc|/proc/*|/sys|/sys/*|/dev|/dev/*|/run|/run/*|/var/run|/var/run/*|/boot|/boot/*|/usr|/usr/*|\
	/bin|/bin/*|/sbin|/sbin/*|/lib|/lib/*|/lib64|/lib64/*|/var/lib/docker|/var/lib/docker/*|/var/lib/containerd|\
	/var/lib/containerd/*|/root|/root/*|/home|"$homes"|/local|/var|/tmp) return 0 ;;
	*docker.sock*|*containerd.sock*) return 0 ;;
	esac
	return 1
}
while IFS= read -r a || [ -n "$a" ]; do
	[ -z "$a" ] && continue
	k=${a%%=*}; v=${a#*=}
	[ "$a" = --no-healthcheck ] && continue
	[ "$k" = "$a" ] && refuse "$a" "options must be --name=value"
	case "$k" in
	--label) [[ $v =~ ^[A-Za-z0-9._/-]+=.*$ ]] || refuse "$a" "label K=V" ;;
	--network) [ "$v" = none ] || refuse "$a" "only none" ;;
	--cpus) [[ $v =~ $dec ]] || refuse "$a" "number" ;;
	--cpuset-cpus) [[ $v =~ ^[0-9]+(-[0-9]+)?(,[0-9]+(-[0-9]+)?)*$ ]] || refuse "$a" "cpu list" ;;
	--cpu-shares|--pids-limit|--blkio-weight|--stop-timeout|--health-retries) [[ $v =~ $num ]] || refuse "$a" "integer" ;;
	--memory-reservation) [[ $v =~ $size ]] || refuse "$a" "size" ;;
	--device-read-bps|--device-write-bps) [[ $v =~ ^/dev/[a-z0-9]+:[0-9]+[kmgKMG]?[bB]?$ ]] || refuse "$a" "/dev/NAME:RATE" ;;
	--device-read-iops|--device-write-iops) [[ $v =~ ^/dev/[a-z0-9]+:[0-9]+$ ]] || refuse "$a" "/dev/NAME:N" ;;
	--health-interval|--health-timeout|--health-start-period) [[ $v =~ $dur ]] || refuse "$a" "duration" ;;
	--health-cmd) [ -n "$v" ] || refuse "$a" "empty" ;;
	--env)
		case "$v" in
		XDOCKER_CFG=/k/*) case "$v" in *..*) refuse "$a" "no .. in the path" ;; esac ;;
		*) refuse "$a" "only XDOCKER_CFG=/k/... may be set" ;;
		esac ;;
	--volume)
		IFS=: read -r src dst mode extra <<< "$v"
		[ -z "${extra:-}" ] || refuse "$a" "SRC:DST[:ro|rw]"
		case "${mode:-rw}" in ro|rw) ;; *) refuse "$a" "mode ro or rw" ;; esac
		[[ $dst =~ ^/xdv/[0-9]+$ ]] || refuse "$a" "target must be /xdv/N"
		case "$src" in /*) ;; *) refuse "$a" "absolute source (named volumes are not allowed)" ;; esac
		r=$(realpath -e -- "$src" 2>/dev/null) || refuse "$a" "source does not exist"
		[ -d "$r" ] || refuse "$a" "source is not a directory"
		sysdir "$r" && refuse "$a" "system or docker path $r"
		;;
	*) refuse "$a" "not on the allowlist" ;;
	esac
done < "$f"
exit 0
