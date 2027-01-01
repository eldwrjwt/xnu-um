#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause-Patent
# cpup.sh DIR [MIB]: test_cpup and test_cpup_off (test_cpup.c, host/core/um_sighold.h) on an overlay whose layers are
# in DIR, which must be on the file system under test (the one that holds the run roots). Inside a container with
# run-macos.sh's options (tools/macos-root/ovl-exec.sh: an unprivileged overlay mount in a user namespace).
# DIR must not exist yet; it gets lower/ (c0 .. c5, MIB MiB of random data each, default 128), upper/, work/, merged/,
# the two binaries and up to 24 x MIB MiB of data (two runs). It is left in place for the caller.
# Exit status: that of test_cpup (the fixed build). test_cpup_off's result is printed and not judged: it fails only
# where the host restarts a copy-up on a signal (ext4; not where the upper layer clones files).
set -eu
T=$(cd "$(dirname "$0")" && pwd)
R=$(cd "$T/../.." && pwd)
D=${1:?usage: cpup.sh DIR [MIB]}
M=${2:-128}
case $D in /*) ;; *) D=$PWD/$D ;; esac   # make -C needs the targets as absolute paths
[ ! -e "$D" ] || { echo "cpup.sh: $D exists"; exit 2; }
make -s -C "$T" B="$D/b" "$D/b/x86_64/test_cpup" "$D/b/x86_64/test_cpup_off"
for v in off on; do
	mkdir -p "$D/$v/lower" "$D/$v/upper" "$D/$v/work" "$D/$v/merged"
	for i in 0 1 2 3 4 5; do
		head -c "$((M << 20))" /dev/urandom > "$D/$v/lower/c$i"
	done
done
df -T "$D" | tail -1
echo "cpup.sh: test_cpup_off (no hold; not judged)"
set +e
sh "$R/tools/macos-root/ovl-exec.sh" "$D/off/lower" "$D/off/upper" "$D/off/work" "$D/off/merged" \
    "$D/b/x86_64/test_cpup_off" "$D/off/merged" "$D/off/upper" "$M"
echo "cpup.sh: test_cpup_off rc $?"
echo "cpup.sh: test_cpup (the fix)"
sh "$R/tools/macos-root/ovl-exec.sh" "$D/on/lower" "$D/on/upper" "$D/on/work" "$D/on/merged" \
    "$D/b/x86_64/test_cpup" "$D/on/merged" "$D/on/upper" "$M"
r=$?
echo "cpup.sh: test_cpup rc $r"
exit $r
