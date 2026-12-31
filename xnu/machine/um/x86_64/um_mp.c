/*
 * Copyright (c) 2000-2009 Apple Inc. All rights reserved.
 *
 * @APPLE_OSREFERENCE_LICENSE_HEADER_START@
 *
 * This file contains Original Code and/or Modifications of Original Code
 * as defined in and that are subject to the Apple Public Source License
 * Version 2.0 (the 'License'). You may not use this file except in
 * compliance with the License. The rights granted to you under the License
 * may not be used to create, or enable the creation or redistribution of,
 * unlawful or unlicensed copies of an Apple operating system, or to
 * circumvent, violate, or enable the circumvention or violation of, any
 * terms of an Apple operating system software license agreement.
 *
 * Please obtain a copy of the License at
 * http://www.opensource.apple.com/apsl/ and read it before using this file.
 *
 * The Original Code and all software distributed under the License are
 * distributed on an 'AS IS' basis, WITHOUT WARRANTY OF ANY KIND, EITHER
 * EXPRESS OR IMPLIED, AND APPLE HEREBY DISCLAIMS ALL SUCH WARRANTIES,
 * INCLUDING WITHOUT LIMITATION, ANY WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE, QUIET ENJOYMENT OR NON-INFRINGEMENT.
 * Please see the License for the specific language governing rights and
 * limitations under the License.
 *
 * @APPLE_OSREFERENCE_LICENSE_HEADER_END@
 */
/*
 * xnu-um x86_64: replacement for osfmk/i386/mp_native.c (derived; Apple APSL above).
 * Copyright (c) 2026 xnu-um contributors.
 * Differences: no real-mode bootstrap page (install_real_mode_bootstrap) and no INIT/STARTUP IPIs;
 * a secondary vCPU is a host thread started with ops->cpu_start, entering um_secondary_entry()
 * (um_start.c). IPIs go through the emulated x2APIC (um_cpuregs.c -> ops->cpu_kick).
 * UM-COMPONENT: osfmk
 */
#include "um_pv.h"
#include <mach/vm_types.h>
#include <i386/mp.h>
#include <i386/lapic.h>
#include <i386/machine_routines.h>
#include <i386/cpu_data.h>
#include <i386/pmap.h>
#include <i386/bit_routines.h>
#include "../um_private.h"
#include "um_x86.h"

void i386_cpu_IPI(int cpu);
boolean_t i386_smp_init(int nmi_vector, i386_intr_func_t nmi_handler,
    int ipi_vector, i386_intr_func_t ipi_handler);
void i386_start_cpu(int lapic_id, int cpu_num);
void i386_send_NMI(int cpu);
void handle_pending_TLB_flushes(void);
void NMIPI_enable(boolean_t);
extern void um_secondary_entry(uint32_t cpu, void *arg) __attribute__((noreturn));
extern void pmap_update_interrupt(void);

boolean_t
i386_smp_init(int nmi_vector, i386_intr_func_t nmi_handler, int ipi_vector, i386_intr_func_t ipi_handler)
{
	/* Local APIC? */
	if (!lapic_probe()) {
		return FALSE;
	}

	lapic_init();
	lapic_configure(false);
	lapic_set_intr_func(nmi_vector, nmi_handler);
	lapic_set_intr_func(ipi_vector, ipi_handler);

	/* xnu-um: no real-mode trampoline: APs start in um_secondary_entry */
	return TRUE;
}

void
i386_start_cpu(__unused int lapic_id, int cpu_num)
{
	int64_t r;

	if (cpu_num <= 0 || (uint32_t)cpu_num >= um_ncpus) {
		return;
	}
	r = um_ops->cpu_start((uint32_t)cpu_num, um_secondary_entry, NULL);
	if (r < 0) {
		kprintf("xnu-um: cpu_start(%d) failed: %lld\n", cpu_num, r);
	}
}

static boolean_t NMIPIs_enabled = FALSE;

void
NMIPI_enable(boolean_t enable)
{
	NMIPIs_enabled = enable;
}

void
i386_send_NMI(int cpu)
{
	boolean_t state = ml_set_interrupts_enabled(FALSE);

	if (NMIPIs_enabled == FALSE) {
		i386_cpu_IPI(cpu);
	} else {
		lapic_send_nmi(cpu);
	}
	(void) ml_set_interrupts_enabled(state);
}

void
handle_pending_TLB_flushes(void)
{
	volatile int    *my_word = &current_cpu_datap()->cpu_signals;

	if (i_bit(MP_TLB_FLUSH, my_word) && (pmap_tlb_flush_timeout == FALSE)) {
		i_bit_clear(MP_TLB_FLUSH, my_word);
		pmap_update_interrupt();
	}
}

void
i386_cpu_IPI(int cpu)
{
	lapic_send_ipi(cpu, LAPIC_VECTOR(INTERPROCESSOR));
}
