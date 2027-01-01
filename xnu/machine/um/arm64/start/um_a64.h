/*
 * xnu-um arm64 machine layer: private declarations of machine/um/arm64.
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#ifndef _UM_A64_H_
#define _UM_A64_H_

#include <stdint.h>
#include <stdbool.h>
#include <um/hostops.h>

#ifdef __cplusplus
extern "C" {
#endif

struct boot_args;

/* um_hostops_pac.c: the host-ops table re-signed for XNU's type-discriminated PAC calls */
const struct um_hostops *um_a64_hostops_resign(const struct um_hostops *ops);

/* um_a64_sysreg.c */
uint32_t um_a64_cpu(void);              /* vCPU of the current thread (0 before the first thread) */
uint64_t um_a64_cntfrq(void);           /* counter frequency (CNTFRQ_EL0) */
uintptr_t um_a64_exception_stack_pointer(void); /* the current CPU's exception stack top (stands in for SP_EL1) */
extern bool um_a64_irq_ready;           /* um_start.c: irq entry registered, irq_poll may be called */

static inline __attribute__((always_inline)) uint64_t
um_a64_cntvct(void)
{
	uint64_t v;
	__asm__ volatile ("isb\n\tmrs %0, CNTVCT_EL0" : "=r" (v) :: "memory");
	return v;
}

/* um_a64_dt.c: the flattened device tree and boot_args a booter would pass */
uint32_t um_a64_build_device_tree(uint8_t *buf, uint32_t cap, uint64_t tc_pa, uint64_t tc_len);
void     um_a64_build_boot_args(struct boot_args *a, void *dt, uint32_t dt_len);

/* um_a64_cswitch.c: sp = sp_top (16-byte aligned), fp = lr = 0, then um_a64_arm_init() (um_start.c) */
void um_a64_boot_on_stack(uintptr_t sp_top) __attribute__((noreturn));
void um_a64_arm_init(void) __attribute__((noreturn));

#ifdef __cplusplus
}
#endif

#endif /* _UM_A64_H_ */
