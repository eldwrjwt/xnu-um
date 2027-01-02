/* Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * x86_64: where kernel code finds the pointer to its CPU's own data: %gs:UM_THIS_CPU, for C and assembler.
 *
 * 0: gs is the kernel's. The hostop cpu_set_base sets its base to that data, whose first word is a pointer to itself.
 * UM_GS_IS_TAKEN, for a host on Windows: gs belongs to the system at all times. cpu_set_base stores the pointer in a word
 * of the thread that the system leaves to programs. A kernel is built for one of the two. */
#ifndef UM_THISCPU_H
#define UM_THISCPU_H
#define UM_THIS_CPU_SLOT 0x1660
#ifdef UM_GS_IS_TAKEN
#define UM_THIS_CPU UM_THIS_CPU_SLOT
#else
#define UM_THIS_CPU 0
#endif
#endif
