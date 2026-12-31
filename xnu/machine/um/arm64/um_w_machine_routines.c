/*
 * xnu-um arm64 wrapper TU: unmodified xnu-12377.121.6 osfmk/arm64/machine_routines.c compiled with the
 * paravirtual prelude um_pv_a64.h (EL1 system registers -> soft registers, DAIF -> soft interrupt mask,
 * MPIDR_EL1 -> vCPU index, TPIDR_EL0/TPIDRRO_EL0 writes dropped, virtual timer -> host timer). Replaces
 * machine_routines.o.
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * UM-COMPONENT: osfmk
 */
#include "um_pv_a64.h"
#include "../../../src/osfmk/arm64/machine_routines.c"
