# SPDX-License-Identifier: BSD-2-Clause-Patent
# Included by host/Makefile (paths relative to host/). x86_64 only for now; arm64 is planned.
ifeq ($(ARCH),x86_64)
MODULE_SRCS += skas/x86_64/skas_x86_64.c skas/x86_64/stub.S skas/skas_module.c
MODULE_LDLIBS += -pthread
endif
