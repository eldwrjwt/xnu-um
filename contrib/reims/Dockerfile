# The build image of contrib/reims (build.sh image): reims-vgpu's library, the device program and upstream's tests.
# It starts from xnu-um-dev, the image the guest's container runs in (QUICKSTART.md, section 2): the PCI slot gives
# the device program that container's library folders, so the program is built against the same C library, Vulkan
# loader and Mesa drivers it later runs with, and the test step tests that same lavapipe.
# Added: what reims-vgpu's CI installs for a library build on Linux (its LIBRARY_APT: SDL3's video headers and CMake,
# which the window crate builds SDL with), git, curl, xz and zstd for the fetch step.
# Rust is not in the image: build.sh fetch installs the toolchain reims-vgpu's rust-toolchain.toml names into WORK.
# The packages are not fixed to a version, as in the tree's other images.
# SPDX-License-Identifier: BSD-2-Clause-Patent
FROM xnu-um-dev:latest
RUN apt-get update && DEBIAN_FRONTEND=noninteractive apt-get install -y --no-install-recommends \
      ca-certificates curl git xz-utils zstd file python3 build-essential pkg-config \
      cmake clang libx11-dev libxext-dev libxrandr-dev libxcursor-dev libxi-dev libxfixes-dev \
      libxss-dev libxtst-dev libxkbcommon-dev libwayland-dev libwayland-bin libdecor-0-dev libegl-dev \
      libgl-dev libdrm-dev libgbm-dev libdbus-1-dev libudev-dev \
      mesa-vulkan-drivers libvulkan1 libvulkan-dev vulkan-tools \
 && apt-get clean
