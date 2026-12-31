/* Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent */
#pragma once
#include <stdint.h>

/* Back from libpthread's priority to the flags the kernel gave it (pthread_workqueue.c, workq_setup_and_run) */
static uint32_t up_flags(unsigned long pp)
{
	uint32_t f = 0x00040000, q = (uint32_t)pp >> 8 & 0x3f;	/* WQ_FLAG_THREAD_NEWSPI; one bit for each class */
	if (pp & 0x04000000)		/* _PTHREAD_PRIORITY_FALLBACK_FLAG: libpthread writes 0x040008ff for a thread outside the classes, so the class bits must not be read */
		return f | 0x00800000;
	if (pp & 0x02000000)		/* _PTHREAD_PRIORITY_EVENT_MANAGER_FLAG */
		return f | 0x00100000;
	if (pp & 0x80000000)		/* overcommit */
		f |= 0x00010000;
	if (pp & 0x08000000)		/* cooperative */
		f |= 0x01000000;
	return q ? f | 0x4000 | (uint32_t)__builtin_ctz(q) + 1 : f | 0x00800000;	/* _PRIO_QOS and the class, or _OUTSIDEQOS */
}
