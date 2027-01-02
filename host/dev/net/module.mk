# SPDX-License-Identifier: BSD-2-Clause-Patent
# net0 (include/um/dev_net.h): the ring device and its link to the NAT helper xnu-um-net, in both host modes and on
# both architectures. The host loads no library for it: libslirp is loaded by the helper (NET_HELPER_SRCS, built by
# host/Makefile as $(B)/xnu-um-net, a dynamic program of its own).
MODULE_SRCS += dev/net/umnet.c dev/net/netpol.c dev/net/net_module.c
MODULE_LDLIBS += -pthread
NET_HELPER_SRCS := dev/net/natmain.c dev/net/natdns.c dev/net/natguard.c dev/net/nataudit.c dev/net/netpol.c \
	dev/net/slirp_dl.c core/sandbox.c
