# SPDX-License-Identifier: BSD-2-Clause-Patent
# The packages for building the compiler and the kernel and for starting guests without macOS. The compiler itself is not
# in the image: tools/ci/kernel.sh builds it once into a folder and mounts that at /opt. Packages have no fixed version.
FROM debian@sha256:db311a288aef4e4e0a3c2c1de9a948150774c7a16ac449fc117c899faff8902c
RUN apt-get update && DEBIAN_FRONTEND=noninteractive apt-get install -y --no-install-recommends \
      git patch flex bison m4 bzip2 cpio rsync curl wget ca-certificates tcsh unifdef cmake ninja-build mtools \
      build-essential pkg-config python3 python3-dev xz-utils file bsdextrautils device-tree-compiler \
      libssl-dev zlib1g-dev libbsd-dev uuid-dev \
      clang clang-19 lld lld-19 llvm-19 llvm-dev libclang-dev \
 && rm -rf /var/lib/apt/lists/* \
 && for t in xcrun plutil codesign; do ln -s /opt/unixnu-linux/bin/$t /usr/bin/$t; done
