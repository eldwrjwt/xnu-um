/*
 * xnu-um arm64: osfmk/arm64/arm64_hypercall.c without a hypervisor (replaces arm64_hypercall.o).
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * UM-COMPONENT: osfmk
 *
 * The VMAPPLE configuration this arm64 build stands on probes Apple's Virtualization.framework hypercalls (`hvc`,
 * UNDEFINED at EL0) for paravirtual ticket locks (lck_init_pv), the boot-session UUID and the mach_absolute_time
 * offset. xnu-um's host is not a hypervisor: every hypercall is unavailable, exactly what the stock file compiles
 * to when APPLEVIRTUALPLATFORM is 0, so the PV lock paths stay off and the kick/wait calls are never reached.
 */
#include "um_a64.h"
#include <kern/hvg_hypercall.h>
#include <kern/debug.h>

bool
hvg_is_hcall_available(__unused hvg_hcall_code_t hcall)
{
	return false;
}

hvg_hcall_return_t
hvg_hcall_get_mabs_offset(__unused uint64_t *mabs_offset)
{
	return HVG_HCALL_UNSUPPORTED;
}

hvg_hcall_return_t
hvg_hcall_get_bootsessionuuid(__unused uuid_string_t uuid)
{
	return HVG_HCALL_UNSUPPORTED;
}

hvg_hcall_return_t
hvg_hcall_trigger_dump(__unused hvg_hcall_vmcore_file_t *vmcore, __unused const hvg_hcall_dump_option_t dump_option)
{
	return HVG_HCALL_UNSUPPORTED;
}

void
hvg_hcall_set_coredump_data(void)
{
}

void
hvg_hc_kick_cpu(__unused unsigned int cpu_id)
{
	panic("xnu-um: hvg_hc_kick_cpu without a hypervisor (hvg_is_hcall_available is false)");
}

void
hvg_hc_wait_for_kick(__unused unsigned int ien)
{
	panic("xnu-um: hvg_hc_wait_for_kick without a hypervisor (hvg_is_hcall_available is false)");
}
