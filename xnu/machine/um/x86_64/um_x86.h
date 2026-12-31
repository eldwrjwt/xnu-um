/*
 * xnu-um x86_64: machine-layer private declarations shared by the x86_64/ sources.
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#ifndef _UM_X86_H_
#define _UM_X86_H_

#include <stdint.h>
#include <stdbool.h>
#include <um/hostops.h>

/* per-vCPU virtual privileged state (um_cpuregs.c); indexed by cpu_number() */
struct um_x86_vregs {
	uint32_t um_cpu;
	uint32_t um_in_user;            /* 1 while this vCPU is inside uthread_run */
	uint64_t um_cr0, um_cr2, um_cr3, um_cr4;
	uint64_t um_kernel_gs_base;
	uint64_t um_tsc_deadline;
	uint64_t um_msr_star, um_msr_lstar, um_msr_cstar, um_msr_sfmask;
	uint64_t um_msr_tsc_aux, um_msr_pat, um_msr_misc;
	uint16_t um_tr, um_ldt;
};

extern struct um_x86_vregs um_x86_vregs[UM_MAX_CPUS];
extern bool um_x86_early_cpu_ready;     /* %gs base points at this vCPU's cpu_data_t */

void um_x86_cpuregs_init(uint32_t cpu);
void um_x86_set_gsbase(uint64_t base);     /* kernel %gs base of the calling vCPU */
void um_x86_tsc_deadline_arm(uint64_t tsc_deadline);   /* um_rtclock.c */

/* um_intr.c */
void um_preempt_point(void);
extern uint64_t um_irq_count[UM_MAX_CPUS];

/* um_cpuid.c: the kernel's virtual cpuid (um_cpuid_core.h) */
void um_x86_cpuid_init(uint32_t ncpus, uint32_t tsc_khz, uint32_t bus_khz);
void um_x86_cpuid(uint32_t leaf, uint32_t subleaf, uint32_t r[4]);
void um_x86_cpuid_regs(uint32_t *data);             /* cpuid.h cpuid() */
void um_x86_do_cpuid(uint32_t selector, uint32_t *data);  /* cpuid.h do_cpuid() */

#endif /* _UM_X86_H_ */
