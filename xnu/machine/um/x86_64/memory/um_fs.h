/*
 * um_fs.h - mappings of unsigned UMHostFS files belong to Linux. In-process address spaces only. Three kinds, each with its own boot-arg, all
 * off by default:
 *   um_fs=1       shared mappings that can be written (F: the entry maps the vnode's own object)
 *   um_fs_ro=1    shared mappings, and private ones without the right to write, read-only (D: the entry maps the file through the DAX window; or F)
 *   um_fs_priv=1  private mappings with the right to write (P): a host-owned object (um_hosted.c) whose untouched pages are the file's
 *
 * A file is off (as always) or on: Linux maps the file itself into the programs, and XNU's own object of it (F) holds no page. XNU asking for a page
 * of F (VNOP_PAGEIN, VNOP_STRATEGY read) turns the file off first: every shared mapping goes, and that is waited for, before the page is filled. So
 * a page is never in both places. The DAX window stays under all this: it shows the same page cache of the host as the mappings do, so it may
 * be used beside them: by processes outside the in-process mode, by the kernel, and by everybody whenever a file is off.
 * Never on: a file with a signature, one that is or may be a Mach-O file, one that anybody mapped for execution. Can't tell: off.
 * A private mapping does not go off with the file: it is taken back (its changed pages go to its object) when the file may never be on again,
 * gets shorter, or is copied up, so that another host file is behind its node.
 *
 * Locks: map entry, then the file's fs lock (sleeps), then object, um_nreg_lock, pmap lock. Under the fs lock nothing waits for a map or entry
 * lock, a busy page or n_rwlock (that one is only tried). Going on and going off wait (page writes; unmaps) with no lock of um_fs held:
 * the states OPENING and CLOSING keep everybody else out.
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#ifndef UM_FS_H
#define UM_FS_H
#include <stdbool.h>

/* why a file went off */
enum um_fs_why { UM_FW_PAGEIN, UM_FW_STRATEGY, UM_FW_COPY, UM_FW_EXEC, UM_FW_REMAP, UM_FW_SIGN, UM_FW_LOADER, UM_FW_SIGBUS, UM_FW_SPIN,
	UM_FW_UNMAPPED, UM_FW_RECLAIM, UM_FW_MOVED, UM_FW_WRITER, UM_FW_N };
extern bool um_fs_on;           /* any of the three kinds */
/* vp never goes on again. The caller has an iocount. The bsd files see only this much of the header */
struct vnode;
void um_fs_never(struct vnode *vp, enum um_fs_why why);

#ifdef MACH_KERNEL_PRIVATE
#include <mach/mach_types.h>
#include <vm/pmap.h>
#include <um/hostops_b.h>

/* um_fs_map.c: the entry at va, when it maps a file */
enum um_fs_kind {
	UM_FE_BUSY = -2,        /* um_fs_look without waiting: somebody has the entry locked */
	UM_FE_NONE = 0,
	UM_FE_FILE,             /* the vnode's own object */
	UM_FE_DAX,              /* the file's object in the DAX window, shared, or private and without the right to write */
	UM_FE_PRIV,             /* private with the right to write, through copies of the DAX window's object */
};
struct um_fs_ent {
	enum um_fs_kind kind;
	uint64_t        start, end, off;        /* off: file offset of start */
	vm_object_t     object;                 /* good while the entry is locked; only to compare otherwise */
	struct vnode   *vp;
	uint32_t        vid;
	vm_prot_t       prot, maxprot;
	int             alias;
	bool            plain;                  /* no wiring, superpage or other speciality; F: and no copy to come */
	bool            fresh;                  /* PRIV: no page of its own yet, and not host-owned */
};
/*
 * What the entry says, read with the entry locked shared; no lock is left. -1: no entry, UM_FE_BUSY (only with wait false), else its kind, UM_FE_NONE:
 * other memory (e->end is valid). For a kind above UM_FE_NONE e->vp comes with a hold: the caller ends it with vnode_drop, on every way out. wait: for
 * who holds no range lock, and no lock that stock's vm_fault could not be called with.
 */
int um_fs_look(vm_map_t map, uint64_t va, struct um_fs_ent *e, bool wait);
/* fn with the entry locked shared and e as it is under that lock; what fn returns, or 0 when it is not such an entry (any more) */
int um_fs_locked(vm_map_t map, uint64_t va, int (*fn)(void *ctx, vm_map_t map, const struct um_fs_ent *e), void *ctx);
/* the same with the entry locked exclusive, for a private one: stock has made its own object for it (copy on write resolved). [start, end): the whole entry */
int um_fs_locked_ex(vm_map_t map, uint64_t start, uint64_t end, int (*fn)(void *ctx, vm_map_t map, const struct um_fs_ent *e), void *ctx);
/* um_dax.c: some pager of the DAX window for vp is mapped; the file of such a pager */
bool um_dax_vp_mapped(struct vnode *vp);
struct vnode *um_dax_pager_file(memory_object_t mo, uint32_t *vid);

