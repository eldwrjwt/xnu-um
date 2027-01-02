#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# build.sh SOURCES WORK JOBS: the kernel, without Apple's corecrypto, and the host program of both modes. Run by
# tools/ci/kernel.sh in the image of Dockerfile with the compiler mounted, without network. The results lie where
# QUICKSTART.md has them: xnu/out/xnu-um.kernel and host/build/x86_64.
set -euo pipefail
R=$(cd "$(dirname "$0")/../../.." && pwd) K=$(cd "$(dirname "$0")/../../../.." && pwd)
src=$(realpath "$1") work=$(realpath -m "$2")
export R K JOBS=$3 UM_CORECRYPTO=0
export PRISTINE=$src/xnu UNIXNU=$src/UniXNU LIBDISPATCH=$src/libdispatch UNIXNU_FAKEROOT=$work/fakeroot
"$R/tools/ci/kernel/fakeroot.sh" "$src" "$UNIXNU_FAKEROOT"
for step in prepare compile link; do
	s=$SECONDS
	"$R/xnu/build/build.sh" $step || { echo "build.sh: $step failed; logs in xnu/out/logs" >&2; exit 1; }
	echo "build.sh: $step in $((SECONDS - s)) s"
done
s=$SECONDS
make -C "$R/host" -j"$JOBS" > "$work/host.log" 2>&1 || { tail -n 40 "$work/host.log" >&2; exit 1; }
echo "build.sh: host program in $((SECONDS - s)) s"
