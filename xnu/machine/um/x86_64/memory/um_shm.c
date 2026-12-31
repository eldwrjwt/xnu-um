/*
 * um_shm.c - shared anonymous memory, memory entries and purgeable memory whose pages Linux owns. Not here yet: um_shm_on stays false.
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#include "um_shm.h"

bool um_shm_on;

void
um_shm_sweep(__unused vm_map_t map)
{
}
