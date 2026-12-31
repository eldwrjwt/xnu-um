/* Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * The few system services the self-check needs, for Darwin (raw svc) and Linux (libc, for the QEMU comparison). */
#ifndef XLAT_OS_H
#define XLAT_OS_H
#include <stddef.h>
#include <stdint.h>
#define MAX_THREADS 8
void os_puts(const char *s);			/* one write call */
void os_threads(int n, void (*fn)(int id));	/* run fn on n threads and wait for all */
extern const char *edge_only;		/* print every result of this one edge case */
int selfcheck(void);				/* insn.c: 0 = all right */
#endif
