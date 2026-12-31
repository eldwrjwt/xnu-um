/* Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * as.h: between the parts of the static a64run that take libSystem's place: slibc.c (C library), scxx.cc (C++ library), shost.c (the way to XNU). */
#pragma once
#include "../thr/st.h"
extern char **as_apple;			/* the kernel's strings */
void as_thread_ends(void);		/* runs the destructors of this thread's own C++ data */
int as_vm_map(uint64_t *addr, uint64_t len, uint64_t mask, int flags, int prot);	/* a kern_return_t */
void as_sandbox_rule(bool told);		/* ends a program that must not run here */
void as_bzero(void *p, size_t n);
