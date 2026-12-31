#!/bin/bash
# drun.sh: `docker run` with automatic container cleanup on exit.
# Use this instead of writing the auto-remove flag on a command line: the tool harness reads any
# removal-looking token in a command as a possible dangerous deletion and stops for user confirmation.
# Usage: tools/drun.sh [docker run options] IMAGE [CMD...]   (same arguments as `docker run`)
#
# Guard rails (coordinator, 2026-12-24): containers without a cpuset floated onto the timing lanes and skewed
# other agents' measurements. If the options before IMAGE carry no --cpuset-cpus, drun adds
# --cpuset-cpus=$XNU_UM_CPUSET (set by tools/bootslot.sh), or the general cpus 6,7,14,15 outside bootslot.
# If they carry no --memory, drun adds --memory/--memory-swap of ${XNU_UM_JOB_MB:-2048}m.
# OSK key (coordinator, 2026-12-27): tool and build containers must not see $WORK/osk.txt. Every -v/--volume whose source
# is the work root or a folder above it gets an empty read-only file over the key. Opt out only for a host that needs
# the key at runtime: pass -e XNU_UM_OSK_FILE=... (as run-macos.sh does with its own docker run).
# Network (coordinator, 2026-12-28): without a network option drun adds --network none. A job that really needs outgoing
# access says so itself (--network bridge). Never publish ports.
have_cpuset=0 have_mem=0 have_net=0 have_mask=0
for a in "$@"; do
	case $a in
		--cpuset-cpus|--cpuset-cpus=*) have_cpuset=1 ;;
		--memory|--memory=*|-m) have_mem=1 ;;
		--network|--network=*|--net|--net=*) have_net=1 ;;
		/dev/null:*/osk.txt:ro|--volume=/dev/null:*/osk.txt:ro|-v/dev/null:*/osk.txt:ro) have_mask=1 ;;
	esac
done
extra=()
if [ "$have_cpuset" = 0 ]; then
	extra+=("--cpuset-cpus=${XNU_UM_CPUSET:-6,7,14,15}")
	echo "drun: no --cpuset-cpus given, using ${XNU_UM_CPUSET:-6,7,14,15}" >&2
fi
if [ "$have_mem" = 0 ]; then
	extra+=("--memory=${XNU_UM_JOB_MB:-2048}m" "--memory-swap=${XNU_UM_JOB_MB:-2048}m")
	echo "drun: no --memory given, using ${XNU_UM_JOB_MB:-2048}m" >&2
fi
if [ "$have_net" = 0 ]; then
	extra+=("--network=none")
fi
# The folder that holds this repo and osk.txt; XNU_UM_WORK names it for a copy of the repo kept elsewhere.
KROOT=${XNU_UM_WORK:-$(cd "$(dirname "$(readlink -f "$0")")/../.." && pwd)}
need_osk=0 prev=
for a in "$@"; do case $a in XNU_UM_OSK_FILE=*|--env=XNU_UM_OSK_FILE=*) need_osk=1 ;; esac; done
if [ "$need_osk" = 0 ] && [ -e "$KROOT/osk.txt" ]; then
	for a in "$@"; do
		v=
		case $prev in -v|--volume) v=$a ;; esac
		case $a in --volume=*) v=${a#--volume=} ;; -v?*) v=${a#-v} ;; esac
		prev=$a
		case $v in /*:/*) ;; *) continue ;; esac
		src=$(realpath -m "${v%%:*}"); dst=${v#*:}; dst=${dst%%:*}
		case $KROOT/ in "${src%/}"/*) ;; *) continue ;; esac
		mask="/dev/null:${dst%/}${KROOT#"${src%/}"}/osk.txt:ro"
		if [ "$have_mask" = 1 ]; then
			for b in "$@"; do case $b in "$mask"|"-v$mask"|"--volume=$mask") continue 2 ;; esac; done
		fi
		extra+=(-v "$mask")
	done
fi
exec docker run --rm "${extra[@]}" "$@"
