# SPDX-License-Identifier: BSD-2-Clause-Patent
# metal backend: the gpu backend's MTL slot hooks (P-MTL6, found by gpu_module.c through a weak reference) and the
# xnu-um-metald launcher, linked into xnu-um. Paths relative to host/. The helper executable itself (xnu-um-metald)
# and its translator directory (m2v/) are built separately by backends/metal/Makefile, never linked into xnu-um.
# P-G8: the hooks give the helper the GPU window memfd only and refuse MTL slots outside the window.
ifeq ($(ARCH),x86_64)
MODULE_SRCS += backends/metal/umtl_gpuhook.c backends/metal/umtl_launch.c
endif
