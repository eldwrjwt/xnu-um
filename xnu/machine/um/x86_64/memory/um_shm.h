/* um_shm.h - shared anonymous memory, memory entries and purgeable memory, owned by Linux (um_shm.c).
 * SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef UM_SHM_H
#define UM_SHM_H
#include <mach/mach_types.h>
#include <vm/vm_map.h>
extern bool um_shm_on;
/* the calling task, no lock held: memory that became shared after it was mapped */
void um_shm_sweep(vm_map_t map);
#endif
