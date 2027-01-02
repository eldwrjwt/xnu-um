/* Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * Between cpu.c and the parts of it that only some systems have: half.c and signals.c. */
#ifndef UM_CPU_INT_H
#define UM_CPU_INT_H
#include <stdatomic.h>
#include <stdint.h>
#include <um/hostops.h>

/* a function the kernel gave us, without its pointer signature (arm64e); the type stays, with UM_HCALL */
#define kernel_fn(fn) ((__typeof__(fn))(uintptr_t)um_pac_strip((uint64_t)(uintptr_t)(fn)))

/* half.c */
extern _Atomic uint64_t um_kb_threads, um_kb_exits;    /* cpu.c: started, ended */
int UM_HCALL um_kb_thread_create(void (UM_HCALL *fn)(void *), void *arg);
void UM_HCALL um_thread_use(uint64_t u[4]);

/* signals.c */
int um_signals_init(void);                 /* before the first vCPU; 0 */
void um_thread_state(uint32_t cpu, int tid);   /* what the system says of a vCPU's thread, to stderr */
#endif
