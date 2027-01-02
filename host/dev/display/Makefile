# SPDX-License-Identifier: BSD-2-Clause-Patent
# Host display + input backends (C11, no external deps; SDL2 is dlopen'ed at runtime).
CC ?= cc
CFLAGS ?= -O2 -g
CFLAGS += -std=c11 -Wall -Wextra -Werror -fPIC -pthread -I../../core
OUT ?= build
SRCS = display.c input.c png.c edid.c inscript.c sdl.c share.c vnc.c uhp.c
OBJS = $(SRCS:%.c=$(OUT)/%.o)
all: $(OUT)/libumdisplay.a $(OUT)/umview
HDRS = umdisplay.h umdev_env.h umshare.h umsdl.h ../../../include/um/dev_display.h ../../../include/um/dev_input.h \
       ../../../include/um/picture.h third_party/uhp/uhp_v1.h ../../core/um_falloc.h
$(OUT)/%.o: %.c $(HDRS)
	@mkdir -p $(OUT)
	$(CC) $(CFLAGS) -c $< -o $@
$(OUT)/libumdisplay.a: $(OBJS)
	$(AR) rcs $@ $^
# local live viewer (share= socket); Vulkan headers only, SDL2 ABI subset in umsdl.h; libvulkan, libSDL2 dlopen'ed
$(OUT)/umview: umview.c umshare.h umsdl.h ../../../include/um/dev_display.h
	@mkdir -p $(OUT)
	$(CC) $(CFLAGS) $< -ldl -o $@
clean:
	rm -rf $(OUT)
.PHONY: all clean
