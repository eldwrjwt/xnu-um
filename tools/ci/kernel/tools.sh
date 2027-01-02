#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# tools.sh SOURCES WORK JOBS: the compiler into /opt/xnu-um-llvm, linker and tools into /opt/unixnu-linux, both empty
# folders mounted there. Run by tools/ci/kernel.sh in the image of Dockerfile, without network. Almost all of the time
# is clang's; its build continues where a stopped one was.
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd) root=$(cd "$(dirname "$0")/../../.." && pwd)
src=$(realpath "$1") work=$(realpath -m "$2") jobs=$3
patch=$src/UniXNU/scripts/linux
mkdir -p "$work/llvm"
tmp=$(mktemp -d "$work/tools.XXXXXX")       # a stopped build of these is not continued
if [ ! -e "$src/llvm-project/clang/lib/AST/XnuTypeSignature.cpp" ]; then
	git -C "$src/llvm-project" apply "$patch/llvm-xnu-builtin-type.patch"
fi
ln -sfn "$src/llvm-project" "$work/llvm/llvm-project"
s=$SECONDS
V=$work/llvm P=$patch JOBS=$jobs bash "$root/xnu/build/llvm/build-llvm.sh" > "$work/llvm.log" 2>&1 ||
	{ tail -n 60 "$work/llvm.log" >&2; exit 1; }
cp -a "$work/llvm/install/." /opt/xnu-um-llvm/
echo "tools.sh: clang in $((SECONDS - s)) s"
/opt/xnu-um-llvm/bin/clang -target x86_64-apple-macos26.0 -x c -fsyntax-only - \
	<<< '_Static_assert(__has_builtin(__builtin_xnu_type_summary), "no xnu types");'
s=$SECONDS
python3 -I -B "$here/tools.py" "$src" /opt/unixnu-linux "$tmp" "$jobs" > "$work/tools.log" 2>&1 ||
	{ tail -n 60 "$work/tools.log" >&2; exit 1; }
echo "tools.sh: linker and tools in $((SECONDS - s)) s"
touch /opt/unixnu-linux/.done
