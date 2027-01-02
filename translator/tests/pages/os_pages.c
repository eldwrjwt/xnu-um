/* Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * bare/os.h on host.c's services: the instruction self-check of bare/insn.c as a program for host.c. */
#pragma clang diagnostic ignored "-Wunused-function"
#include "rt.h"
#include "os.h"
#include "serv.h"

static uint8_t stacks[MAX_THREADS][0x10000] __attribute__((aligned(16)));

void os_puts(const char *s) { rt_puts(s); }

void os_threads(int n, void (*fn)(int))
{
	for (int i = 0; i < n; i++)
		sys3(SERV_THREAD, (long)fn, i, (long)(stacks[i] + sizeof stacks[i]));
	sys3(SERV_JOIN, 0, 0, 0);
}

__attribute__((noreturn, used)) void cmain(uint64_t *sp)
{
	(void)sp;
	rt_exit(selfcheck());
}
RT_START;
