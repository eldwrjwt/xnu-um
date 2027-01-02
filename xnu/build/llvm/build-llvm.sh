#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Run in unixnu-linux (has git/cmake/ninja/clang/lld) with /v = a work folder, /s = this folder and /p = UniXNU's
# scripts/linux. QUICKSTART.md section 2 has the commands. V=DIR and P=DIR name other places for /v and /p. Fetch and
# patch the source on the host first, in /v/llvm-project: with HEAD at COMMIT nothing is fetched here, and the
# container needs no network.
# Then copy /v/install into the build context as ./llvm and: docker build -t xnu-um-xnubuild -f xnu/build/llvm/Dockerfile <ctx>
# Build clang (X86 target) at the UniXNU toolchain commit with UniXNU's llvm-xnu-builtin-type.patch.
set -euxo pipefail
V=${V:-/v} P=${P:-/p}
S=$V/llvm-project; B=$V/build; I=$V/install
COMMIT=58c46bae21181fb4240cf964461bea738d96d50e
if [ ! -d $S/.git ] || [ "$(git -C $S rev-parse HEAD 2>/dev/null)" != $COMMIT ]; then
  rm -rf $S; git init -q $S
  git -C $S fetch -q --depth 1 https://github.com/llvm/llvm-project $COMMIT
  git -C $S checkout -q --force FETCH_HEAD
  git -C $S apply $P/llvm-xnu-builtin-type.patch
fi
cmake -G Ninja -S $S/llvm -B $B -DLLVM_ENABLE_PROJECTS=clang -DLLVM_TARGETS_TO_BUILD=X86 \
  -DCMAKE_BUILD_TYPE=Release -DLLVM_ENABLE_ASSERTIONS=OFF -DLLVM_INCLUDE_TESTS=OFF -DLLVM_INCLUDE_EXAMPLES=OFF \
  -DLLVM_INCLUDE_BENCHMARKS=OFF -DCLANG_ENABLE_STATIC_ANALYZER=OFF -DCLANG_ENABLE_ARCMT=OFF -DLLVM_PARALLEL_LINK_JOBS=2 \
  -DCMAKE_C_COMPILER=clang -DCMAKE_CXX_COMPILER=clang++ -DLLVM_USE_LINKER=lld -DCMAKE_INSTALL_PREFIX=$I
ninja -C $B -j${JOBS:-10} clang
ninja -C $B install-clang install-clang-resource-headers
$I/bin/clang --version
