/*
 * xnu-um arm64 wrapper TU: unmodified xnu-12377.121.6 osfmk/arm/machine_routines_common.c compiled with the
 * paravirtual prelude um_pv_a64.h (ml_set_interrupts_enabled*: DAIF -> the soft interrupt mask). Replaces
 * machine_routines_common.o.
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * UM-COMPONENT: osfmk
 */
#include "um_pv_a64.h"
#include "../../../src/osfmk/arm/machine_routines_common.c"
