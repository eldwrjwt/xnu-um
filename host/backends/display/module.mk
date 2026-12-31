# SPDX-License-Identifier: BSD-2-Clause-Patent
# display0/input0 backends: included by host/Makefile (paths relative to host/). x86_64 only for now
# (the SDL sink uses dlopen, which a static aarch64 binary cannot do).
ifeq ($(ARCH),x86_64)
MODULE_SRCS += backends/display/display.c backends/display/input.c backends/display/png.c backends/display/edid.c backends/display/inscript.c backends/display/sdl.c backends/display/share.c backends/display/vnc.c \
               backends/display/display_module.c
MODULE_LDLIBS += -ldl -pthread
endif
