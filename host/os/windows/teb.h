/* Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * Words of a thread that assembler code reaches without a register: slots of TlsAlloc, which lie in the thread's own
 * block of Windows at gs:0x1480, 64 of them. context.c takes these numbers when the program starts. For C and
 * assembler. */
#ifndef UM_TEB_H
#define UM_TEB_H
#include <um/thiscpu.h>
#define TEB_SLOT(n) (0x1480 + 8 * (n))
#define SLOT_V0 52              /* a redirected thread on its way into a trampoline: [rsp] and the values above it */
#define SLOT_V1 53
#define SLOT_V2 54
#define SLOT_V3 55
#define SLOT_HST_TOP 56         /* address of um_hst_top, of um_hst_depth */
#define SLOT_HST_DEPTH 57
#define SLOT_THIS_CPU 60        /* um/thiscpu.h */
#endif
