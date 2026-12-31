/* um_shm.h - shared anonymous memory, memory entries and purgeable memory, owned by Linux (um_shm.c).
 * SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef UM_SHM_H
#define UM_SHM_H
#include <mach/mach_types.h>
#include <vm/vm_map.h>
extern bool um_shm_on;
/* the calling task, no lock held: memory that became shared after it was mapped */
void um_shm_sweep(vm_map_t map);

/* um_pmap.c. All of them reach the host before they return */
bool um_pmap_shm_ok(pmap_t pmap);
bool um_pmap_shm_room(pmap_t pmap);     /* may wait for memory: no lock held */
kern_return_t um_pmap_shm_map(pmap_t pmap, uint64_t va, uint64_t end, uint64_t pa, vm_prot_t prot);
void um_pmap_shm_unmap(pmap_t pmap, uint64_t pa, uint64_t size);
/* owed NULL: bytes of the slot present in pmap's ranges. Else: bytes of the pages with a bit in owed that lie in a range and are not present */
int64_t um_pmap_shm_present(pmap_t pmap, uint64_t pa, uint64_t size, const uint64_t *owed);
/* taking an object: the user mappings of a page, how many; the kernel's are left out. -1: one is of a page map that cannot have ranges, without the right to read, or
 * too many. No wait, no sleep. The page maps are marked, so that pmap_destroy tells um_shm_pmap_gone */
struct um_shm_leaf { pmap_t pmap; uint64_t va; bool alt, free; };        /* free: marked reusable, not in the footprint */
int um_pmap_shm_leaves(ppnum_t pn, struct um_shm_leaf *v, int max);
/* a page goes back to XNU. lower: [pa, pa + size) is read only from now on in pmap, and no write is under way. held: where pmap shows the page at pa and
 * counts as having it (owed, or present), up to max places; -1: not known. back: at those places page pn takes over, to read, and the task is charged
 * as for any page; at others the page goes. In one step: only where pmap still shows it. How many places */
void um_pmap_shm_lower(pmap_t pmap, uint64_t pa, uint64_t size);
int um_pmap_shm_held(pmap_t pmap, uint64_t pa, bool owed, uint64_t *va, int max);
int um_pmap_shm_back(pmap_t pmap, uint64_t pa, ppnum_t pn, bool alt, const uint64_t *va, int n);
bool um_pmap_shm_room_now(pmap_t pmap, uint32_t n);
/* [va, va + n pages) maps pns[], where it still does: from now on the slot at pa, to read. How many pages did */
uint64_t um_pmap_shm_swap(pmap_t pmap, uint64_t va, uint64_t n, uint64_t pa, const ppnum_t *pns);
#endif
