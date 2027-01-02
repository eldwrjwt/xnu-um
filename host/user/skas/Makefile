# SPDX-License-Identifier: BSD-2-Clause-Patent
# xnu-um SKAS engine. Builds $(BUILD)/libumskas.a for the host arch (x86_64 primary).
#   make            (inside xnu-um-dev: docker run ... -w "/k/${R##*/}/host/user/skas" xnu-um-dev make; $R = the tree)
ARCH  ?= $(shell uname -m)
BUILD ?= $(CURDIR)/build/$(ARCH)
CC    ?= cc
CFLAGS ?= -O2 -g
CFLAGS += -std=c11 -Wall -Wextra -Werror -D_GNU_SOURCE -fPIC -pthread -I../../../include -I. -Ix86_64 -I../sysrw -I../fast -I../../core -I../../cpu -I../../arch
LIB = $(BUILD)/libumskas.a

ifeq ($(ARCH),x86_64)
# alone.c: stand-ins for the rest of the host; module.mk does not name it, so it never gets into xnu-um
SRCS = x86_64/skas_x86_64.c alone.c
ASMS = x86_64/stub.S
else
$(error SKAS backend for $(ARCH) is not implemented yet (see arm64/NOTES.md))
endif
OBJS = $(SRCS:%.c=$(BUILD)/%.o) $(ASMS:%.S=$(BUILD)/%.o)
# `make test`: the same engine plus the TEST ONLY hooks (UM_SKAS_TEST_HOOKS), for tests/skas only; xnu-um
# (host/user/skas/module.mk) never defines it
TLIB = $(BUILD)/libumskas-test.a
TOBJS = $(SRCS:%.c=$(BUILD)/test/%.o) $(BUILD)/x86_64/stub.o

all: $(LIB)
test: $(TLIB)
$(BUILD)/test/%.o: %.c um_skas.h x86_64/stub_layout.h ../../../include/um/hostops.h
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -DUM_SKAS_TEST_HOOKS -MMD -MP -MF $(@:.o=.d) -c $< -o $@
$(BUILD)/%.o: %.c um_skas.h x86_64/stub_layout.h ../../../include/um/hostops.h
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -MMD -MP -MF $(@:.o=.d) -c $< -o $@
$(BUILD)/%.o: %.S x86_64/stub_layout.h
	@mkdir -p $(dir $@)
	$(CC) -Ix86_64 -I../sysrw -MMD -MP -MF $(@:.o=.d) -c $< -o $@
$(LIB): $(OBJS)
	ar rcs $@ $^
$(TLIB): $(TOBJS)
	ar rcs $@ $^
clean:
	rm -rf $(BUILD)
# dependency files from -MMD: any header a .c or .S includes (the lists above are a floor, not the full set)
-include $(OBJS:.o=.d) $(TOBJS:.o=.d)
.PHONY: all test clean
