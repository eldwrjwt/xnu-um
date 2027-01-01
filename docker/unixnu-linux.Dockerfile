# SPDX-License-Identifier: BSD-2-Clause-Patent
# unixnu-linux: Debian with the Apple-target toolchain that UniXNU's own script builds. xnu-um-dev (docker/Dockerfile)
# starts from it. Nothing of UniXNU is copied into this repository: the build context is UniXNU's folder scripts/.
#
#   git clone https://github.com/UniXNU/UniXNU "$WORK/UniXNU"
#   git -C "$WORK/UniXNU" checkout 733ec93c4b6e41e9b08eef71c7062a9f4758418f
#   docker build -t unixnu-linux -f docker/unixnu-linux.Dockerfile "$WORK/UniXNU/scripts"
#
# The build needs network: Debian packages, and the sources that setup-toolchain.py fetches. It compiles clang.
# The base image is fixed by its digest, the Debian packages are not fixed, and the compiled tools hold build paths. So
# two builds do not give byte-identical images.
FROM debian@sha256:db311a288aef4e4e0a3c2c1de9a948150774c7a16ac449fc117c899faff8902c
ENV DEBIAN_FRONTEND=noninteractive
RUN apt-get update && apt-get install -y python3 sudo git ca-certificates && rm -rf /var/lib/apt/lists/*
COPY linux /opt/unixnu-setup/linux
# -j: compile jobs
RUN python3 /opt/unixnu-setup/linux/setup-toolchain.py -j 12 /opt/unixnu-linux \
 && python3 /opt/unixnu-setup/linux/setup-toolchain.py --check /opt/unixnu-linux
WORKDIR /w
