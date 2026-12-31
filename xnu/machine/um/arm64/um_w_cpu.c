/*
 * xnu-um arm64 wrapper TU: unmodified xnu-12377.121.6 osfmk/arm64/cpu.c compiled with the paravirtual prelude
 * um_pv_a64.h (ISR_EL1 -> host pending lines, DAIF -> soft interrupt mask). Replaces cpu.o.
 * exception_stack_pointer() (arm/cpu_data.h) reads SP_EL1 with `msr SPSel` inline asm, which EL0 cannot execute;
 * cpu.c only asserts that it is set, so its calls here return the CPU's exception stack top instead.
 * Not yet replaced (K1 idle work): cpu_idle's wfi and cpu_idle_exit's SPSel (off the boot path until the idle loop).
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * UM-COMPONENT: osfmk
 */
#include "um_pv_a64.h"
#include <arm/cpu_data.h>
#define exception_stack_pointer() um_a64_exception_stack_pointer()
#include "../../../src/osfmk/arm64/cpu.c"
