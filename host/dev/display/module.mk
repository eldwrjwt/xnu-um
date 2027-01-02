# SPDX-License-Identifier: BSD-2-Clause-Patent
# display0/input0 backends: included by host/Makefile (paths relative to host/). x86_64 only
# (the SDL sink uses dlopen, which a static aarch64 binary cannot do).
ifeq ($(ARCH),x86_64)
MODULE_SRCS += dev/display/display.c dev/display/input.c dev/display/png.c dev/display/edid.c dev/display/inscript.c dev/display/sdl.c dev/display/share.c dev/display/vnc.c dev/display/uhp.c \
               dev/display/display_module.c
MODULE_LDLIBS += -ldl -pthread
endif
