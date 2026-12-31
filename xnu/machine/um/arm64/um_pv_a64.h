/*
 * xnu-um arm64: paravirtual prelude for wrapped stock XNU arm64 sources (um_w_*.c).
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 *
 * The arm64 kernel runs at EL0 inside a Linux process, where every EL1 system register access is UNDEFINED
 * (SIGILL). Stock XNU C code reaches system registers through four spellings, all with a string-literal register
 * name: __builtin_arm_rsr/rsr64/wsr/wsr64 and the MRS()/MSR() macros of arm64/proc_reg.h. A wrapper TU includes
 * this header first and then the unmodified stock source; every such access becomes um_a64_sr_rd/um_a64_sr_wr:
 *   - registers EL0 may use (CNTVCT_EL0, CNTFRQ_EL0, ID registers Linux emulates) are read for real;
 *   - DAIF / DAIFSet / DAIFClr are the soft interrupt mask (um_cpu_shared.irq_enabled);
 *   - TPIDR_EL0 is the vCPU host thread's TLS pointer and TPIDRRO_EL0 is read-only at EL0: kernel writes of
 *     either are dropped (the user values live in the user thread state the host loads), kernel reads give 0;
 *   - MPIDR_EL1 is the vCPU index, ISR_EL1 the host's pending lines, the virtual timer is the host timer;
 *   - everything else is a soft register (writes kept, reads return the last write or a fixed reset value)
 *     or, when not known, a fatal error naming the register (found at its first execution, never silently 0).
 * The register name is a literal at every expansion, so the __builtin_strcmp chains below fold at compile time
 * (clang constant-evaluates builtin calls on literals) to one call or one inline access per site.
 * Inline asm spelling the instruction directly is not caught: privscan reports any that remain in a wrapper.
 */
#ifndef _UM_PV_A64_H_
#define _UM_PV_A64_H_

#include <stdint.h>
#include "um_a64.h"
#include <arm64/proc_reg.h>     /* before the stock source: its MRS/MSR definitions are replaced below */

#ifdef __cplusplus
extern "C" {
#endif
uint64_t um_a64_sr_rd(const char *reg);                 /* um_a64_sysreg.c: soft / emulated registers */
void     um_a64_sr_wr(const char *reg, uint64_t val);
uint64_t um_a64_daif_rd(void);                          /* DAIF_DEBUGF | (masked ? DAIF_STANDARD_DISABLE : 0) */
void     um_a64_daif_set(uint64_t daifsc);              /* msr DAIFSet, #imm (DAIFSC_* bits) */
void     um_a64_daif_clr(uint64_t daifsc);              /* msr DAIFClr, #imm */
void     um_a64_daif_wr(uint64_t daif);                 /* msr DAIF, x (DAIF_* bits) */
#ifdef __cplusplus
}
#endif

#define UM_A64_SREQ(a, b) (__builtin_strcmp((a), (b)) == 0)

/* the counter is EL0-readable (CNTKCTL_EL1.EL0VCTEN, which Linux sets): read inline (um_a64_cntvct), it is hot */
#define UM_A64_RSR(r) \
	(UM_A64_SREQ(r, "DAIF") || UM_A64_SREQ(r, "daif") ? um_a64_daif_rd() : \
	 UM_A64_SREQ(r, "CNTVCT_EL0") || UM_A64_SREQ(r, "CNTVCTSS_EL0") || UM_A64_SREQ(r, "S3_4_C15_C11_7") || \
	 UM_A64_SREQ(r, "S3_4_C15_C10_6") ? um_a64_cntvct() : \
	 um_a64_sr_rd(r))

#define UM_A64_WSR(r, v) \
	(UM_A64_SREQ(r, "DAIFSet") ? um_a64_daif_set((uint64_t)(v)) : \
	 UM_A64_SREQ(r, "DAIFClr") ? um_a64_daif_clr((uint64_t)(v)) : \
	 UM_A64_SREQ(r, "DAIF") || UM_A64_SREQ(r, "daif") ? um_a64_daif_wr((uint64_t)(v)) : \
	 um_a64_sr_wr(r, (uint64_t)(v)))

#define __builtin_arm_rsr(r)        ((uint32_t)UM_A64_RSR(r))
#define __builtin_arm_rsr64(r)      ((uint64_t)UM_A64_RSR(r))
#define __builtin_arm_rsrp(r)       ((void *)(uintptr_t)UM_A64_RSR(r))
#define __builtin_arm_wsr(r, v)     UM_A64_WSR(r, v)
#define __builtin_arm_wsr64(r, v)   UM_A64_WSR(r, v)
#define __builtin_arm_wsrp(r, v)    UM_A64_WSR(r, (uintptr_t)(v))

#undef MRS
#undef MSR
#define MRS(dest, reg)  ((dest) = UM_A64_RSR(reg))
#define MSR(reg, src)   UM_A64_WSR(reg, src)

#endif /* _UM_PV_A64_H_ */
