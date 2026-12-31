#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026 xnu-um contributors.
#
# ovl-exec.sh LOWERDIRS UPPER WORK MNT CMD [ARG...]
#
# Inside a container (docker run -u UID:GID --security-opt seccomp=unconfined): mount a Linux overlayfs at MNT
# (lowerdir=LOWERDIRS, colon-separated, leftmost on top; upperdir=UPPER; workdir=WORK; userxattr) in a private
# user + mount namespace, then exec CMD as the calling uid/gid again, with the mount visible. Nothing needs root
# on the host: it is an unprivileged overlay mount in a user namespace (Linux >= 5.11).
#   stage 0: unshare -r -m (uid 0 inside a new user namespace, own mount namespace), re-exec self
#   stage 1: mount -t overlay ... MNT; unshare -U --map-user=UID --map-group=GID (a nested user namespace that
#            maps the original ids back, same mount namespace), exec CMD
# Used by tools/run-macos.sh OVL=<name>: the lower layers are shared read-only by every run, the guest's
# writes land in UPPER (copy-up on first write), and an empty UPPER is a fresh run.
set -eu
[ $# -ge 5 ] || { echo "usage: ovl-exec.sh LOWERDIRS UPPER WORK MNT CMD [ARG...]" >&2; exit 64; }
L=$1 U=$2 W=$3 T=$4
shift 4
case "${XNU_UM_OVL_STAGE:-0}" in
0)
	XNU_UM_OVL_STAGE=1 XNU_UM_OVL_UID=$(id -u) XNU_UM_OVL_GID=$(id -g)
	export XNU_UM_OVL_STAGE XNU_UM_OVL_UID XNU_UM_OVL_GID
	exec unshare -r -m sh "$0" "$L" "$U" "$W" "$T" "$@"
	;;
1)
	mkdir -p "$T"
	# the old mount call: the new one (util-linux 2.39 and later) takes at most 255 characters for the whole layer list
	LIBMOUNT_FORCE_MOUNT2=always mount -t overlay overlay -o "lowerdir=$L,upperdir=$U,workdir=$W,userxattr" "$T"
	XNU_UM_OVL_STAGE=2
	export XNU_UM_OVL_STAGE
	exec unshare -U --map-user="$XNU_UM_OVL_UID" --map-group="$XNU_UM_OVL_GID" "$@"
	;;
*)
	echo "ovl-exec.sh: already inside an overlay namespace" >&2
	exit 64
	;;
esac
