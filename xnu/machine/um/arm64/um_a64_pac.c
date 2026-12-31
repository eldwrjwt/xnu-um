/*
 * xnu-um arm64: the PAC key helpers of osfmk/arm64/machine_routines_asm.s.
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * UM-COMPONENT: osfmk
 *
 * On bare metal XNU loads per-task JOP/ROP keys (APIAKey/APIBKey, EL1 registers) on every context switch. Under
 * xnu-um the kernel runs in a Linux process whose keys the host owns (qemu-user: the process keys; a real kernel:
 * keys disabled, auth fixups written raw), so the "pids" only label tasks and are never loaded into a key
 * register: one value for arm64e processes, another for the rest, as the stock code expects them to differ.
 * ml_pac_safe_interrupts_*: the soft interrupt mask, in DAIF format (um_pv_a64.h).
 */
#include "um_a64.h"
#include <mach/mach_types.h>
#include <arm/machine_routines.h>
#include <arm64/proc_reg.h>
#include "um_pv_a64.h"

#define UM_A64_JOP_PID_DEFAULT    0x0ull
#define UM_A64_ROP_PID_DEFAULT    0x0ull
#define UM_A64_JOP_PID_NON_ARM64E 0x1ull

uint64_t
ml_default_rop_pid(void)
{
	return UM_A64_ROP_PID_DEFAULT;
}

uint64_t
ml_default_jop_pid(void)
{
	return UM_A64_JOP_PID_DEFAULT;
}

uint64_t ml_non_arm64e_user_jop_pid(void);
uint64_t
ml_non_arm64e_user_jop_pid(void)
{
	return UM_A64_JOP_PID_NON_ARM64E;
}

uint64_t ml_pac_safe_interrupts_disable(void);
uint64_t
ml_pac_safe_interrupts_disable(void)
{
	uint64_t daif = um_a64_daif_rd();

	if ((daif & DAIF_STANDARD_DISABLE) != DAIF_STANDARD_DISABLE) {
		um_a64_daif_set(DAIFSC_STANDARD_DISABLE);
	}
	return daif;
}

void ml_pac_safe_interrupts_restore(uint64_t intr);
void
ml_pac_safe_interrupts_restore(uint64_t intr)
{
	um_a64_daif_wr(intr);
}
