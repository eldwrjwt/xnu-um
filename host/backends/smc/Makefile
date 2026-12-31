# SPDX-License-Identifier: BSD-2-Clause-Patent
# Unit test of the SMC key table (smc.c), native: make -C host/backends/smc test [B=<build dir>]
# It makes its own random key files (never the user's) in a fresh directory under $(TMPROOT).
CC ?= gcc
B ?= $(abspath ../../../../scratch/smc/build)
TMPROOT ?= $(abspath ../../../../scratch/smc/test)
CFLAGS := -std=c11 -O2 -g -Wall -Wextra -Werror -fno-strict-aliasing -I. -I../../../include
$(B)/test-smc: test_smc.c smc.c smc.h
	@mkdir -p $(B)
	$(CC) $(CFLAGS) -o $@.tmp test_smc.c smc.c && mv -f $@.tmp $@
test: $(B)/test-smc
	@mkdir -p $(TMPROOT)
	$(B)/test-smc $$(mktemp -d $(TMPROOT)/t.XXXXXX)
.PHONY: test
