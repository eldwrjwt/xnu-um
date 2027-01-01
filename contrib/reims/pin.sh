# The versions contrib/reims builds, read by build.sh, build-lib.sh and build-kext.sh (sourced, not run).
# SPDX-License-Identifier: BSD-2-Clause-Patent
# reims-vgpu: the commit the patches are made against. Its Cargo.toml and Cargo.lock name metal2vulkan's commit
# (aed52cacd276d50425f59c27103260f88891e4c0) and its rust-toolchain.toml the Rust toolchain (nightly-2026-11-03).
REIMS_URL=https://github.com/steelbrain/reims-vgpu
REIMS_PIN=82ac423497362f693b935d07a740ce1fcd732121
# cargo-nextest, for the tests only: the version upstream's CI names, its release tarball's sha256.
NEXTEST_VERSION=0.9.151
NEXTEST_SHA256=1d4ce302b820c41f4b89c5fb9bce45f0f0c94882c1cf08fc360caf08be6e7df4
