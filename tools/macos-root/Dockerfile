# SPDX-License-Identifier: BSD-2-Clause-Patent
# xnu-um-rootfs: xnu-um-dev + archive tools for turning a macOS installer into a hostfs export.
# Build: docker build -t xnu-um-rootfs -f tools/macos-root/Dockerfile tools/macos-root
FROM xnu-um-dev:latest
USER root
RUN apt-get update && apt-get install -y --no-install-recommends \
        7zip lzfse liblzfse1 liblzfse-dev libarchive-tools unzip xz-utils bzip2 cpio file attr \
        python3-cryptography python3-lxml
