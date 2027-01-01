#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# privstale.sh TEST DIR: test_privstale on Linux itself, in a new folder below DIR: on a plain folder every page must be
# new; on an overlay whose lower layer has the file, the private mapping keeps the lower file (the fault that um_fs_priv
# must not pass on to macOS programs). The overlay is mounted in a user and mount namespace of its own.
set -eu
t=$(realpath "$1")
w=$(mktemp -d "$(realpath "$2")/privstale-XXXXXX")
mkdir "$w/plain" "$w/lower" "$w/upper" "$w/work" "$w/merged"
for d in plain lower; do head -c 16384 /dev/zero | tr '\0' A > "$w/$d/f"; done
rc=0
"$t" "$w/plain/f" || rc=1
if unshare -Urm true 2>/dev/null; then
	unshare -Urm bash -c 'mount -t overlay overlay -o "userxattr,lowerdir=$1/lower,upperdir=$1/upper,workdir=$1/work" \
	    "$1/merged" && exec "$2" "$1/merged/f" stale' sh "$w" "$t" || rc=1
else
	echo "test_privstale (overlay): SKIP, no user namespace here"
fi
exit $rc
