/*
 * xnu-um kernel-smoke: a kext (MH_KEXT_BUNDLE) linked against symbols of the smoke kernel.
 * x86_64 -mkernel code gives: BRANCH (call kernel fn), GOT_LOAD -> ld-made GOT with an external
 * UNSIGNED, external UNSIGNED data pointers, local UNSIGNED rebases.
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#include <um/hostops.h>

extern int smoke_kernel_data;
extern int smoke_kernel_service(int);

static int *volatile kp = &smoke_kernel_data;                 /* external pointer */
static int (*volatile kf)(int) = smoke_kernel_service;        /* external function pointer */
static const char *volatile km = "kext";                      /* local rebase */

static int len(const char *s) { int n = 0; while (s[n]) n++; return n; }

int smoke_kext_main(const struct um_hostops *ops)
{
	static const char msg[] = "  hello from the kext\n";
	ops->console_write(msg, sizeof(msg) - 1);
	/* 4242 + 5*10 + 7*10 + 4 + 1 */
	return smoke_kernel_data + smoke_kernel_service(5) + kf(7) + len(km) + (*kp == 4242);
}
