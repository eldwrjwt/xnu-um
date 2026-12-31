# SPDX-License-Identifier: BSD-2-Clause-Patent
# Host GPU backend: executes include/um/dev_gpu.h on host Vulkan (libvulkan.so.1 is dlopen'ed;
# only Vulkan headers are needed at build time, so aarch64 cross builds work too).
CC ?= cc
CFLAGS ?= -O2 -g
CFLAGS += -std=c11 -Wall -Wextra -Werror -fPIC -pthread
OUT ?= build
SRCS = umgpu_core.c umgpu_exec.c umgpu_vk.c
OBJS = $(SRCS:%.c=$(OUT)/%.o)
HDRS = umgpu_backend.h umgpu_internal.h umgpu_vk.h ../display/umdev_env.h ../../../include/um/dev_gpu.h
all: $(OUT)/libumgpu.a
$(OUT)/%.o: %.c $(HDRS)
	@mkdir -p $(OUT)
	$(CC) $(CFLAGS) -c $< -o $@
$(OUT)/libumgpu.a: $(OBJS)
	$(AR) rcs $@ $^
clean:
	rm -rf $(OUT)
.PHONY: all clean
