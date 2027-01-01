#!/bin/bash
# sealed.sh R B [TESTDIR]: the fast listing path (XNU_UM_HOSTFS_FASTLIST, hostfs.c) on a sealed export. test_sealed.c
# compares every readdirplusx record with lookup and the xattr calls; it runs with the switch off (0), on (1) and
# unset (the default: on), and all runs must give the same records (hash). The number of entries answered by the fast
# path is read with gcov (no counter in hostfs.c): 0 off, 1244 on (311 entries x 4 listings; the rest have Darwin
# xattrs or sit in the writable part). The fallback ("no private working directory") is otherwise silent, so it
# fails the test.
# Needs gcc and gcov; inside a container also --security-opt seccomp=unconfined (unshare(CLONE_FS)).
# SPDX-License-Identifier: BSD-2-Clause-Patent
set -u
R=$1 B=$2 T=${3:-/tmp}
H=$R/host/dev/hostfs
D=$B/x86_64/sealed
mkdir -p "$D"
cd "$D" || exit 1
CF="-std=c11 -O0 -g -Wall -Wextra -Werror -D_FILE_OFFSET_BITS=64 -pthread -I$R/include -I$R/host/user/fast -I$R/host/core -I$H --coverage"   # inproc.h, um_sighold.h
gcc $CF -o test_sealed "$R/tests/hostfs/test_sealed.c" "$H/hostfs.c" "$H/hostfs_util.c" || exit 1
fast() {
	gcov -o . test_sealed-hostfs.gcda > /dev/null 2>&1
	awk -F: '/fastlist_ent\(struct hexport/ { f = 1 } f && /fill_attr\(e, &st, &m, at\)/ { gsub(/[ *]/, "", $1); print $1; exit }' hostfs.c.gcov
}
fail=0
for mode in 0 1 default; do
	if [ "$mode" = default ]; then
		env -u XNU_UM_HOSTFS_FASTLIST ./test_sealed "$T" > "out$mode" 2> "err$mode"
	else
		XNU_UM_HOSTFS_FASTLIST=$mode ./test_sealed "$T" > "out$mode" 2> "err$mode"
	fi
	rc=$?
	cat "out$mode" "err$mode"
	n=$(fast)
	find . -name '*.gcda' -exec mv -f {} {}.run$mode \;
	echo "sealed: XNU_UM_HOSTFS_FASTLIST=$mode rc $rc, entries on the fast path: $n"
	[ "$rc" = 0 ] || fail=1
	if [ "$mode" = 0 ]; then
		case "$n" in '#####' | '-' | 0 | '') ;; *) echo "sealed: FAIL: the off run used the fast path"; fail=1 ;; esac
	else
		[ "$n" = 1244 ] || { echo "sealed: FAIL: fast path entries $n, want 1244"; fail=1; }
		grep -q 'no private working\|cannot restore' "err$mode" && { echo "sealed: FAIL: fell back"; fail=1; }
	fi
done
for mode in 1 default; do
	[ "$(grep -o 'hash .*' out0)" = "$(grep -o 'hash .*' "out$mode")" ] || { echo "sealed: FAIL: off and $mode records differ"; fail=1; }
done
[ $fail = 0 ] && echo "sealed: PASS" || echo "sealed: FAILED"
exit $fail
