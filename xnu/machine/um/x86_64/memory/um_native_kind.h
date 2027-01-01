/* um_native_kind.h - anonymous memory whose pages Linux owns: one register, a kind for each way to hold them. window: um_native.c, a shared memfd
 * that every host process can map. hosted: um_hosted.c, private memory of the owning process. shm: um_shm.c, a window slot that many page maps share.
 * An offset of such an object that has no page in it is not empty: its data is where the kind says (take).
 * SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef UM_NATIVE_KIND_H
#define UM_NATIVE_KIND_H
#include <mach/mach_types.h>
#include <kern/kern_types.h>
#include <kern/locks.h>
#include <vm/pmap.h>
/* pmap_remove_options: a real unmap, which also ends host-owned pieces; without it those only lose their rights */
#define PMAP_OPTIONS_UM_DELETE 0x02000000
/* with it: the caller holds the map entry until the call returns, so nobody else can use the addresses meanwhile */
#define PMAP_OPTIONS_UM_HELD   0x04000000
struct um_nobj;
/* all with the object locked exclusive; e stays registered while the object is locked, except through drop and a full take */
struct um_nkind {
	const char *name;
	/* no page at offset: 1 it is in the object now (or a page marked in error), 0 never touched, -1 no free page, try again */
	int (*take)(struct um_nobj *e, vm_object_t object, vm_object_offset_t offset);
	/* the data of [start, end) goes. zero: it must read as zero afterwards, else it may stay */
	void (*discard)(struct um_nobj *e, vm_object_t object, vm_object_offset_t start, vm_object_offset_t end, bool zero);
	/* the object is about to be reachable by another way than its entry */
	void (*demote)(struct um_nobj *e, vm_object_t object);
	/* the object dies: e is off the registry, or parked, when this returns, and object->um_native is clear */
	void (*drop)(struct um_nobj *e, vm_object_t object);
	/* um_nreg_lock held: the page map goes before the object */
	void (*pmap_gone)(struct um_nobj *e);
	/* bytes of [offset, offset + size) the host holds, -1 unknown; no object lock, no spin lock, preemption on */
	int64_t (*present)(struct um_nobj *e, uint64_t offset, uint64_t size);
};
struct um_nobj {
	struct um_nobj *next;           /* registry, by object */
	struct um_nobj *pnext;          /* registry, by pmap (while pmap is set) */
	const struct um_nkind *kind;
	const void     *object;
	uint64_t        va;             /* its one address when it was granted (hosted) */
	uint64_t        pa, size;
	pmap_t          pmap;           /* the pmap whose ranges may map [pa, pa + size) (NULL: none any more; hosted: data lost) */
	int32_t         pid;            /* granting process (machdep.um.nattags: owner, alive or not) */
	uint32_t        tag;            /* VM tag of the granted entry (0..255), 0x100: granted into another task's map */
	uint64_t        t_park;         /* mach_absolute_time when parked, else 0 */
	uint64_t        charge;         /* hosted: bytes this record has in the footprint ledger */
	uint64_t        moved;          /* hosted: bytes of it that are pages of the object by now */
	uint64_t        fly;           /* bytes being moved into the object now: gone from the process, not in moved yet (one move at a time, object locked) */
	uint64_t        mlo, mhi, mnew; /* hosted: moved by faults, not looked at by um_ho_settle yet: offsets, bytes; mhi 0: nothing */
	uint32_t        parts;          /* hosted: faults that took a piece of it */
	bool            whole;          /* hosted: too many of them, the owner takes the rest back on its way to user mode */
	uint32_t        loose;          /* hosted: calls under way that met it unconverted; a deletion moves its pages first (um_hosted_keep) */
	bool            lost;           /* hosted: and that failed */
	const void     *fvp;            /* hosted: a private mapping of this file (um_fs_hosted.h), else NULL */
	/* hosted, adopted (um_ho_adopt.h): opened in steps of 1 << sh bytes, 0: whole from the start. seen: steps that are host memory, or were, or that
	   stock put a page in; a step that is not has never been touched. Object locked exclusive */
	uint8_t         sh;
	uint64_t        seen[4];
	uint64_t        fresh;          /* hosted: bytes opened or given up since the last fold, so maybe never touched (um_nreg_lock) */
	uint32_t        fpass;          /* hosted: the last fold that looked at it (um_nreg_lock) */
};
extern lck_mtx_t um_nreg_lock;
/* take and drop um_nreg_lock. at: line of the drop, um_native.c + 10000, um_pmap.c + 20000; read by test builds only */
void um_nreg_take(void);
void um_nreg_drop_at(uint32_t at);
#define um_nreg_drop() um_nreg_drop_at(__LINE__ + (__FILE_NAME__[3] == 'n' ? 10000 : __FILE_NAME__[3] == 'p' ? 20000 : 0))
void um_nreg_sleep(event_t ev);         /* lets go of it while asleep */
bool um_pmap_pin(pmap_t pmap);
void um_pmap_unpin(pmap_t pmap);
void um_pmap_pins_end(pmap_t pmap);
/* both filled by test builds only, else 0. Where holds over 1 ms ended: line, how many, longest (ns) */
extern uint64_t um_nreg_at[8][3];
/* [0] holds, [1] their sum (ns), [2] over 1 ms, switched off meanwhile, [3] longest of these, [4] over 1 ms, not switched off,
   [5] longest without a switch, [6] its line, [7] longest with a switch: its line */
extern uint64_t um_nreg_st[8];
extern uint64_t um_nreg_bwait;
/* test builds: [0] waits for the lock, [1] their sum (ns), [2] the longest, [3] over 1 ms, [4] over 20 ms */
extern uint64_t um_nreg_wait[5];
extern const struct um_nkind um_kind_window, um_kind_hosted;      /* and um_kind_shm: um_shm.c, a window slot that many page maps share */
/* um_nreg_lock held */
void um_nreg_add_locked(struct um_nobj *e, int alias);
void um_nreg_del_locked(struct um_nobj *e);
void um_nreg_unpmap_locked(struct um_nobj *e);          /* pmap = NULL */
struct um_nobj *um_nreg_of_pmap(pmap_t pmap);           /* first of a chain through pnext; other pmaps are on it too */
/* these three take the lock of one bucket only */
struct um_nobj *um_nreg_find(const void *object);       /* the caller has object locked, which keeps the record */
const struct um_nkind *um_nreg_kind(const void *object);         /* NULL: none. Needs no lock on the object: it is compared only */
bool um_nreg_is_plain(const void *object, const struct um_nkind *kind);  /* of this kind, and no private file mapping. As um_nreg_kind */
#endif
