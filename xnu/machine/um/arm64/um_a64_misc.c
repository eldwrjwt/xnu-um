/*
 * xnu-um arm64: small routines of osfmk/arm64/*.s (locore.s, machine_routines_asm.s) that the EL0 kernel needs in C.
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * UM-COMPONENT: osfmk
 */
#include "um_a64.h"
#include <mach/mach_types.h>
#include <arm/machine_routines.h>

/*
 * locore.s, !XNU_MONITOR: a plain return. (The PPL variant leaves the PPL first; xnu-um has no PPL.) panic()
 * then traps to the debugger itself.
 */
void
ml_panic_trap_to_debugger(__unused const char *panic_format_str, __unused va_list *panic_args,
    __unused unsigned int reason, __unused void *ctx, __unused uint64_t panic_options_mask,
    __unused unsigned long panic_caller, __unused const char *panic_initiator)
{
}
