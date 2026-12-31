/*
 * xnu-um arm64 wrapper TU: unmodified xnu-12377.121.6 osfmk/arm/preemption_disable.c compiled with the
 * paravirtual prelude um_pv_a64.h (kernel_preempt_check: DAIF -> the soft interrupt mask). Replaces
 * preemption_disable.o.
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * UM-COMPONENT: osfmk
 */
#include "um_pv_a64.h"
#include "../../../src/osfmk/arm/preemption_disable.c"
