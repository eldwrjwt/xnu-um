# SPDX-License-Identifier: BSD-2-Clause-Patent
# xnu-um-net: xnu-um-dev plus the libslirp development header (ABI check of host/backends/net/slirp_abi.h) and
# tcpdump (reads the pcap files tests/net writes). The runtime needs only libslirp0, which xnu-um-dev already has.
#   docker build -t xnu-um-net:latest tests/net
FROM xnu-um-dev:latest
USER root
RUN apt-get update && apt-get install -y --no-install-recommends libslirp-dev tcpdump && rm -rf /var/lib/apt/lists/*
