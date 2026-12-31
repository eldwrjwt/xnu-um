/*
 * xnu-um x86_64: wrapper TU for osfmk/i386/pcb.c. Its privileged instructions all come from
 * proc_reg.h / pmap.h inlines (set_dirbase's get_cr3_base/set_cr3_raw in PMAP_ACTIVATE_MAP, cr4
 * reads, pal cli/sti): with um_pv.h they hit the virtual register file (um_cpuregs.c), the pmap
 * helper tracks the active user pmap from cpu_task_cr3 / um_pmap_activate_user. machine_rsb_stuff's
 * call/pause/lfence sequence is unprivileged. The object replaces pcb.o.
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * UM-COMPONENT: osfmk
 */
#include "um_pv.h"
#include <i386/pcb.c>
