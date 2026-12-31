/* um_hand.h - written private copies of shared-region DATA pages go to the process's own host process (um_hand.c).
 * SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef UM_HAND_H
#define UM_HAND_H
#include <mach/mach_types.h>
#include <vm/pmap.h>

/* um_pmap.c */
#ifdef UM_HOSTOPS_B_H
extern int64_t (*um_hand_give_op)(um_as_t as, uint64_t va, uint64_t size, const uint64_t *pa);   /* NULL: off */
#endif
kern_return_t um_pmap_hand_give(pmap_t pmap, uint64_t va, uint64_t pa, uint64_t cookie);
void um_pmap_hand_acct(pmap_t pmap, int n);
bool um_pmap_hand_room(pmap_t pmap);
#endif
