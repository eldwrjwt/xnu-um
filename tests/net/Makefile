# SPDX-License-Identifier: BSD-2-Clause-Patent
# tests/net: unit + loopback tests of host/dev/net (the net0 device and its NAT helper xnu-um-net). Run inside
# xnu-um-net (tests/net/Dockerfile), with its own namespaces allowed and no network:
#   tools/drun.sh --name NAME --security-opt seccomp=unconfined -u $(id -u):$(id -g) -v $WORK:/k \
#       -w "/k/${R##*/}/tests/net" xnu-um-net:latest make OUT=/k/scratch/net/tests test
# test-net needs only libslirp0 (also in xnu-um-dev); abi-check needs libslirp-dev and is skipped without its header,
# unless XNU_UM_TEST_ALL=1 (tools/ci/unit.sh on GitHub). Without the namespaces (docker's default seccomp profile)
# the checks against the test's own servers are skipped. check-fast compiles the device's host side as the fast-mode
# host does (-include ipsync.h), without linking.
CC ?= cc
OUT ?= build
HOST := ../../host
NET := $(HOST)/dev/net
CFLAGS := -std=c11 -O2 -g -Wall -Wextra -Werror -pthread -I../../include -I$(NET) -I$(HOST)/core
SRCS := test_net.c $(NET)/umnet.c $(NET)/netpol.c $(NET)/natdns.c $(NET)/nataudit.c \
	$(HOST)/core/helper.c
HELPER_SRCS := $(NET)/natmain.c $(NET)/natdns.c $(NET)/natguard.c $(NET)/nataudit.c $(NET)/netpol.c $(NET)/slirp_dl.c \
	$(HOST)/core/sandbox.c
HDRS := $(wildcard $(NET)/*.h) $(HOST)/core/um_helper.h ../../include/um/dev_net.h
H := \#
ABI := $(if $(filter 1,$(XNU_UM_TEST_ALL)),yes,$(shell printf '$(H)if !__has_include(<slirp/libslirp.h>)\n$(H)error\n$(H)endif\n' | \
	$(CC) $(CFLAGS) -E -x c - > /dev/null 2>&1 && echo yes))
all: $(OUT)/test-net $(OUT)/xnu-um-net $(if $(ABI),$(OUT)/abi-check)
$(OUT)/test-net: $(SRCS) $(HDRS)
	@mkdir -p $(OUT)
	$(CC) $(CFLAGS) -I$(HOST) -o $@ $(SRCS)
$(OUT)/xnu-um-net: $(HELPER_SRCS) $(HDRS) $(NET)/natguard.list
	@mkdir -p $(OUT)
	$(CC) $(CFLAGS) -I$(HOST) -Wl,--dynamic-list=$(NET)/natguard.list -o $@ $(HELPER_SRCS) -ldl
$(OUT)/abi-check: abi_check.c $(NET)/slirp_abi.h
	@mkdir -p $(OUT)
	$(CC) $(CFLAGS) -o $@ abi_check.c -lslirp
check-fast: $(HDRS)
	@mkdir -p $(OUT)/fast
	for s in umnet.c netpol.c net_module.c; do \
	  $(CC) $(CFLAGS) -DUM_FAST=1 -fPIC -I$(HOST) -I$(HOST)/user/fast -include $(HOST)/user/fast/ipsync.h \
	    -c $(NET)/$$s -o $(OUT)/fast/$$s.o || exit 1; done
	@if nm -u $(OUT)/fast/*.o | grep -E ' U (pthread_(cond|mutex|rwlock|once)|sem_|dlopen|getaddrinfo)'; then \
	  echo "check-fast: the host side calls what the fast host must not" >&2; exit 1; fi
	@echo "check-fast: ok"
test: all check-fast
	$(if $(ABI),$(OUT)/abi-check,@echo 'abi-check: skipped: needs libslirp-dev')
	$(OUT)/test-net -H $(abspath $(OUT))/xnu-um-net -d $(abspath $(OUT)) -p $(OUT)/test-net.pcap
	tcpdump -nn -e -r $(OUT)/test-net.pcap 2>/dev/null | head -60
.PHONY: all test check-fast
