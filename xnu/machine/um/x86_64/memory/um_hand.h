/* um_hand.h - written private copies of shared-region DATA pages go to the process's own host process (um_hand.c).
 * SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef UM_HAND_H
#define UM_HAND_H
#include <mach/mach_types.h>
#include <vm/pmap.h>

extern uint32_t um_hand_arg;            /* asked for at boot (um_hand=1); um_hand_on says whether it is on */
extern bool um_hand_on;                 /* the hooks below do something */
struct um_slot_ops_b1;
void um_hand_enable(const struct um_slot_ops_b1 *ops);     /* um_ip_enable, after um_hosted_enable */
uint64_t um_hand_bytes(void);           /* handed over now, all processes */
extern uint32_t um_hand_live;           /* records with handed-over pages, a hint read without a lock */

/* um_trap.c, after a user write fault has ended (no lock held): maybe hand the page at va of map over */
void um_hand_after_fault(vm_map_t map, uint64_t va);
/* um_w_vm_map.c and um_hosted.c, before a map call that may share, copy, wire or execute [start, end) of map, and before a fork, with
   a gate of map up (um_hosted_gate) until the call has ended, no VM lock held: every handed-over page there comes back to XNU first.
   false: pages are left (no free page or room after the tries), and the call must fail */
bool um_hand_back_map(vm_map_t map, uint64_t start, uint64_t end);
/* um_w_vm_map.c, before the two removals that give a range's data up (map entry locked exclusively, no object lock): the handed-over
   pages of [start, end) of pmap go with their charge; the removal right after takes their pieces and Linux's pages */
void um_hand_gone(pmap_t pmap, uint64_t start, uint64_t end);
/* um_hosted.c, um_nreg_lock held: bytes of pmap's handed-over pages charged now. They are in the host's figures of the process and
   are charged by page here, so a count of the host's memory leaves them out */
uint64_t um_hand_bytes_locked(pmap_t pmap);
extern uint64_t um_hd_ungone;           /* pages ever uncharged, all records (um_nreg_lock); only grows */
/* um_w_vm_map.c, kill advice (vm_object_deactivate_pages with kill; entry and object locked): the range comes back first, stock decides */
void um_hand_free(vm_object_t object, uint64_t offset, uint64_t size);
/* um_w_vm_map.c, um_hosted_enter: a um_native object without a page at offset (locked): may a walk look below it? */
bool um_hand_below(vm_object_t object, uint64_t offset);
#if XNU_UM_TESTS
/* um_hosted_sysctl.c, machdep.um.hand: counters and the checker (Linux's maps against the bits, both ways) */
int um_hand_report(char *buf, size_t len);
#endif

/* um_pmap.c */
#ifdef UM_HOSTOPS_B_H
extern int64_t (*um_hand_give_op)(um_as_t as, uint64_t va, uint64_t size, const uint64_t *pa);   /* um_hand_enable; NULL: off */
#endif
kern_return_t um_pmap_hand_give(pmap_t pmap, uint64_t va, uint64_t pa, uint64_t cookie);
void um_pmap_hand_acct(pmap_t pmap, int n);
bool um_pmap_hand_room(pmap_t pmap);
#endif
