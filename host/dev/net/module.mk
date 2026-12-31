# SPDX-License-Identifier: BSD-2-Clause-Patent
# net0 backend (include/um/dev_net.h): outbound-only user-mode NAT on libslirp, dlopen'ed at run time only with --net.
# x86_64 only (a static aarch64 host cannot dlopen).
ifeq ($(ARCH),x86_64)
MODULE_SRCS += dev/net/umnet.c dev/net/slirp_dl.c dev/net/net_module.c
MODULE_LDLIBS += -ldl -pthread
endif
