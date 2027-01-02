# SPDX-License-Identifier: BSD-2-Clause-Patent
# tests/net: unit + loopback tests of host/dev/net. Run inside xnu-um-net (tests/net/Dockerfile):
#   docker run --rm -u $(id -u):$(id -g) -v $WORK:/k -w "/k/${R##*/}/tests/net" \
#       xnu-um-net:latest make OUT=/k/scratch/net/tests test
# test-net needs only libslirp0 (also in xnu-um-dev); abi-check needs libslirp-dev and is skipped without its header,
# unless XNU_UM_TEST_ALL=1 (tools/ci/unit.sh on GitHub). `make test OFFLINE=1` skips the checks that need the Internet
# (DNS lookup, TCP to www.example.com).
CC ?= cc
OUT ?= build
NET := ../../host/dev/net
CFLAGS := -std=c11 -O2 -g -Wall -Wextra -Werror -pthread -I../../include -I$(NET)
SRCS := test_net.c $(NET)/umnet.c $(NET)/slirp_dl.c
H := \#
ABI := $(if $(filter 1,$(XNU_UM_TEST_ALL)),yes,$(shell printf '$(H)if !__has_include(<slirp/libslirp.h>)\n$(H)error\n$(H)endif\n' | \
	$(CC) $(CFLAGS) -E -x c - > /dev/null 2>&1 && echo yes))
all: $(OUT)/test-net $(if $(ABI),$(OUT)/abi-check)
$(OUT)/test-net: $(SRCS) $(NET)/umnet.h $(NET)/slirp_abi.h ../../include/um/dev_net.h
	@mkdir -p $(OUT)
	$(CC) $(CFLAGS) -o $@ $(SRCS) -ldl
$(OUT)/abi-check: abi_check.c $(NET)/slirp_abi.h
	@mkdir -p $(OUT)
	$(CC) $(CFLAGS) -o $@ abi_check.c -lslirp
test: all
	$(if $(ABI),$(OUT)/abi-check,@echo 'abi-check: skipped: needs libslirp-dev')
	$(OUT)/test-net -p $(OUT)/test-net.pcap $(if $(OFFLINE),-n)
	tcpdump -nn -e -r $(OUT)/test-net.pcap 2>/dev/null | head -60
.PHONY: all test
