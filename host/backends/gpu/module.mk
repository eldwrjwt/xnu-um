# SPDX-License-Identifier: BSD-2-Clause-Patent
# gpu0 backend (host Vulkan via dlopen): included by host/Makefile (paths relative to host/). x86_64 only for now;
# needs backends/display/module.mk (display_module.c provides umdev_env_from_info and the PRESENT sink).
ifeq ($(ARCH),x86_64)
MODULE_SRCS += backends/gpu/umgpu_core.c backends/gpu/umgpu_exec.c backends/gpu/umgpu_vk.c backends/gpu/gpu_module.c
MODULE_LDLIBS += -ldl -pthread
endif