/* um_fs_pmap.h (in um_pmap.c) */
bool um_pmap_fs_possible(void);
bool um_pmap_fs_ok(pmap_t pmap);
kern_return_t um_pmap_fs_map(pmap_t pmap, uint64_t va, uint64_t end, uint64_t pa, vm_prot_t prot);
kern_return_t um_pmap_fs_private(pmap_t pmap, uint64_t va, uint64_t size, uint64_t cookie, uint64_t fpa, vm_prot_t prot);
void um_pmap_fs_unmap(pmap_t pmap, uint64_t pa, uint64_t size);
uint32_t um_pmap_fs_at(pmap_t pmap, uint64_t va, bool *priv);
bool um_pmap_fs_inside(pmap_t pmap);
void um_pmap_fs_around(pmap_t pmap, int d);
bool um_pmap_fs_around_busy(pmap_t pmap);
void um_pmap_fs_around_wait(pmap_t pmap);
bool um_pmap_fs_copy_begin(pmap_t pmap, uint64_t va, uint64_t len, uint32_t access, const void *kbuf, uint64_t klen, bool kwrite);
void um_pmap_fs_copy_end(pmap_t pmap);

/*
 * um_fs_hosted.h (in um_hosted.c): e's object becomes host-owned, its memory a private mapping of the file range fpa. The entry is locked exclusive.
 * *hp is a record from um_fs_nobj_new, made before any lock: it allocates nothing. *hp is NULL when the record was used, else it is the caller's
 */
struct um_nobj;
struct um_nobj *um_fs_nobj_new(void);
void um_fs_nobj_free(struct um_nobj *h);
bool um_fs_adopt(vm_map_t map, const struct um_fs_ent *e, uint64_t fpa, struct um_nobj **hp);
#define UM_FS_REF_N 8
extern uint64_t um_fs_ref[UM_FS_REF_N];         /* why not, by number */
/* all private mappings of vp are taken back; how many could not be. The caller may hold n_rwlock, and nothing else */
uint32_t um_fs_take_back(struct vnode *vp);
/* the maps of the tasks of ts (um_tasks_take), at most max, each with a reference; how many. No lock is held meanwhile */
#define UM_FS_MAPS 1024
struct um_tasks;
uint32_t um_fs_maps(const struct um_tasks *ts, vm_map_t *maps, uint32_t max);
/* the references go later, in a thread without locks, and the arrays with them: a last one can end a task or a map */
void um_fs_refs_put(vm_map_t *maps, uint32_t n, uint32_t size, struct um_tasks *ts);

/* um_fs.c */
struct um_slot_ops_b1;
void um_fs_enable(const struct um_slot_ops_b1 *ops);
/* a fault of the current thread at va: 1: Linux has it now, touch again; 0: the normal way. Interrupts on, no lock held */
int um_fs_fault(vm_map_t map, uint64_t va, uint32_t access);
/* the calling task has just mapped [start, end), no lock held: what may be Linux's is so from now on, the whole entry,
   and no first touch faults */
void um_fs_open(vm_map_t map, uint64_t start, uint64_t end);
/* a host SIGBUS at va: 1: past the end of the file, 2: touch again, 0: not ours */
int um_fs_sigbus(vm_map_t map, uint64_t va);
/* a kernel copy to or from a file range did not finish: 1: past the end of the file, EFAULT; 2: try again; 0: vm_fault decides */
int um_fs_copy_failed(vm_map_t map, uint64_t va);
/* um_fs_copyio.h (in um_copyio.c): a fault on a user address between lo and hi goes on at fix (hostops_b.h ucopy_range) */
extern const char um_uc_lo[], um_uc_hi[], um_uc_fix[];
extern uint64_t um_fs_copies[4];
/* um_faultaround.c: may it run at va? Then end must follow */
bool um_fs_around_begin(vm_map_t map, pmap_t pmap, uint64_t va);
void um_fs_around_end(pmap_t pmap);
/* um_dax.c: the last mapping of a pager is gone */
void um_fs_dax_unmapped(struct vnode *vp, uint32_t vid);
void um_fs_object_off(vm_object_t object, enum um_fs_why why);
void um_fs_range_off(vm_map_t map, uint64_t start, uint64_t end, enum um_fs_why why);
/* pmap_destroy: no thread, no pin and no new one */
void um_fs_pmap_gone(pmap_t pmap);
#endif
#endif
