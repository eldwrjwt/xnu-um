# xnu-um development image: Apple-target toolchain (from unixnu-linux) + aarch64 Linux cross
# toolchain + qemu (user and system) + an arm64 Debian kernel for ptrace/seccomp tests + Vulkan (lavapipe).
# unixnu-linux comes from docker/unixnu-linux.Dockerfile. The packages are not fixed to a version.
FROM unixnu-linux:latest
RUN dpkg --add-architecture arm64 && apt-get update && DEBIAN_FRONTEND=noninteractive apt-get install -y --no-install-recommends \
      gcc-aarch64-linux-gnu g++-aarch64-linux-gnu libc6-dev-arm64-cross \
      qemu-user qemu-system-arm qemu-efi-aarch64 cpio xz-utils file bsdextrautils \
      python3-capstone python3-pip \
      libvulkan-dev mesa-vulkan-drivers vulkan-tools glslang-tools spirv-tools \
      gcc g++ make pkg-config ca-certificates \
 && cd /tmp && apt-get download busybox-static:arm64 linux-image-cloud-arm64:arm64 \
 && KPKG=$(apt-cache depends linux-image-cloud-arm64:arm64 | awk '/Depends: linux-image-[0-9]/{print $2}' | head -1) \
 && apt-get download "$KPKG" \
 && mkdir -p /opt/arm64-vm/bb /opt/arm64-vm/k \
 && dpkg-deb -x busybox-static_*arm64.deb /opt/arm64-vm/bb \
 && dpkg-deb -x linux-image-6*.deb /opt/arm64-vm/k \
 && cp /opt/arm64-vm/k/boot/vmlinuz-* /opt/arm64-vm/vmlinuz \
 && rm -rf /tmp/*.deb /var/lib/apt/lists/*
ENV XNU_UM_VM=/opt/arm64-vm UNIXNU_TOOLCHAIN=/opt/unixnu-linux
