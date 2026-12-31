/*
 * xnu-um arm64: the thread-pointer and stack parts of osfmk/arm64/cswitch.s that the boot path needs.
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * UM-COMPONENT: osfmk
 *
 * current_thread() on xnu-um arm64 (P-A64-TLS1, xnu/patches/um/arm64-current-thread-tls-slot.patch) is
 *     mrs Xd, TPIDR_EL0 ; ldr Xd, [Xd, #UM_A64_TLS_KTHREAD]
 * a slot in the static TLS of the vCPU's host thread (host/runtime main.c um_a64_kthread). TPIDR_EL0 itself is
 * the host's thread pointer and is never written by the kernel. machine_set_current_thread() stores the slot with
 * the soft interrupt mask set: an interrupt between reading TPIDR_EL0 and the store could preempt the thread
 * and resume it on another vCPU, whose slot it would then overwrite. (The host rewinds an interrupted ldr of the
 * pair to its mrs, so readers are safe at any instruction.)
 */
/*
 * include/um/hostops.h and the osfmk/arm/cpu_data.h patch both define UM_A64_TLS_KTHREAD (plain 16). This TU
 * includes both, and any difference between the two definitions is a hard error here, not a warning.
 */
#pragma clang diagnostic error "-Wmacro-redefined"
#include "um_a64.h"
#include <mach/mach_types.h>
#include <kern/thread.h>
#include <arm/cpu_data.h>
#include <arm/cpu_data_internal.h>
#include "../um_private.h"

void
machine_set_current_thread(thread_t thread)
{
	bool en = um_irq_set_enabled(false);
	uint64_t tp;

	__asm__ volatile ("mrs %0, TPIDR_EL0" : "=r" (tp));
	*(thread_t volatile *)(uintptr_t)(tp + UM_A64_TLS_KTHREAD) = thread;
	/* set_thread_registers: CPU_ACTIVE_THREAD of the thread's cpu data (TPIDRRO_EL0 / CONTEXTIDR_EL1 are
	   user state or debug only under xnu-um) */
	if (thread->machine.CpuDatap != NULL) {
		thread->machine.CpuDatap->cpu_active_thread = thread;
	}
	(void)um_irq_set_enabled(en);
}

/* sp = x0, no frame record, then um_a64_arm_init() (direct branch: no function pointer to authenticate) */
__asm__ (
	".text\n"
	".globl _um_a64_boot_on_stack\n"
	".p2align 2\n"
	"_um_a64_boot_on_stack:\n"
	"	hint #34\n"
	"	and x0, x0, #~15\n"
	"	mov sp, x0\n"
	"	mov x29, xzr\n"
	"	mov x30, xzr\n"
	"	bl _um_a64_arm_init\n"
	"	brk #0x5501\n");
