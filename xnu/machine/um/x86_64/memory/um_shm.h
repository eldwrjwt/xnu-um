/* um_shm.h - shared anonymous memory, memory entries and purgeable memory, owned by Linux (um_shm.c).
 * SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef UM_SHM_H
#define UM_SHM_H
#include <mach/mach_types.h>
#include <vm/vm_map.h>
extern bool um_shm_on;
/* the calling task, no lock held: memory that became shared after it was mapped */
void um_shm_sweep(vm_map_t map);
struct um_slot_ops_b1;
/* boot-arg um_shm=1: called once, when the in-process mode has been switched on */
void um_shm_enable(const struct um_slot_ops_b1 *ops);
/* a user access to va faulted. true: the page is mapped now, try again. false: vm_fault. No lock held; may sleep */
bool um_shm_fault(vm_map_t map, uint64_t va, uint32_t access);
/* the calling task has just mapped [start, end), no lock held: all of it that is this kind's is the host's from now on,
   and no first touch faults */
void um_shm_open(vm_map_t map, uint64_t start, uint64_t end);
/* bytes of this memory that the program of pmap has present, as of the last settling (about a second ago at most). A page that
   several programs have counts for each. A plain read of a counter: any lock may be held. The caller keeps pmap */
uint64_t um_shm_held(pmap_t pmap);
void um_pmap_shm_count(pmap_t pmap, int64_t bytes);     /* um_shm.c only: changes that counter */
/* free advice: stock has checked that the pages may go (object locked exclusive) */
void um_shm_free(vm_object_t object, vm_object_offset_t start, vm_object_size_t size);
/* pmap_destroy, after the host address space is gone */
void um_shm_pmap_gone(pmap_t pmap);
/* before a memory figure of a task is read */
void um_shm_ledger_settle(ledger_t l, ledger_entry_id_t entry);
/* machdep.um.shm, machdep.um.shm_left */
int um_shm_report(char *buf, size_t len);
int um_shm_left_report(char *buf, size_t len);

/* um_pmap.c. All of them reach the host before they return */
bool um_pmap_shm_ok(pmap_t pmap);
bool um_pmap_shm_room(pmap_t pmap);     /* may wait for memory: no lock held */
kern_return_t um_pmap_shm_map(pmap_t pmap, uint64_t va, uint64_t end, uint64_t pa, vm_prot_t prot);
bool um_pmap_shm_unmap(pmap_t pmap, uint64_t pa, uint64_t size);       /* false: pmap is being destroyed, its process can have it mapped until then */
/* owed NULL: bytes of the slot present in pmap's ranges. Else: bytes of the pages with a bit in owed that lie in a range and are not present */
int64_t um_pmap_shm_present(pmap_t pmap, uint64_t pa, uint64_t size, const uint64_t *owed);
/* taking an object: the user mappings of a page, how many; the kernel's are left out. -1: one is of a page map that cannot have ranges, without the right to read, or
 * too many. No wait, no sleep. The page maps are marked, so that pmap_destroy tells um_shm_pmap_gone, and pinned: that
 * call comes after um_pmap_shm_leaves_done, which is due for every answer above 0 */
struct um_shm_leaf { pmap_t pmap; uint64_t va; bool alt, free; };        /* free: marked reusable, not in the footprint */
int um_pmap_shm_leaves(ppnum_t pn, struct um_shm_leaf *v, int max);
void um_pmap_shm_leaves_done(const struct um_shm_leaf *v, int n);
struct um_shm_map **um_pmap_shm_maps(pmap_t pmap);      /* where um_shm.c keeps the records of pmap */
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
