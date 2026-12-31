# SPDX-License-Identifier: BSD-2-Clause-Patent
# xnu-um-metal: build image for the metal agent's host-side shader translators (drivers/UMMetal/DESIGN.md, M0/M3).
# FROM the shared dev image (clang-19, llvm-19-dev with a shared libLLVM, cmake, ninja, libvulkan-dev, spirv-tools,
# lavapipe). Adds only:
#   - rustup (Debian package) + the toolchain metal2vulkan pins in its rust-toolchain.toml (nightly-2026-11-03),
#     installed system-wide under /opt (read-only for the calling user; per-build CARGO_HOME lives in scratch);
#   - libclang-rt-19-dev (sanitizer runtimes for the ASan/UBSan helper builds).
# This image has network only while it is built (apt, rustup). Source trees are fetched separately at pinned commits
# (scratch/metal/PINS.txt) and every build of them runs with `docker run --network=none`, offline.
# Build (through bootslot): XNU_UM_JOB_MB=3072 tools/bootslot.sh env DOCKER_BUILDKIT=0 docker build --memory=3072m \
#     --memory-swap=3072m -t xnu-um-metal:latest drivers/UMMetal/image
FROM xnu-um-dev:latest
ENV RUSTUP_HOME=/opt/rustup CARGO_HOME=/opt/cargo PATH=/opt/cargo/bin:$PATH
RUN apt-get update \
 && DEBIAN_FRONTEND=noninteractive apt-get install -y --no-install-recommends rustup libclang-rt-19-dev \
 && rm -rf /var/lib/apt/lists/*
RUN mkdir -p /opt/cargo \
 && rustup set profile minimal \
 && rustup toolchain install nightly-2026-11-03 \
 && rustup default nightly-2026-11-03 \
 && chmod -R a+rX /opt/rustup /opt/cargo \
 && rustc --version && cargo --version
