# SPDX-License-Identifier: BSD-2-Clause-Patent
# Host display + input backends (C11, no external deps; SDL2 is dlopen'ed at runtime).
CC ?= cc
CFLAGS ?= -O2 -g
CFLAGS += -std=c11 -Wall -Wextra -Werror -fPIC -pthread
OUT ?= build
SRCS = display.c input.c png.c edid.c inscript.c sdl.c share.c vnc.c
OBJS = $(SRCS:%.c=$(OUT)/%.o)
all: $(OUT)/libumdisplay.a $(OUT)/umview
$(OUT)/%.o: %.c umdisplay.h umdev_env.h ../../../include/um/dev_display.h ../../../include/um/dev_input.h
	@mkdir -p $(OUT)
	$(CC) $(CFLAGS) -c $< -o $@
$(OUT)/libumdisplay.a: $(OBJS)
	$(AR) rcs $@ $^
# local live viewer (share= socket); Vulkan headers only, libvulkan is dlopen'ed
$(OUT)/umview: umview.c umshare.h ../../../include/um/dev_display.h
	@mkdir -p $(OUT)
	$(CC) $(CFLAGS) $< -ldl -o $@
clean:
	rm -rf $(OUT)
.PHONY: all clean
