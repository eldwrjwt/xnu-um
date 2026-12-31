/*
 * xnu-um x86_64: DAX for hostfs files. Read-only and private mappings of UMHostFS files map the host page cache
 * directly instead of copying the file into guest RAM (UBC).
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * UM-COMPONENT: osfmk
 *
 * Host side (hostops v6): hfs_dax_map(hfd, 0, size) maps the file read-only into the DAX window, a range of
 * guest-physical addresses right above RAM ([um_dax_base, +um_dax_size), from the boot table). phystokv
 * covers the window (physmap_max is raised in um_vm_init.c), and as_map of a window pa makes the SKAS stub
 * mmap the host file itself (one file-backed VMA that grows by merging, never per-page memfd VMAs).
 *
 * Kernel side (this file):
 *  - one "DAX pager" per UMHostFS vnode (registry keyed by vnode + vid). Its VM object is external, "private"
 *    (pages are vm_page_create_private() entries whose phys_page is the window page: no guest RAM, no UBC
 *    page, not on any paging queue, so they are not counted as file-backed pages) and copy strategy
 *    COPY_DELAY like a vnode object, so MAP_PRIVATE works by the normal copy-on-write chain: a write fault
 *    copies the window page into an anonymous page of the shadow object (pmap_copy_page via phystokv).
 *  - data_request populates a cluster of pages around the fault, validates each against the vnode's code
 *    signature blobs (cs_validate_page, the same check vm_fault does for vnode pages) and records the result
 *    in the page's vmp_cs_* bits; the object is not "code_signed", so vm_fault never asks a vnode pager for
 *    them. A page with an inline _os_cpu_number SIDT site (um_sidt.c) that passed that check gets a real RAM copy
 *    that is rewritten, because window pages are read-only. Without a passed check the page may be anybody's data: it
 *    stays as in the file, so that a mapping shows what read(2) returns.
 *  - interposers: vm_map_enter_mem_object_control (mmap, exec map_segment) and, in the shared region TU,
 *    memory_object_control_to_vm_object (dyld shared cache mappings and their slide pager's backing object).
 *    MAP_SHARED mappings whose max protection includes write stay on UBC.
 *  - DAX pages are pv-tracked (um_pmap: um_dax_pvhead), so pmap_disconnect works for truncation.
 *  - UMHostFS boundary (drivers/UMHostFS/umhostfs.h "DAX boundary"): this file sets umhfs_dax to its zap and
 *    reclaim hooks and asks umhfs_dax_info() for a vnode's host handle and EOF.
 *    zap(vp, s, INT64_MAX), s > 0 (before a shrinking truncate): eof drops, resident pages past it leave every
 *    pmap, and later faults there fail with KERN_MEMORY_ERROR (SIGBUS for that task only).
 *    zap(vp, 0, INT64_MAX) (after the first host mutation through the node; on an overlay root that is a copy-up to
 *    a new host inode): the extent is mapped again from the node's current handle, every resident page goes,
 *    and the next faults populate from the new extent (an unchanged inode gets the same extent back).
 *    A file with a writable MAP_SHARED mapping (ubc_is_mapped_writable) stays on UBC for new mappings.
 *  - host-side shrinking behind our back: the host converts SIGBUS on window addresses (zero page, host side)
 *    and stub SIGBUS on DAX pages into EXC_BAD_ACCESS / KERN_MEMORY_ERROR (um_trap.c, um_dax_user_sigbus).
 *
 * Boot-args: um_dax=0 off; um_dax_cluster=<pages> populate cluster (default 64); um_dax_log=1.
 * In-process mode populates only the page asked for: a page that is populated is also checked, and a page's first check
 * belongs to its own touch. um_fmap=1 (off by default) populates its neighbours too, um_fmap_fill pages in all, but
 * keeps one only when XNU's check finds nothing against it. Any other neighbour stays absent, without a log line, and
 * its own touch does everything as without the switch. Only file pages that are in Linux's page cache already and stay there,
 * as Linux's own fault-around does it: nothing is read from disk for a neighbour (one that leaves the cache between the look and
 * the check is read again, the one exception), and one that would need a copy in guest RAM (CPU number, the shared region's
 * slid pages) is left to its own touch.
 */
#define VM_UNSAFE_TYPES 1
#include <mach/mach_types.h>
#include <mach/kern_return.h>
#include <mach/memory_object_control.h>
#include <mach/memory_object_types.h>
#include <mach/upl.h>
#include <kern/kern_types.h>
#include <kern/ipc_kobject.h>
#include <kern/kalloc.h>
#include <kern/locks.h>
#include <kern/sched_prim.h>
#include <kern/startup.h>
#include <kern/thread_call.h>
#include <kern/backtrace.h>
#include <os/refcnt.h>
#include <vm/memory_object_internal.h>
#include <vm/vm_map_xnu.h>
#include <vm/vm_kern.h>
#include <vm/vm_page_internal.h>
#include <vm/vm_object_internal.h>
#include <vm/vm_protos.h>
#include <vm/vm_protos_internal.h>
#include <vm/vm_ubc.h>
#include <vm/vm_sanitize_internal.h>
#include <vm/pmap.h>
#include <pexpert/pexpert.h>
#include <libkern/OSAtomic.h>
#include "um_private.h"
#include "um_fs.h"
#include "um_slot.h"
extern boolean_t ubc_is_mapped_writable(const struct vnode *);
typedef struct vnode *vnode_t;          /* bsd/sys/kernel_types.h (not visible to osfmk code) */

/*
 * UMHostFS (drivers/UMHostFS/umhostfs.h, DAX boundary): same layout as struct umhfs_dax_hooks there. Weak: a
 * kernel without UMHostFS links, and DAX then never sees a vnode.
 */
struct umhfs_dax_hooks {
	void (*zap)(vnode_t vp, off_t start, off_t end);
	void (*reclaim)(vnode_t vp);
};
extern const struct umhfs_dax_hooks *umhfs_dax __attribute__((weak));
extern int umhfs_dax_info(vnode_t vp, um_hfd_t *hfd, uint64_t *size) __attribute__((weak));
extern int umhfs_dax_push(vnode_t vp) __attribute__((weak));
extern int umhfs_dax_size(vnode_t vp, uint64_t known, um_hfd_t *hfd, uint64_t *size, uint32_t *mutated) __attribute__((weak));
extern uint32_t umhfs_dax_wmaps(vnode_t vp) __attribute__((weak));
static void um_dax_zap(vnode_t vp, off_t start, off_t end);
static void um_dax_vnode_reclaim(vnode_t vp);
static const struct umhfs_dax_hooks um_dax_hooks = { .zap = um_dax_zap, .reclaim = um_dax_vnode_reclaim };
#include "um_pmap_core.h"

/* bsd KPI (no bsd headers in an osfmk TU) */
struct vnode;
struct cs_blob;
extern int      vnode_getwithvid(struct vnode *, uint32_t);
extern int      vnode_put(struct vnode *);
extern int      vnode_ref(struct vnode *);
extern int      vnode_rele(struct vnode *);
extern uint32_t vnode_vid(struct vnode *);
extern struct cs_blob *ubc_get_cs_blobs(struct vnode *);
extern bool um_cs16k;           /* ubc_subr.c: 16 KiB page signatures, default off */
extern uint64_t um_cs_free_gen; /* ubc_subr.c: raised before signature records are freed */
uint64_t um_cs16k_sidt_skipped; /* pages of 16 KiB records with a chance match of the um_sidt.c pattern, left unchanged */
extern void um_cs_validate_fill(struct cs_blob *, memory_object_offset_t, const void *, uint64_t, uint64_t, int *, int *, int *, bool *);
extern uint32_t um_a64exec_on;  /* um_a64exec.c */
extern bool um_a64exec_arm64_record(struct cs_blob *, struct vnode *, uint64_t, const uint8_t *, uint64_t, uint64_t);
extern struct cs_blob *ubc_cs_blob_get(struct vnode *, int, int, long long);   /* cpu_type_t, cpu_subtype_t, off_t */

/* the stock functions, renamed in um_w_vm_map.c / used unrenamed here */
extern kern_return_t um_real_vm_map_enter_mem_object_control(vm_map_t, vm_map_offset_ut *, vm_map_size_ut,
    vm_map_offset_ut, vm_map_kernel_flags_t, memory_object_control_t, vm_object_offset_ut, boolean_t, vm_prot_ut,
    vm_prot_ut, vm_inherit_ut);
static kern_return_t um_dax_enter_control(vm_map_t, vm_map_offset_ut *, vm_map_size_ut, vm_map_offset_ut,
    vm_map_kernel_flags_t,
    memory_object_control_t, vm_object_offset_ut, boolean_t, vm_prot_ut, vm_prot_ut, vm_inherit_ut);
extern bool um_sidt_page_has_site(const uint8_t *pg);   /* um_sidt.c */
extern void um_sidt_rewrite_page(uint8_t *pg);

/* ------------------------------------------------------------------ window and pv table */
uint64_t um_dax_base, um_dax_size;                       /* guest-physical window (boot table) */
uint32_t um_dax_pn0, um_dax_npn;
struct umpv_dchunk **um_dax_pvdir;                       /* one umpv_dchunk per 2 MiB (heads made lazily) */
#define UM_DAX_CHUNK_SHIFT 9u
#define UM_DAX_CHUNK       (1u << UM_DAX_CHUNK_SHIFT)

static TUNABLE(uint32_t, um_dax_enable, "um_dax", 1);
static TUNABLE(uint32_t, um_dax_cluster, "um_dax_cluster", 64);   /* pages populated around a fault */
static TUNABLE(uint32_t, um_dax_log, "um_dax_log", 0);

/* statistics (sysctl via um_dax_stats) */
uint64_t um_dax_st_pagers, um_dax_st_maps, um_dax_st_sr, um_dax_st_pages, um_dax_st_validated, um_dax_st_sidt,
    um_dax_st_eof, um_dax_st_trunc, um_dax_st_sigbus, um_dax_st_fallback, um_dax_st_zap;

/* only to see whether the host has them: called through um_ops, whose entries um_kb_host_enable changes later */
static int64_t (*um_dax_map_op)(um_hfd_t, uint64_t, uint64_t, uint64_t *);
static int64_t (*um_dax_unmap_op)(uint64_t, uint64_t);
static bool um_dax_on;

/* called from um_vm_init (early, before kalloc): window from the boot table; returns its size for physmap_max */
uint64_t um_dax_early_window(uint64_t ram_end);
uint64_t
um_dax_early_window(uint64_t ram_end)
{
	uint64_t b, s;
	if (!UM_BEXT_HAS(dax_size)) {
		return 0;
	}
	b = um_bext->dax_base;          /* boot_ext */
	s = um_bext->dax_size;
	if (b != ram_end || (b | s) & ((2ull << 20) - 1) || s == 0 || atop_64(b + s) > (uint64_t)PPNUM_MAX) {
		return 0;
	}
	um_dax_base = b;
	um_dax_size = s;
	um_dax_pn0 = (uint32_t)atop_64(b);
	um_dax_npn = (uint32_t)atop_64(s);
	return s;
}

static inline bool
um_dax_pa_in(uint64_t pa)
{
	return pa - um_dax_base < um_dax_size && um_dax_size != 0;
}

bool um_pa_is_dax(uint64_t pa);
bool
um_pa_is_dax(uint64_t pa)
{
	return um_dax_pa_in(pa);
}

/*
 * pv heads for [pa, pa+size) exist (sleeps): the 2 MiB chunk's directory, and only the lazy 64-head
 * sub-chunks the range touches (the fill path passes its cluster, a shared slid run its whole range).
 */
static void
um_dax_pv_ensure(uint64_t pa, uint64_t size)
{
	uint64_t p0 = (pa - um_dax_base) >> PAGE_SHIFT, p1 = (pa + size - 1 - um_dax_base) >> PAGE_SHIFT;

	for (uint64_t s = p0 >> UMPV_DSUB_SHIFT; s <= p1 >> UMPV_DSUB_SHIFT; s++) {
		uint64_t c = s >> (UM_DAX_CHUNK_SHIFT - UMPV_DSUB_SHIFT);
		struct umpv_dchunk *d = os_atomic_load(&um_dax_pvdir[c], acquire);

		if (d == NULL) {
			struct umpv_dchunk *nd = kalloc_type(struct umpv_dchunk, Z_WAITOK | Z_ZERO | Z_NOFAIL);
			if (os_atomic_cmpxchg(&um_dax_pvdir[c], (struct umpv_dchunk *)NULL, nd, release)) {
				d = nd;
			} else {
				kfree_type(struct umpv_dchunk, nd);
				d = os_atomic_load(&um_dax_pvdir[c], acquire);
			}
		}
		struct umpv_head **slot = &d->sub[s & (UMPV_DCHUNK_SUBS - 1)];
		if (os_atomic_load(slot, acquire) != NULL) {
			continue;
		}
		struct umpv_head *h = kalloc_type(struct umpv_head, UMPV_DSUB, Z_WAITOK | Z_ZERO | Z_NOFAIL);
		for (uint32_t i = 0; i < UMPV_DSUB; i++) {
			h[i].attrs = UMPV_MANAGED | UMPV_REF;   /* not on paging queues: no reference emulation fault */
		}
		if (!os_atomic_cmpxchg(slot, (struct umpv_head *)NULL, h, release)) {
			kfree_type(struct umpv_head, UMPV_DSUB, h);
		}
	}
}

/* the head of window page index pi, or NULL (no chunk, or no page of its sub-chunk was filled) */
static inline struct umpv_head *
um_dax_head(uint64_t pi)
{
	struct umpv_dchunk *d = os_atomic_load(&um_dax_pvdir[pi >> UM_DAX_CHUNK_SHIFT], acquire);
	struct umpv_head *h = d != NULL ?
	    os_atomic_load(&d->sub[(pi >> UMPV_DSUB_SHIFT) & (UMPV_DCHUNK_SUBS - 1)], acquire) : NULL;
	return h != NULL ? &h[pi & (UMPV_DSUB - 1)] : NULL;
}

static void um_dax_extent_hold(uint64_t pa, uint64_t size);

/* shared slid pages (um_slide.c): pv heads for a shared slid run the host placed in the DAX window */
void um_dax_pv_ensure_range(uint64_t pa, uint64_t size);
void
um_dax_pv_ensure_range(uint64_t pa, uint64_t size)
{
	if (um_dax_pvdir != NULL && size != 0 && um_dax_pa_in(pa) && um_dax_pa_in(pa + size - 1)) {
		um_dax_extent_hold(pa, size);   /* never dropped: the host keeps shared slid runs */
		um_dax_pv_ensure(pa, size);
	}
}

/*
 * pv chunk lifetime. A chunk (2 MiB of window) can hold pages of several extents once the host packs extents
 * smaller than 2 MiB. um_dax_pvref[c] counts the live extents (pager extents and shared slid runs) that overlap
 * chunk c; the chunk's heads are freed when the last one goes and no mapping is left in them. An extent is held
 * right after the host's map and dropped before the host's unmap, so the host cannot hand the range to a new extent
 * while it is still counted, and a new extent's hold always comes after the old one's drop.
 */
LCK_GRP_DECLARE(um_dax_lck_grp, "um_dax");
LCK_MTX_DECLARE(um_dax_pvref_lock, &um_dax_lck_grp);
static uint32_t *um_dax_pvref;
uint64_t um_dax_st_pvfree;

/* machdep.um.daxpv: live chunks, live 64-head sub-chunks, their bytes, and chunks by live sub-chunk count */
int um_dax_pvocc(char *buf, size_t len);
int
um_dax_pvocc(char *buf, size_t len)
{
	uint64_t chunks = 0, subs = 0, hist[UMPV_DCHUNK_SUBS + 1] = { 0 };

	if (um_dax_pvdir == NULL) {
		return scnprintf(buf, len, "off");
	}
	for (uint64_t c = 0; c <= (um_dax_npn >> UM_DAX_CHUNK_SHIFT); c++) {
		struct umpv_dchunk *d = os_atomic_load(&um_dax_pvdir[c], acquire);
		uint32_t n = 0;

		if (d == NULL) {
			continue;
		}
		for (uint32_t k = 0; k < UMPV_DCHUNK_SUBS; k++) {
			n += os_atomic_load(&d->sub[k], relaxed) != NULL;
		}
		chunks++;
		subs += n;
		hist[n]++;
	}
	return scnprintf(buf, len, "chunks:%llu subchunks:%llu bytes:%llu dirbytes:%llu head:%lu "
	           "hist0-8:%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu", chunks, subs,
	           subs * UMPV_DSUB * sizeof(struct umpv_head), chunks * sizeof(struct umpv_dchunk),
	           sizeof(struct umpv_head), hist[0], hist[1], hist[2], hist[3], hist[4], hist[5], hist[6], hist[7], hist[8]);
}

/* diagnostics for a failed as_batch (um_pmap.c um_q_send): the chunk state of a window pa; no locks */
int um_dax_diag(uint64_t pa, char *buf, size_t sz);
int
um_dax_diag(uint64_t pa, char *buf, size_t sz)
{
	if (!um_dax_pa_in(pa) || um_dax_pvref == NULL || um_dax_pvdir == NULL) {
		return 0;
	}
	uint64_t pi = (pa - um_dax_base) >> PAGE_SHIFT, c = pi >> UM_DAX_CHUNK_SHIFT;
	struct umpv_dchunk *d = os_atomic_load(&um_dax_pvdir[c], relaxed);
	struct umpv_head *h = um_dax_head(pi);
	return snprintf(buf, sz, " [dax chunk %llu ref %u dir %p head %p first %p nmap %u attrs 0x%x pvfree %llu zap %llu]",
	    (unsigned long long)c, um_dax_pvref[c], d, h, h ? (void *)h->first : NULL, h ? h->nmap : 0,
	    h ? h->attrs : 0, (unsigned long long)um_dax_st_pvfree, (unsigned long long)um_dax_st_zap);
}

static void
um_dax_extent_hold(uint64_t pa, uint64_t size)
{
	uint64_t c0 = (pa - um_dax_base) >> (PAGE_SHIFT + UM_DAX_CHUNK_SHIFT);
	uint64_t c1 = (pa + size - 1 - um_dax_base) >> (PAGE_SHIFT + UM_DAX_CHUNK_SHIFT);

	lck_mtx_lock(&um_dax_pvref_lock);
	for (uint64_t c = c0; c <= c1; c++) {
		um_dax_pvref[c]++;
	}
	lck_mtx_unlock(&um_dax_pvref_lock);
}

/*
 * Diagnostics for an as_batch EINVAL with several vCPUs (a MAP of a window pa whose host extent was gone), to tell
 * the two causes apart:
 *  (a) um_dax_st_relmapped: an extent goes back to the host while pages of it are still mapped (pv list not empty):
 *      the host unmap then leaves a pmap pointing at nothing. Counted per page; the first reports name a mapping.
 *      This was the cause: vm_object_destroy (from um_dax_pager_last_unmap at vm_map_terminate, and from
 *      umhfs_vnop_reclaim at shutdown) came with pages of the extent still mapped by pmaps whose map entries were
 *      gone. These mappings are disconnected first (below).
 *  (b) um_dax_st_nohead (um_pmap.c): a window page entered while it has no pv heads, i.e. an enter raced a chunk
 *      release (a chunk scan without the pmap lock would let an enter on another vCPU insert into heads being
 *      freed). The scan and the pvdir clear run under the exclusive pmap lock
 *      (um_pmap_dax_chunk_retire), which excludes every enter; um_dax_st_relbusy counts chunks kept because a
 *      mapping was still in them.
 */
uint64_t um_dax_st_relmapped, um_dax_st_relbusy;
uint64_t um_dax_st_relshared;   /* as relmapped, but another pager keeps the extent: nothing goes back */
uint64_t um_dax_st_destroy_busy;        /* pager destroyed while its object had other references */
static uint32_t um_dax_relmapped_reports;
int um_pmap_dax_chunk_retire(struct umpv_dchunk **slot, struct umpv_dchunk *d, uint32_t *busy_i);
void um_pmap_disconnect_sync(ppnum_t pn);
void um_pmap_settle_sync(void);

/* a page of the extent that was still mapped when a pager let go of it */
struct um_dax_rel {
	uint64_t n, pa, va;
	void *pm;
	uint32_t nmap;
};

static void
um_dax_relscan(uint64_t pa, uint64_t size, struct um_dax_rel *r)
{
	uint64_t n = 0;

	for (uint64_t a = pa; a < pa + size; a += PAGE_SIZE) {
		uint64_t pi = (a - um_dax_base) >> PAGE_SHIFT;
		struct umpv_head *h = um_dax_head(pi);
		if (h == NULL) {
			continue;
		}
		struct umpv_entry *e = os_atomic_load(&h->first, relaxed);
		if (e != NULL) {
			if (n++ == 0) {
				r->pa = a;
				r->pm = e->pmap;
				r->va = e->va;
				r->nmap = h->nmap;
			}
			/*
			 * No VM object maps this page any more (its object lost the pager), but a pmap still
			 * does: a map torn down without pmap cleanup (vm_map_terminate, shared region teardown) leaves its
			 * mappings to a later pmap_destroy. Remove them now, before the host drops the extent, with every
			 * touched queue sent (um_pmap_disconnect_sync: no deferral), so no queued op can name a window range
			 * the host no longer has (the host refuses the batch with EINVAL). A page another pager still maps (same host
			 * extent) only refaults.
			 */
			um_pmap_disconnect_sync((ppnum_t)(a >> PAGE_SHIFT));
		}
	}
	um_pmap_settle_sync();          /* "no pv entry" was read without the lock: let every pmap lock hold end */
	r->n = n;
}

/*
 * Pages of the extent were still mapped (now removed). holders: other pagers with the same host extent, e.g. the winner
 * of a race for the first mapping, whose pages these are: the host keeps the extent, the pages fault in again. 0: the
 * extent really goes back with pages mapped by nobody's object, the case to look at.
 */
static void
um_dax_relreport(uint64_t pa, uint64_t size, const struct um_dax_rel *r, uint32_t holders)
{
	if (r->n == 0) {
		return;
	}
	if (holders != 0) {
		os_atomic_add(&um_dax_st_relshared, r->n, relaxed);
		return;
	}
	os_atomic_add(&um_dax_st_relmapped, r->n, relaxed);
	if (os_atomic_inc_orig(&um_dax_relmapped_reports, relaxed) < 8) {
		uintptr_t bt[8] = { };
		(void)backtrace(bt, 8, NULL, NULL);
		printf("xnu-um dax: extent pa 0x%llx size 0x%llx goes back to the host, %llu pages were still mapped (removed first); "
		    "first pa 0x%llx pmap %p va 0x%llx nmap %u; bt %lx %lx %lx %lx %lx %lx %lx %lx\n", pa, size, r->n, r->pa,
		    r->pm, r->va, r->nmap, bt[0], bt[1], bt[2], bt[3], bt[4], bt[5], bt[6], bt[7]);
	}
}

/* the extent [pa, pa+size) is going back to the host: free the pv chunks nothing else overlaps */
static void
um_dax_pv_release(uint64_t pa, uint64_t size, uint64_t used)
{
	uint64_t c0 = (pa - um_dax_base) >> (PAGE_SHIFT + UM_DAX_CHUNK_SHIFT);
	uint64_t c1 = (pa + size - 1 - um_dax_base) >> (PAGE_SHIFT + UM_DAX_CHUNK_SHIFT);

	struct um_dax_rel r = { 0 };
	uint32_t holders;

	um_dax_relscan(pa, used, &r);         /* nothing past used was ever filled by this pager */
	lck_mtx_lock(&um_dax_pvref_lock);
	/* an extent starts in a window slot of its own (host dax.c, 2 MiB), so its first chunk counts its pagers only */
	holders = um_dax_pvref[c0] != 0 ? um_dax_pvref[c0] - 1 : 0;
	for (uint64_t c = c0; c <= c1; c++) {
		struct umpv_dchunk *d = um_dax_pvdir[c];
		uint32_t bi = 0;

		assert(um_dax_pvref[c] != 0);
		if (um_dax_pvref[c] == 0 || --um_dax_pvref[c] != 0 || d == NULL) {
			continue;
		}
		if (um_pmap_dax_chunk_retire(&um_dax_pvdir[c], d, &bi) == 0) {
			for (uint32_t k = 0; k < UMPV_DCHUNK_SUBS; k++) {
				if (d->sub[k] != NULL) {
					kfree_type(struct umpv_head, UMPV_DSUB, d->sub[k]);
				}
			}
			kfree_type(struct umpv_dchunk, d);
			um_dax_st_pvfree++;
		} else {
			um_dax_st_relbusy++;
		}
	}
	lck_mtx_unlock(&um_dax_pvref_lock);
	um_dax_relreport(pa, size, &r, holders);
}

/* ------------------------------------------------------------------ the pager */
#define UM_DAX_SLOT     (2ull << 20)    /* the host gives every extent whole window slots of this size (dax.c) */
#define UM_DAX_NTAIL    16              /* 2 MiB doubled 16 times: more than the window */
/* a further extent of a file that grew past the ones before it, as long as all of them together */
struct um_dax_tail {
	uint64_t        start, pa, size, used;
};
struct um_dax_pager {
	struct memory_object hdr;           /* mandatory generic header (mo_ref is the refcount) */
	lck_mtx_t       lock;
	uint64_t        pa;                 /* window address of file offset 0 (changes on a whole-file zap; lock) */
	uint64_t        size;               /* extent size (page multiple) */
	uint64_t        eof;                /* bytes valid; pages at or past round_page(eof) fail (lock) */
	uint64_t        fend;               /* the file's page end when the pager was made: a file that may be code stops there */
	uint64_t        used;               /* end of the pages ever filled from the first extent (lock) */
	struct um_dax_tail *tail;           /* UM_DAX_NTAIL of them, made with the first; NULL for almost every pager (lock) */
	uint32_t        ntail;
	bool            inode_ok;           /* the extent is the file's own host inode for good: no copy-up can follow (lock) */
	struct vnode   *vp;                 /* weak: identity + code signature; NULL once detached by reclaim */
	uint32_t        vid;
	bool            is_mapped;          /* holds a pager reference and a vnode usecount */
	bool            vref;
	struct vnode   *vref_vp;            /* the vnode vref counts on: stays when reclaim clears vp (lock) */
	bool            had_blobs;          /* vnode had a code signature when the pager was made */
	struct cs_blob *cs_head;            /* um_cs16k: the vnode's record list then, before any page was filled; only compared */
	uint64_t        cs_gen;             /* um_cs16k: um_cs_free_gen, read before cs_head */
	bool            detached;           /* no longer in the registry */
	bool            sc;                 /* diagnostics: mapped by a shared region (um_dax_sr_control_to_object) */
	struct um_dax_pager *next;          /* registry hash chain */
};
typedef struct um_dax_pager *um_dax_pager_t;
static void um_dax_tails_release(struct um_dax_tail *t, uint32_t n);

/*
 * Diagnostics for a CODE SIGNING reject of an unvalidated shared-region page: the lifecycle of every pager of at
 * least 32 MiB (the shared cache files) goes to the console, at most 160 lines: create, sr / link substitution,
 * map (vnode usecount taken or not), last unmap, detach (blobs / grow), reclaim, destroy; with the object's
 * ref_count where it matters and 4 return addresses. Pages filled without a vnode or
 * without its signature (um_dax_fill_page: they stay unvalidated) are counted (machdep.um.dax_fill_novp /
 * dax_fill_noblob) and the first 8 of such big pagers are printed. um_dax_cs_diag() prints a rejected page's chain.
 */
uint64_t um_dax_st_fill_novp, um_dax_st_fill_noblob;
uint64_t um_dax_st_map_novref;           /* first mappings that could not take the vnode usecount */
static uint32_t um_dax_ev_n, um_dax_ev_sc_n, um_dax_fillrep_n;
/*
 * Diagnostics only (for a rejected page of a pager that had its signature the whole time):
 *  - um_dax_st_fill_nohash: fills where the vnode had blobs but cs_validate_page found no hash (the page is inserted
 *    unvalidated, as stock would); the first 8 are printed.
 *  - um_dax_st_cs_reset[site]: stock code cleared vmp_cs_validated on a private page (vm-um-dax-cs-diag.patch calls
 *    um_dax_cs_reset_note() just before): 0 upl commit (IO wire, clear dirty), 1 upl commit, 2 memory_object_control_
 *    uiomove, 3 vm_fault_cs_clear; [4] of those, DAX window pages. Stock revalidates such a page at the next fault only
 *    for code_signed objects, and a DAX object is not one. The first 8 are printed with a backtrace.
 *  - um_srp_fill_pages / um_srp_fill_raced: slide-window pages made with their cs bits in one lock hold, and fills
 *    that found the page already there (vm_shared_region_pager.c).
 */
uint64_t um_dax_st_fill_nohash, um_dax_st_fill_nohash_cov, um_dax_st_cs_reset[5], um_srp_fill_pages, um_srp_fill_raced;
static uint32_t um_dax_nohash_n, um_dax_nohash_cov_n, um_dax_reset_n;
#ifndef MAXPATHLEN
#define MAXPATHLEN 1024         /* sys/param.h (not on the osfmk include path) */
#endif
extern int vn_getpath(struct vnode *vp, char *pathbuf, int *len);
#define UM_DAX_EV_MIN (32ULL << 20)
static void um_dax_ev(um_dax_pager_t p, const char *what, uint64_t a, uint64_t b);

static void          um_dax_pager_reference(memory_object_t);
static void          um_dax_pager_deallocate(memory_object_t);
static kern_return_t um_dax_pager_init(memory_object_t, memory_object_control_t, memory_object_cluster_size_t);
static kern_return_t um_dax_pager_terminate(memory_object_t);
static kern_return_t um_dax_pager_data_request(memory_object_t, memory_object_offset_t, memory_object_cluster_size_t,
    vm_prot_t, memory_object_fault_info_t);
static kern_return_t um_dax_pager_data_return(memory_object_t, memory_object_offset_t, memory_object_cluster_size_t,
    memory_object_offset_t *, int *, boolean_t, boolean_t, int);
static kern_return_t um_dax_pager_data_initialize(memory_object_t, memory_object_offset_t, memory_object_cluster_size_t);
static kern_return_t um_dax_pager_map(memory_object_t, vm_prot_t);
static kern_return_t um_dax_pager_last_unmap(memory_object_t);

const struct memory_object_pager_ops um_dax_pager_ops = {
	.memory_object_reference = um_dax_pager_reference,
	.memory_object_deallocate = um_dax_pager_deallocate,
	.memory_object_init = um_dax_pager_init,
	.memory_object_terminate = um_dax_pager_terminate,
	.memory_object_data_request = um_dax_pager_data_request,
	.memory_object_data_return = um_dax_pager_data_return,
	.memory_object_data_initialize = um_dax_pager_data_initialize,
	.memory_object_map = um_dax_pager_map,
	.memory_object_last_unmap = um_dax_pager_last_unmap,
	.memory_object_backing_object = NULL,
	.memory_object_pager_name = "um dax pager"
};

LCK_MTX_DECLARE(um_dax_reg_lock, &um_dax_lck_grp);
#define UM_DAX_NBUCKET 512
static um_dax_pager_t um_dax_reg[UM_DAX_NBUCKET];

static inline um_dax_pager_t
um_dax_lookup_pager(memory_object_t mo)
{
	return (mo != MEMORY_OBJECT_NULL && mo->mo_pager_ops == &um_dax_pager_ops) ? (um_dax_pager_t)mo : NULL;
}

/*
 * Shared slid pages, strict variant: a shared cache file mapped through DAX has this pager, not a vnode
 * pager, at the bottom of the slide pager's backing chain. Returns 0 and the pager's vnode with an iocount (the caller
 * vnode_put()s it), ENOENT if mo is not a DAX pager or is detached, else vnode_getwithvid's error. The caller holds
 * a reference on mo.
 */
#ifndef ENOENT
#define ENOENT 2                /* bsd/sys/errno.h (not on the osfmk include path) */
#endif
int um_dax_pager_vnode_get(memory_object_t mo, struct vnode **vpp);
int
um_dax_pager_vnode_get(memory_object_t mo, struct vnode **vpp)
{
	um_dax_pager_t p = um_dax_lookup_pager(mo);
	struct vnode *vp;
	uint32_t vid;
	int err;

	*vpp = NULL;
	if (p == NULL) {
		return ENOENT;
	}
	lck_mtx_lock(&p->lock);
	vp = p->vp;
	vid = p->vid;
	lck_mtx_unlock(&p->lock);
	if (vp == NULL) {
		return ENOENT;
	}
	err = vnode_getwithvid(vp, vid);
	if (err == 0) {
		*vpp = vp;
	}
	return err;
}

static inline uint32_t
um_dax_bucket(struct vnode *vp)
{
	uintptr_t v = (uintptr_t)vp;
	return (uint32_t)((v >> 4) ^ (v >> 13)) & (UM_DAX_NBUCKET - 1);
}

static void
um_dax_pager_reference(memory_object_t mo)
{
	um_dax_pager_t p = um_dax_lookup_pager(mo);
	os_ref_retain_raw(&p->hdr.mo_ref, NULL);
}

static void
um_dax_ev(um_dax_pager_t p, const char *what, uint64_t a, uint64_t b)
{
	if (p == NULL || p->size < UM_DAX_EV_MIN ||
	    (p->sc ? os_atomic_inc_orig(&um_dax_ev_sc_n, relaxed) >= 1000 : os_atomic_inc_orig(&um_dax_ev_n, relaxed) >= 120)) {
		return;
	}
	uintptr_t bt[12] = { };
	uint64_t ns;
	struct vnode *vp = p->vp;

	(void)backtrace(bt, 12, NULL, NULL);
	absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
	printf("xnu-um dax ev %llu.%03llu %s: p %p vp %p vid %u/%u pa 0x%llx size 0x%llx blobs %d/%d mapped %d vref %d "
	    "det %d ref %u a 0x%llx b 0x%llx thr %p bt %lx %lx %lx %lx\n", ns / 1000000000ULL, (ns / 1000000ULL) % 1000, what,
	    p, vp, p->vid, vp != NULL ? vnode_vid(vp) : 0, p->pa, p->size, p->had_blobs,
	    vp != NULL && ubc_get_cs_blobs(vp) != NULL, p->is_mapped, p->vref, p->detached,
	    os_ref_get_count_raw(&p->hdr.mo_ref), a, b, current_thread(), bt[2], bt[3], bt[4], bt[5]);
	if (p->sc) {
		printf("xnu-um dax ev+ %s: p %p sc bt %lx %lx %lx %lx %lx %lx\n", what, p, bt[6], bt[7], bt[8], bt[9], bt[10],
		    bt[11]);
	}
}

uint64_t um_dax_st_freed;   /* pagers freed, their host extent given back */

static void
um_dax_pager_deallocate(memory_object_t mo)
{
	um_dax_pager_t p = um_dax_lookup_pager(mo);
	os_ref_count_t n = os_ref_release_raw(&p->hdr.mo_ref, NULL);

	if (n == 1) {
		/* only the VM object's reference is left: destroy the object, which drops the last one */
		assert(!p->is_mapped);
		vm_object_t o = memory_object_control_to_vm_object(p->hdr.mo_control);
		if (o != VM_OBJECT_NULL && p->hdr.mo_last_unmap_ctid != thread_get_ctid(current_thread()) &&
		    os_ref_get_count_raw(&o->ref_count) > 1) {
			/* diagnostic: destroyed while something besides the name still references the object */
			if (os_atomic_inc_orig(&um_dax_st_destroy_busy, relaxed) < 8) {
				printf("xnu-um dax: pager %p (pa 0x%llx size 0x%llx) destroyed with object %p ref_count %u\n", p,
				    p->pa, p->size, o, os_ref_get_count_raw(&o->ref_count));
			}
		}
		um_dax_ev(p, "destroy", o != VM_OBJECT_NULL ? os_ref_get_count_raw(&o->ref_count) : 0,
		    p->hdr.mo_last_unmap_ctid == thread_get_ctid(current_thread()));
		memory_object_destroy(p->hdr.mo_control, VM_OBJECT_DESTROY_PAGER);
	} else if (n == 0) {
		if (p->hdr.mo_control != MEMORY_OBJECT_CONTROL_NULL) {
			memory_object_control_deallocate(p->hdr.mo_control);
			p->hdr.mo_control = MEMORY_OBJECT_CONTROL_NULL;
		}
		um_dax_pv_release(p->pa, p->size, p->used);     /* before the host may reuse the range */
		if (um_dax_unmap_op != NULL) {
			(void)um_ops->hfs_dax_unmap(p->pa, p->size);
		}
		um_dax_tails_release(p->tail, p->ntail);
		lck_mtx_destroy(&p->lock, &um_dax_lck_grp);
		kfree_type(struct um_dax_pager, p);
		os_atomic_inc(&um_dax_st_freed, relaxed);
	}
}

static kern_return_t
um_dax_pager_init(memory_object_t mo, memory_object_control_t control, __unused memory_object_cluster_size_t pg_size)
{
	um_dax_pager_t p = um_dax_lookup_pager(mo);
	memory_object_attr_info_data_t attributes;
	vm_object_t object;

	if (control == MEMORY_OBJECT_CONTROL_NULL) {
		return KERN_INVALID_ARGUMENT;
	}
	memory_object_control_reference(control);
	p->hdr.mo_control = control;
	object = memory_object_control_to_vm_object(control);
	vm_object_lock(object);
	VM_OBJECT_SET_PRIVATE(object, TRUE);
	vm_object_unlock(object);
	/* like a vnode object: delayed copy for MAP_PRIVATE / copy=TRUE shared-region mappings */
	attributes.copy_strategy = MEMORY_OBJECT_COPY_DELAY;
	attributes.cluster_size = PAGE_SIZE;
	attributes.may_cache_object = FALSE;
	attributes.temporary = TRUE;
	if (memory_object_change_attributes(control, MEMORY_OBJECT_ATTRIBUTE_INFO, (memory_object_info_t)&attributes,
	    MEMORY_OBJECT_ATTR_INFO_COUNT) != KERN_SUCCESS) {
		panic("um_dax_pager_init: memory_object_change_attributes failed");
	}
	return KERN_SUCCESS;
}

static kern_return_t
um_dax_pager_terminate(__unused memory_object_t mo)
{
	return KERN_SUCCESS;
}

static kern_return_t
um_dax_pager_data_return(__unused memory_object_t mo, __unused memory_object_offset_t offset,
    __unused memory_object_cluster_size_t cnt, __unused memory_object_offset_t *resid, __unused int *io_error,
    __unused boolean_t dirty, __unused boolean_t kernel_copy, __unused int upl_flags)
{
	/* only the rewritten SIDT copies are ordinary pages; they are clean and re-made on the next fault */
	return KERN_SUCCESS;
}

static kern_return_t
um_dax_pager_data_initialize(__unused memory_object_t mo, __unused memory_object_offset_t offset,
    __unused memory_object_cluster_size_t cnt)
{
	panic("um_dax_pager_data_initialize");
}

static kern_return_t
um_dax_pager_map(memory_object_t mo, __unused vm_prot_t prot)
{
	um_dax_pager_t p = um_dax_lookup_pager(mo);
	bool take = false;

	lck_mtx_lock(&p->lock);
	if (!p->is_mapped) {
		p->is_mapped = true;
		take = true;
	}
	lck_mtx_unlock(&p->lock);
	if (take) {
		/* first mapping: hold the pager, and the vnode like ubc_map does, until the last unmap */
		um_dax_pager_reference(mo);
		struct vnode *vp = os_atomic_load(&p->vp, relaxed);
		int gerr = vp != NULL ? vnode_getwithvid(vp, p->vid) : -1;
		if (gerr == 0) {
			/* vnode_ref fails (ENOENT) on a draining / terminating vnode; a vref we never took would
			   later drop somebody else's usecount in um_dax_pager_last_unmap */
			gerr = vnode_ref(vp);
			(void)vnode_put(vp);
			if (gerr == 0) {
				lck_mtx_lock(&p->lock);
				p->vref_vp = vp;
				p->vref = true;
				lck_mtx_unlock(&p->lock);
			}
		}
		if (gerr != 0) {
			os_atomic_inc(&um_dax_st_map_novref, relaxed);
		}
		um_dax_ev(p, "map", (uint64_t)(int64_t)gerr, 0);
	}
	return KERN_SUCCESS;
}

static kern_return_t
um_dax_pager_last_unmap(memory_object_t mo)
{
	um_dax_pager_t p = um_dax_lookup_pager(mo);
	bool drop = false, vref = false;
	struct vnode *vref_vp = NULL;

	lck_mtx_lock(&p->lock);
	if (p->is_mapped) {
		p->is_mapped = false;
		drop = true;
		vref = p->vref;
		vref_vp = p->vref_vp;
		p->vref = false;
		p->vref_vp = NULL;
	}
	lck_mtx_unlock(&p->lock);
	if (drop) {
		vm_object_t o = memory_object_control_to_vm_object(p->hdr.mo_control);
		um_dax_ev(p, "last_unmap", o != VM_OBJECT_NULL ? os_ref_get_count_raw(&o->ref_count) : 0, vref);
	}
	if (vref && __improbable(um_fs_on)) {
		um_fs_dax_unmapped(vref_vp, p->vid);
	}
	if (vref) {
		/* not p->vp: a forced unmount reclaims a mapped vnode (vp is NULL then); our usecount keeps its memory */
		(void)vnode_rele(vref_vp);
	}
	if (drop) {
		um_dax_pager_deallocate(mo);
	}
	return KERN_SUCCESS;
}

/*
 * Window pages with the pattern of um_sidt.c and no passed signature check: they stay as they are. If such a page is x86_64 code after all, it
 * reads the host's CPU number (4095). So the pages are noted here by the fill, and pmap_enter_options says when one is entered executable. For
 * counting only: past UM_DAX_LEFT pages the fills are still counted, the use as code is not. Entries are written under um_dax_left_lock and read
 * without it: pn last. A page is noted before it is in its object, so no pmap can have it earlier.
 * A log line is a hint, not proof: a window page that later belongs to another file without the pattern, or to a signed one, is still counted and
 * named as the old file's. Neighbours entered by fault-around are seen too: vm_fault_um_around enters them through vm_fault_enter and
 * pmap_enter_options.
 */
#define UM_DAX_LEFT 64
#define UM_DAX_LEFT_SAY 8       /* lines in one boot, one for each file */
static struct um_dax_left {
	struct vnode *vp;       /* compared only, never followed */
	uint64_t      page;     /* of the file */
	uint32_t      vid, pn;
	uint32_t      code;     /* entered executable */
	bool          said;
	char          name[96];
} um_dax_left[UM_DAX_LEFT];
static uint32_t um_dax_left_n, um_dax_left_said;
static LCK_MTX_DECLARE(um_dax_left_lock, &um_dax_lck_grp);
static thread_call_data_t um_dax_left_tc;
uint64_t um_dax_st_sidt_left, um_dax_st_sidt_left_code;

static void
um_dax_left_note(struct vnode *vp, memory_object_offset_t off, uint64_t pa)
{
	const uint32_t pn = (uint32_t)atop_64(pa), vid = vnode_vid(vp);
	struct um_dax_left *l = NULL;
	char *path;
	int len = MAXPATHLEN;

	os_atomic_inc(&um_dax_st_sidt_left, relaxed);
	for (uint32_t i = 0, n = os_atomic_load(&um_dax_left_n, acquire); i < n; i++) {
		if (os_atomic_load(&um_dax_left[i].pn, acquire) == pn && um_dax_left[i].vp == vp && um_dax_left[i].vid == vid) {
			return;         /* filled again */
		}
	}
	if (os_atomic_load(&um_dax_left_n, relaxed) == UM_DAX_LEFT) {
		return;
	}
	path = kalloc_data(MAXPATHLEN, Z_WAITOK | Z_ZERO);
	if (path != NULL && vn_getpath(vp, path, &len) != 0) {
		strlcpy(path, "?", MAXPATHLEN);
	}
	lck_mtx_lock(&um_dax_left_lock);
	for (uint32_t i = 0; i < um_dax_left_n; i++) {
		if (um_dax_left[i].pn == pn) {
			if (um_dax_left[i].vp == vp && um_dax_left[i].vid == vid) {
				goto out;
			}
			os_atomic_store(&um_dax_left[i].pn, 0, relaxed);        /* the window page belongs to another file now */
		}
	}
	if (um_dax_left_n < UM_DAX_LEFT) {
		l = &um_dax_left[um_dax_left_n];
		l->vp = vp;
		l->vid = vid;
		l->page = off >> PAGE_SHIFT;
		strlcpy(l->name, path == NULL ? "?" : strlen(path) < sizeof(l->name) ? path : path + strlen(path) - (sizeof(l->name) - 1),
		    sizeof(l->name));
		os_atomic_store(&l->pn, pn, release);
		os_atomic_store(&um_dax_left_n, um_dax_left_n + 1, release);
	}
out:
	lck_mtx_unlock(&um_dax_left_lock);
	if (path != NULL) {
		kfree_data(path, MAXPATHLEN);
	}
}

/* pmap_enter_options: a window page is entered executable into a user pmap. The object is locked: no lock of ours, nothing is printed here */
void um_dax_left_code(uint32_t pn);
void
um_dax_left_code(uint32_t pn)
{
	for (uint32_t i = 0, n = os_atomic_load(&um_dax_left_n, acquire); __improbable(i < n); i++) {
		if (os_atomic_load(&um_dax_left[i].pn, acquire) == pn) {
			if (os_atomic_load(&um_dax_left[i].code, relaxed) == 0 && os_atomic_xchg(&um_dax_left[i].code, 1, relaxed) == 0) {
				os_atomic_inc(&um_dax_st_sidt_left_code, relaxed);
				(void)thread_call_enter(&um_dax_left_tc);
			}
			return;
		}
	}
}

static void
um_dax_left_say(__unused thread_call_param_t p0, __unused thread_call_param_t p1)
{
	for (uint32_t i = 0, n = os_atomic_load(&um_dax_left_n, acquire); i < n; i++) {
		struct um_dax_left *const l = &um_dax_left[i];
		bool said = false;

		if (os_atomic_load(&l->code, relaxed) == 0 || l->said) {
			continue;
		}
		for (uint32_t k = 0; k < n && !said; k++) {
			said = um_dax_left[k].said && um_dax_left[k].vp == l->vp && um_dax_left[k].vid == l->vid;
		}
		l->said = true;
		if (!said && um_dax_left_said < UM_DAX_LEFT_SAY) {
			um_dax_left_said++;
			printf("xnu-um dax: code without a passed signature check holds the CPU number pattern and is not rewritten: \"%s\" page %llu\n",
			    l->name, l->page);
		}
	}
}

/*
 * um_cs16k: the vnode still has the record list this pager was made with. The address alone does not say so: the records may
 * have been freed and a new one put at the same place. The free raises the count first, so: list first, then the count.
 * The count is for all files: a free elsewhere makes this say no too, which only costs a new pager.
 */
static bool
um_dax_cs_same(um_dax_pager_t p, struct vnode *vp)
{
	struct cs_blob *head = ubc_get_cs_blobs(vp);

	if (head == NULL && p->cs_head == NULL) {
		return true;    /* no record then and now: no address that could have been used again */
	}
	os_atomic_thread_fence(acquire);
	return head == p->cs_head && os_atomic_load(&um_cs_free_gen, relaxed) == p->cs_gen;
}

static TUNABLE(uint32_t, um_fmap, "um_fmap", 0);
static TUNABLE(uint32_t, um_fmap_fill, "um_fmap_fill", 16);
/* neighbours: kept, no signature, 16 KiB blocks, not good, CPU number, kept but not fully checked when read back (must stay 0) */
uint64_t um_fmap_st[6];
uint64_t um_fmap_fill_max;      /* the longest fill with neighbours, absolute time */
/* neighbours not in Linux's page cache; looks there; looks it did not answer; fills; their time, and their processor time in ns; fills of 10 ms and more */
uint64_t um_fmap_ft[7];
extern int um_fmap_cs_kind(struct vnode *vp, uint64_t off);     /* um_fmap_bsd.c */
struct um_fmap_time { uint64_t t, look, touch, check, insert; };        /* one fill: the last reading of the clock, and where the time went */
#define UM_FMAP_LAP(ft, f) do { if ((ft) != NULL) { const uint64_t now_ = mach_absolute_time(); (ft)->f += now_ - (ft)->t; (ft)->t = now_; } } while (0)

/* pages that one fault of a file loads and checks; a power of two, 1: only its own */
uint32_t
um_fmap_ahead(void)
{
	const uint32_t n = MIN(um_fmap_fill, 64);

	return um_ip_on != 0 && um_fmap == 1 && n > 1 && UM_SLOT_OPS_HAS(um_slot_ops, dax_resident) &&
	       UM_SLOT_OPS_HAS(um_slot_ops, thread_use) ? 1u << (31 - __builtin_clz(n)) : 1;
}

/* one line in the log when the switch is set: on, or why not. From um_dax_start without the in-process mode, else from um_ip_enable */
void um_fmap_enable(void);
void
um_fmap_enable(void)
{
	if (um_fmap != 1) {
		return;
	}
	if (um_fmap_ahead() > 1) {
		printf("xnu-um fmap: on, %u pages\n", um_fmap_ahead());
	} else {
		printf("xnu-um fmap: off, %s; every page waits for its own touch, as without um_fmap=1\n",
		    um_ip_on == 0 ? "it needs um_inproc=1" : um_fmap_fill < 2 ? "um_fmap_fill is below 2" : "the host has no dax_resident / thread_use");
	}
}

/* a fill that began at t0 with the host thread's figures u0 is done */
static void
um_fmap_note_time(uint64_t t0, const uint64_t u0[4], const struct um_fmap_time *ft, memory_object_offset_t off)
{
	const uint64_t dt = mach_absolute_time() - t0;
	uint64_t u[4], ns[5], cpu;

	um_slot_ops->thread_use(u);
	os_atomic_max(&um_fmap_fill_max, dt, relaxed);
	os_atomic_inc(&um_fmap_ft[3], relaxed);
	os_atomic_add(&um_fmap_ft[4], dt, relaxed);
	absolutetime_to_nanoseconds(dt, &ns[0]);
	/* a thread that slept here may go on on another host thread, whose figures are not these: such a sample is dropped */
	cpu = u[0] >= u0[0] && u[0] - u0[0] <= ns[0] + 10 * NSEC_PER_MSEC ? u[0] - u0[0] : 0;
	os_atomic_add(&um_fmap_ft[5], cpu, relaxed);
	if (__improbable(ns[0] >= 10 * NSEC_PER_MSEC) && os_atomic_inc_orig(&um_fmap_ft[6], relaxed) < 16) {
		absolutetime_to_nanoseconds(ft->look, &ns[1]);
		absolutetime_to_nanoseconds(ft->touch, &ns[2]);
		absolutetime_to_nanoseconds(ft->check, &ns[3]);
		absolutetime_to_nanoseconds(ft->insert, &ns[4]);
		printf("xnu-um fmap: slow fill at 0x%llx: %llu us: look %llu touch %llu check %llu insert %llu; processor %llu us, waited %llu, "
		    "put aside %llu, disk faults %llu\n", off, ns[0] / 1000, ns[1] / 1000, ns[2] / 1000, ns[3] / 1000, ns[4] / 1000,
		    cpu / 1000, u[1] - u0[1], u[2] - u0[2], u[3] - u0[3]);
	}
}

/*
 * The neighbours in [lo, hi) of the request [offset, offset + length) that a check may take now: bit i is the page at lo + i.
 * They are absent from the object, have a signature with blocks of a page or less, and are in Linux's page cache. The host is
 * asked once, and only when there is something to take; no answer: none.
 */
static uint64_t
um_fmap_take(uint64_t base, vm_object_t object, struct vnode *vp, memory_object_offset_t lo, memory_object_offset_t hi,
    memory_object_offset_t offset, memory_object_cluster_size_t length)
{
	const uint32_t n = (uint32_t)MIN(atop_64(hi - lo), 64);
	uint64_t want = 0, in = 0;

	vm_object_lock(object);
	for (uint32_t i = 0; i < n; i++) {
		const memory_object_offset_t o = lo + ptoa_64(i);
		if ((o < trunc_page_64(offset) || o >= offset + length) && vm_page_lookup(object, o) == VM_PAGE_NULL) {
			want |= 1ull << i;
		}
	}
	vm_object_unlock(object);
	for (uint64_t w = want; w != 0; w &= w - 1) {
		/* without a signature nothing can be validated; one page is not enough to check a 16 KiB block */
		const int kind = um_fmap_cs_kind(vp, lo + ptoa_64(__builtin_ctzll(w)));
		if (kind != 1) {
			os_atomic_inc(&um_fmap_st[kind == 0 ? 1 : 2], relaxed);
			want &= ~(w & -w);
		}
	}
	if (want == 0) {
		return 0;
	}
	os_atomic_inc(&um_fmap_ft[1], relaxed);
	if (um_slot_ops->dax_resident(base + lo, n, &in) != 0) {
		os_atomic_inc(&um_fmap_ft[2], relaxed);
		return 0;
	}
	os_atomic_add(&um_fmap_ft[0], (uint64_t)__builtin_popcountll(want & ~in), relaxed);
	return want & in;
}

/*
 * one window page into the object at off (object unlocked, paging in progress); false: past eof
 * win_first, win_end: file bytes of this extent, from the same snapshot as base; used only with um_cs16k
 * ahead: nobody has touched this page (um_fmap, um_fmap_take): it goes in only when it is fully validated, not tainted, may be
 * executed and needs no copy
 * ft: where the time goes, NULL: nobody asks
 */
static void
um_dax_fill_page(uint64_t base, vm_object_t object, struct vnode *vp, memory_object_offset_t off, uint64_t win_first,
    uint64_t win_end, bool ahead, struct um_fmap_time *ft)
{
	struct cs_blob *blobs = NULL;
	bool large = false;     /* the page's signature record has 16 KiB blocks */
	vm_page_t m;
	uint64_t pa = base + off;
	const uint8_t *kva = (const uint8_t *)um_phystokv(pa);
	int validated = 0, tainted = 0, nx = 0;
	bool sidt;

	vm_object_lock(object);
	m = vm_page_lookup(object, off);
	vm_object_unlock(object);
	if (m != VM_PAGE_NULL) {
		return;         /* already there (another fault, or a pre-populated neighbour) */
	}
	UM_FMAP_LAP(ft, insert);
	if (ft != NULL) {
		(void)*(volatile const uint8_t *)kva;   /* the host's fault for the page, apart from the check */
		UM_FMAP_LAP(ft, touch);
	}
	/* a page with a CPU number would need a copy. Asked before the hash: an absent neighbour is tried at each fault beside it */
	if (ahead && um_sidt_page_has_site(kva)) {
		UM_FMAP_LAP(ft, check);
		os_atomic_inc(&um_fmap_st[4], relaxed);
		return;
	}
	if (vp != NULL && (blobs = ubc_get_cs_blobs(vp)) != NULL) {
		if (__improbable(um_cs16k)) {
			um_cs_validate_fill(blobs, off, kva, win_first, win_end, &validated, &tainted, &nx, &large);
		} else {
			cs_validate_page(vp, NULL, off, kva, &validated, &tainted, &nx);
		}
		os_atomic_inc(&um_dax_st_validated, relaxed);
		if (ahead && (validated != VMP_CS_ALL_TRUE || tainted != 0 || nx != 0)) {
			UM_FMAP_LAP(ft, check);
			os_atomic_inc(&um_fmap_st[3], relaxed);
			return;
		}
		if (__improbable(validated == 0)) {
			/* outside every blob's range (another slice of a fat file, past codeLimit: as stock, the page
			   is just unvalidated) vs inside a blob's range with no hash (a page of a signed file left unvalidated) */
			const bool cov = ubc_cs_blob_get(vp, -1, -1, (off_t)off) != NULL;
			os_atomic_inc(&um_dax_st_fill_nohash, relaxed);
			if (cov) {
				os_atomic_inc(&um_dax_st_fill_nohash_cov, relaxed);
			}
			if (os_atomic_inc_orig(cov ? &um_dax_nohash_cov_n : &um_dax_nohash_n, relaxed) < 8) {
				char *path = kalloc_data(MAXPATHLEN, Z_WAITOK | Z_ZERO);
				int len = MAXPATHLEN;
				if (path != NULL && vn_getpath(vp, path, &len) != 0) {
					strlcpy(path, "?", MAXPATHLEN);
				}
				printf("xnu-um dax: fill with no hash (%s): \"%s\" off 0x%llx object %p pa 0x%llx tainted %d nx %d\n",
				    cov ? "INSIDE a blob's range" : "outside every blob", path != NULL ? path : "?", off, object, pa,
				    tainted, nx);
				if (path != NULL) {
					kfree_data(path, MAXPATHLEN);
				}
			}
		}
	} else if (ahead) {
		UM_FMAP_LAP(ft, check);
		os_atomic_inc(&um_fmap_st[1], relaxed);
		return;         /* the signature went away since the look above */
	} else {
		os_atomic_inc(vp == NULL ? &um_dax_st_fill_novp : &um_dax_st_fill_noblob, relaxed);
		if (object->vo_size >= UM_DAX_EV_MIN && os_atomic_inc_orig(&um_dax_fillrep_n, relaxed) < 8) {
			printf("xnu-um dax: unvalidated fill: object %p off 0x%llx pa 0x%llx vp %p (%s)\n", object, off, pa, vp,
			    vp == NULL ? "no vnode" : "no signature");
		}
	}
	sidt = um_sidt_page_has_site(kva);
	if (ahead && sidt) {
		return;         /* changed since the look above */
	}
	UM_FMAP_LAP(ft, check);
	if (__improbable(large) && sidt) {
		/* um_cs16k: no rewrite of the checked bytes of a 16 KiB record. Meant for arm64 code, never run by this CPU;
		   not shown that no x86_64 code has such a record: an open point, see docs/macos27.md */
		os_atomic_inc(&um_cs16k_sidt_skipped, relaxed);
		sidt = false;
	}
	if (sidt && __improbable(um_a64exec_on != 0) && blobs != NULL && um_a64exec_arm64_record(blobs, vp, off, kva, win_first, win_end)) {
		os_atomic_inc(&um_cs16k_sidt_skipped, relaxed);
		sidt = false;
	}
	if (sidt && (validated == 0 || tainted != 0)) {
		um_dax_left_note(vp, off, pa);  /* not known to be code: as in the file */
		sidt = false;
	}
	if (!sidt) {
		/*
		 * Make the private page and attach the validation result in one object lock hold.
		 * vm_object_populate_with_private inserted it not busy and dropped the lock before the bits were set
		 * below, so a concurrent fault in another task (shared cache pages are mapped everywhere, and a cluster
		 * fills neighbours of other faults) could find the page resident with cs_validated 0. vm_page_validate_cs
		 * cannot validate a DAX page afterwards (the pager is not a vnode pager), so that fault rejected the page.
		 */
		if (!object->private) {
			return;
		}
		vm_object_lock(object);
		if (vm_page_lookup(object, off + object->paging_offset) != VM_PAGE_NULL) {
			vm_object_unlock(object);
			return;         /* another fill got there first */
		}
		m = vm_page_create_private((ppnum_t)atop_64(pa));
		m->vmp_unusual = TRUE;
		m->vmp_busy = FALSE;
		m->vmp_cs_validated = (unsigned)validated;
		m->vmp_cs_tainted = (unsigned)tainted;
		m->vmp_cs_nx = (unsigned)nx;
		vm_page_insert(m, object, off + object->paging_offset);
		const bool whole = m->vmp_cs_validated == VMP_CS_ALL_TRUE && m->vmp_cs_tainted == 0 && m->vmp_cs_nx == 0;
		vm_object_unlock(object);
		UM_FMAP_LAP(ft, insert);
		os_atomic_inc(&um_dax_st_pages, relaxed);
		if (ahead) {
			os_atomic_inc(&um_fmap_st[whole ? 0 : 5], relaxed);
		}
		return;
	} else {
		/* window pages are read-only: a page with an _os_cpu_number site gets a RAM copy to rewrite */
		vm_page_t r = vm_page_grab_options(VM_PAGE_GRAB_OPTIONS_NONE);
		if (r == VM_PAGE_NULL) {
			return;         /* the fault retries */
		}
		memcpy(um_phystokv(ptoa_64(VM_PAGE_GET_PHYS_PAGE(r))), kva, PAGE_SIZE);
		um_sidt_rewrite_page((uint8_t *)um_phystokv(ptoa_64(VM_PAGE_GET_PHYS_PAGE(r))));
		vm_object_lock(object);
		if (vm_page_lookup(object, off) != VM_PAGE_NULL) {
			vm_object_unlock(object);
			VM_PAGE_FREE(r);
			return;
		}
		vm_page_insert(r, object, off);
		r->vmp_dirty = FALSE;
		r->vmp_cs_validated = (unsigned)validated;
		r->vmp_cs_tainted = (unsigned)tainted;
		r->vmp_cs_nx = (unsigned)nx;
		vm_page_wakeup_done(object, r);
		vm_page_lockspin_queues();
		vm_page_activate(r);
		vm_page_unlock_queues();
		vm_object_unlock(object);
		UM_FMAP_LAP(ft, insert);
		os_atomic_inc(&um_dax_st_sidt, relaxed);
		os_atomic_inc(&um_dax_st_pages, relaxed);
		return;
	}
}

/*
 * A pager follows its file as it grows, also under mappings made before (stock maps new pages of a grown file
 * through an old mapping; here they failed with SIGBUS). Only eof and the extents move here: nothing is filled, entered
 * or checked, and a page is still filled and validated by um_dax_fill_page alone.
 *
 * A file that has a signature or starts like a Mach-O or fat file does not follow: such a pager keeps the page end it
 * was made with, and the next mapping gets a new pager, as before.
 *
 * eof never passes the host file's end, so no window page behind that end is ever touched (it would be a host SIGBUS).
 * The guest's EOF and the host's are read under p->lock. A shrinking truncate lowers the guest's EOF, then eof through
 * um_dax_zap (which takes this lock, waits for fills in progress and drops the pages), and only then shortens the host
 * file; so a size from before the truncate is either undone by the zap or not seen here.
 */
uint64_t um_dax_st_grow[5];     /* followed past the first page end; extents added; refused: may be code, or replaced; refused: host; not on the host in time */
#define UM_DAX_LATE_MS  5000

static int
um_dax_file_size(struct vnode *vp, uint64_t known, um_hfd_t *hfd, uint64_t *size, uint32_t *mutated)
{
	*mutated = 0;
	return umhfs_dax_size != NULL ? umhfs_dax_size(vp, known, hfd, size, mutated) : umhfs_dax_info(vp, hfd, size);
}

static bool
um_dax_may_follow(um_dax_pager_t p, struct vnode *vp)
{
	uint32_t m;

	if (p->detached || p->sc || p->had_blobs || p->vp != vp || ubc_get_cs_blobs(vp) != NULL || p->eof < sizeof(m)) {
		return false;
	}
	m = *(volatile const uint32_t *)um_phystokv(p->pa);
	return m != 0xfeedface && m != 0xfeedfacf && m != 0xcefaedfe && m != 0xcffaedfe &&
	       m != 0xcafebabe && m != 0xcafebabf && m != 0xbebafeca && m != 0xbfbafeca;
}

static inline uint64_t
um_dax_cover(um_dax_pager_t p)
{
	return p->ntail != 0 ? p->tail[p->ntail - 1].start + p->tail[p->ntail - 1].size : p->size;
}

/* p->lock held, vp with an iocount or usecount. False: the file is longer than this pager can ever show */
static bool
um_dax_grow_locked(um_dax_pager_t p, struct vnode *vp)
{
	um_hfd_t hfd;
	uint64_t size, cover, pa;
	uint32_t mutated;

	LCK_MTX_ASSERT(&p->lock, LCK_MTX_ASSERT_OWNED);
	if (um_dax_file_size(vp, p->eof, &hfd, &size, &mutated) != 0) {
		return false;
	}
	if (size <= p->eof) {
		return true;
	}
	if (round_page_64(size) <= p->fend) {
		p->eof = size;          /* within the pages it had when the pager was made: as before */
		return true;
	}
	if (!um_dax_may_follow(p, vp)) {
		p->eof = MAX(p->eof, p->fend);
		os_atomic_inc(&um_dax_st_grow[2], relaxed);
		return false;
	}
	if (!p->inode_ok) {
		return true;            /* the first write is still running: um_dax_zap will bring the file's own inode */
	}
	if (p->tail == NULL && p->size < size) {
		p->tail = kalloc_type(struct um_dax_tail, UM_DAX_NTAIL, Z_WAITOK | Z_ZERO | Z_NOFAIL);
	}
	cover = um_dax_cover(p);
	while (cover < size) {
		if (p->ntail == UM_DAX_NTAIL || um_ops->hfs_dax_map(hfd, cover, cover, &pa) != 0) {
			break;
		}
		if (!um_dax_pa_in(pa) || !um_dax_pa_in(pa + cover - 1)) {
			(void)um_ops->hfs_dax_unmap(pa, cover);
			break;
		}
		um_dax_extent_hold(pa, cover);
		p->tail[p->ntail++] = (struct um_dax_tail){ .start = cover, .pa = pa, .size = cover };
		os_atomic_inc(&um_dax_st_grow[1], relaxed);
		cover *= 2;
	}
	p->eof = MIN(size, cover);
	os_atomic_inc(cover < size ? &um_dax_st_grow[3] : &um_dax_st_grow[0], relaxed);
	return cover >= size;
}

/*
 * A fault past the end this pager knows, inside the guest's EOF: the file has grown. If its bytes are not on the host yet,
 * a write(2) is still running (it pushes each chunk before it copies the next one and before it returns): wait for it.
 * No push from here: the first page write of a file ends in um_dax_zap, which waits for this very fault. The zap swaps
 * the extent before it waits, and nothing the writer does before that needs this fault, so the two cannot wait for each
 * other. Past the guest's EOF: returns at once, the fault fails (SIGBUS), as before. No lock is held while it waits; the
 * fault holds its paging reference on this pager's object and an iocount on the vnode. False: the thread is being aborted
 * (killed, or a signal for an interruptible fault): the fault ends as interrupted and is taken again if the thread lives.
 */
static bool
um_dax_follow(um_dax_pager_t p, struct vnode *vp, uint64_t offset, int interruptible)
{
	for (uint32_t ms = 0;; ms++) {
		um_hfd_t hfd;
		uint64_t fsize;
		bool can, in;

		if (umhfs_dax_info(vp, &hfd, &fsize) != 0 || offset >= round_page_64(fsize)) {
			return true;
		}
		lck_mtx_lock(&p->lock);
		can = um_dax_grow_locked(p, vp);
		in = offset < round_page_64(p->eof);
		lck_mtx_unlock(&p->lock);
		if (in || !can) {
			return true;
		}
		if (ms == UM_DAX_LATE_MS) {
			os_atomic_inc(&um_dax_st_grow[4], relaxed);
			return true;
		}
		wait_result_t wr = assert_wait_timeout((event_t)&p->eof, interruptible, 1, NSEC_PER_MSEC);
		if (wr == THREAD_WAITING) {
			wr = thread_block(THREAD_CONTINUE_NULL);
		}
		if (wr == THREAD_INTERRUPTED || thread_should_abort(current_thread())) {
			return false;           /* the second: a kill also ends the wait of a kernel copy, whose fault is THREAD_UNINT */
		}
	}
}

/* the extents behind the first one go back to the host (their pages have left the object, or the object is gone) */
static void
um_dax_tails_release(struct um_dax_tail *t, uint32_t n)
{
	for (uint32_t i = 0; i < n; i++) {
		um_dax_pv_release(t[i].pa, t[i].size, t[i].used);
		(void)um_ops->hfs_dax_unmap(t[i].pa, t[i].size);
	}
	if (t != NULL) {
		kfree_type(struct um_dax_tail, UM_DAX_NTAIL, t);
	}
}

static kern_return_t
um_dax_pager_data_request(memory_object_t mo, memory_object_offset_t offset, memory_object_cluster_size_t length,
    __unused vm_prot_t prot, memory_object_fault_info_t fault_info)
{
	um_dax_pager_t p = um_dax_lookup_pager(mo);
	vm_object_t object = memory_object_control_to_vm_object(p->hdr.mo_control);
	memory_object_offset_t lo, hi, end;
	const uint32_t na = um_fmap_ahead();
	uint32_t cl = um_dax_cluster && __probable(um_ip_on == 0) ? um_dax_cluster : na;
	const uint64_t t0 = na > 1 ? mach_absolute_time() : 0;
	struct um_fmap_time ftime = { .t = t0 }, *const ft = na > 1 ? &ftime : NULL;
	uint64_t u0[4] = { 0 }, take = 0;
	struct vnode *vp = os_atomic_load(&p->vp, relaxed);     /* once: reclaim may clear it at any time */
	uint64_t base, first = 0, last, win_end;
	uint64_t *used = &p->used;
	bool have_vp = false;

	if (object == VM_OBJECT_NULL) {
		return KERN_FAILURE;
	}
	if (na > 1) {
		um_slot_ops->thread_use(u0);
	}
	if (offset >= round_page_64(os_atomic_load(&p->eof, relaxed)) && vp != NULL &&
	    vnode_getwithvid(vp, p->vid) == 0) {
		have_vp = true;
		if (!um_dax_follow(p, vp, offset, fault_info != NULL ? (int)((vm_object_fault_info_t)fault_info)->interruptible : THREAD_UNINT)) {
			(void)vnode_put(vp);
			return MACH_SEND_INTERRUPTED;   /* vm_fault_page: VM_FAULT_INTERRUPTED */
		}
	}
	/* a zap swaps the extent and then waits for paging in progress (this request), so a snapshot is enough */
	lck_mtx_lock(&p->lock);
	base = p->pa;
	last = p->size;
	for (uint32_t i = 0; i < p->ntail && offset >= last; i++) {
		first = p->tail[i].start;
		last = first + p->tail[i].size;
		base = p->tail[i].pa - first;
		used = &p->tail[i].used;
	}
	end = MIN(round_page_64(p->eof), last);
	win_end = MIN(p->eof, last);
	lo = MAX(offset & ~((memory_object_offset_t)cl * PAGE_SIZE - 1), first);
	hi = (offset & ~((memory_object_offset_t)cl * PAGE_SIZE - 1)) + (memory_object_offset_t)cl * PAGE_SIZE;
	if (hi < offset + length) {
		hi = round_page_64(offset + length);
	}
	if (hi > end) {
		hi = end;
	}
	if (offset < end && *used < hi - first) {
		*used = hi - first;
	}
	lck_mtx_unlock(&p->lock);
	if (offset >= end) {
		if (have_vp) {
			(void)vnode_put(vp);
		}
		/* past EOF (or past a truncation): KERN_MEMORY_ERROR for the faulting task, as Darwin does */
		os_atomic_inc(&um_dax_st_eof, relaxed);
		return KERN_FAILURE;
	}
	if (!have_vp && vp != NULL && vnode_getwithvid(vp, p->vid) != 0) {
		vp = NULL;
	}
	if (vp == NULL) {
		/*
		 * The file is gone (a forced unmount at shutdown reclaims a vnode that is still mapped): nothing can check the
		 * page any more, so it is not mapped. An error for the faulting task, as stock's vnode_pagein returns without
		 * ubc_info, and as past EOF above.
		 */
		os_atomic_inc(&um_dax_st_fill_novp, relaxed);
		if (os_atomic_inc_orig(&um_dax_fillrep_n, relaxed) < 8) {
			printf("xnu-um dax: no fill: object %p off 0x%llx pa 0x%llx: the vnode is gone\n", object, offset, base + offset);
		}
		return KERN_FAILURE;
	}
	um_dax_pv_ensure(base + lo, hi - lo);
	/* the requested page first (the fault waits for it), then its neighbours */
	ftime.t = na > 1 ? mach_absolute_time() : 0;
	um_dax_fill_page(base, object, vp, trunc_page_64(offset), first, win_end, false, ft);
	if (na > 1) {
		ftime.t = mach_absolute_time();
		take = um_fmap_take(base, object, vp, lo, hi, offset, length);
		UM_FMAP_LAP(ft, look);
	}
	for (memory_object_offset_t o = lo; o < hi; o += PAGE_SIZE) {
		const bool ahead = na > 1 && (o < trunc_page_64(offset) || o >= offset + length);
		if (o == trunc_page_64(offset) || (ahead && (atop_64(o - lo) >= 64 || ((take >> atop_64(o - lo)) & 1) == 0))) {
			continue;
		}
		um_dax_fill_page(base, object, vp, o, first, win_end, ahead, ft);
	}
	if (na > 1) {
		um_fmap_note_time(t0, u0, &ftime, offset);
	}
	if (vp != NULL) {
		(void)vnode_put(vp);
	}
	return KERN_SUCCESS;
}

/* ------------------------------------------------------------------ registry / UMHostFS */
static void
um_dax_start(void)
{
	uint32_t ip = 0;

	if (!PE_parse_boot_argn("um_inproc", &ip, sizeof(ip)) || ip == 0) {
		um_fmap_enable();
	}
	um_dax_map_op = um_hostop_v6(hfs_dax_map);
	um_dax_unmap_op = um_hostop_v6(hfs_dax_unmap);
	if (!um_dax_enable || um_dax_size == 0 || um_dax_map_op == NULL || um_dax_unmap_op == NULL ||
	    &umhfs_dax == NULL || umhfs_dax_info == NULL) {
		printf("xnu-um dax: off (%s)\n", !um_dax_enable ? "um_dax=0" : um_dax_size == 0 ? "no window" :
		    um_dax_map_op == NULL || um_dax_unmap_op == NULL ? "host has no hfs_dax_map" : "no UMHostFS");
		return;
	}
	/* 64 GiB window: 32k chunk pointers (256 KiB), above the Z_NOFAIL limit; a large kalloc without it */
	um_dax_pvdir = kalloc_type(struct umpv_dchunk *, (um_dax_npn >> UM_DAX_CHUNK_SHIFT) + 1, Z_WAITOK | Z_ZERO);
	um_dax_pvref = kalloc_data(((um_dax_npn >> UM_DAX_CHUNK_SHIFT) + 1) * sizeof(uint32_t), Z_WAITOK | Z_ZERO);
	if (um_dax_pvdir == NULL || um_dax_pvref == NULL) {
		printf("xnu-um dax: off (no memory for the pv directory)\n");
		return;
	}
	thread_call_setup_with_options(&um_dax_left_tc, um_dax_left_say, NULL, THREAD_CALL_PRIORITY_KERNEL, THREAD_CALL_OPTIONS_ONCE);
	um_dax_on = true;
	umhfs_dax = &um_dax_hooks;
	printf("xnu-um dax: window [%#llx, %#llx) %llu MiB, cluster %u pages\n", um_dax_base, um_dax_base + um_dax_size,
	    um_dax_size >> 20, um_dax_cluster);
}
STARTUP(EARLY_BOOT, STARTUP_RANK_LAST, um_dax_start);

static void
um_dax_detach_locked(um_dax_pager_t p)
{
	um_dax_pager_t *pp = &um_dax_reg[um_dax_bucket(p->vp)];
	while (*pp != NULL && *pp != p) {
		pp = &(*pp)->next;
	}
	if (*pp == p) {
		*pp = p->next;
	}
	p->next = NULL;
	p->detached = true;
}

/*
 * Against a CODE SIGNING panic: UMHostFS can hand out a second vnode for
 * the same host file (another path or name to it). The second vnode has no code signature attached, and the host
 * gives its pager the same extent (it refcounts extents per inode and range). A pager made from it fills pages
 * unvalidated, and a shared region set up from that vnode passes the root-ownership check without a blob
 * (vm_unix.c "missing CS blob" -> root_check), so its executable pages fail validation at use.
 * Stock XNU has one vnode per file, so every path sees the same object and the same blobs. Same here, at the DAX
 * level: when a live pager of another vnode already holds this exact extent (same host file, same content), use
 * that pager if it carries the signature (or neither vnode does). The validation itself is unchanged. Counted in
 * machdep.um.dax_alias (shared) / dax_alias_own (kept apart: only the new vnode is signed); the first reports
 * print the new vnode's path and the process.
 */
#ifndef MAXPATHLEN
#define MAXPATHLEN 1024         /* sys/param.h (not on the osfmk include path) */
#endif
#ifndef MAXCOMLEN
#define MAXCOMLEN 16
#endif
uint64_t um_dax_st_alias, um_dax_st_alias_own;
static uint32_t um_dax_alias_reports, um_dax_sr_unsigned_reports;
extern int vn_getpath(struct vnode *vp, char *pathbuf, int *len);
extern void proc_selfname(char *buf, int size);

/* a live pager of another vnode on extent [pa, pa+size), referenced for the caller, if vp may use it; else NULL */
static um_dax_pager_t
um_dax_alias_find(struct vnode *vp, uint64_t pa, uint64_t size)
{
	um_dax_pager_t a = NULL, p, drop = NULL;
	bool share = false, ablobs = false, vp_blobs = ubc_get_cs_blobs(vp) != NULL;
	struct vnode *avp = NULL;

	lck_mtx_lock(&um_dax_reg_lock);
	for (uint32_t b = 0; b < UM_DAX_NBUCKET && a == NULL; b++) {
		for (p = um_dax_reg[b]; p != NULL; p = p->next) {
			if (p->pa == pa && p->size == size && p->vp != NULL && p->vp != vp && !p->detached) {
				a = p;
				break;
			}
		}
	}
	if (a != NULL) {
		avp = a->vp;
		ablobs = a->had_blobs;
		share = ablobs || !vp_blobs;
		if (__improbable(um_cs16k) && vp_blobs) {
			share = false;  /* the other vnode may lack one of vp's records (fat file): its pages were not checked with it */
		}
		if (share) {
			um_dax_pager_reference((memory_object_t)a);
		} else if (vp_blobs && !ablobs) {
			/* the older pager is the unsigned one: take it out of the registry (its mappings keep it), so the
			   next use of its vnode finds this signed pager as the alias */
			um_dax_ev(a, "detach_alias", size, 0);
			um_dax_detach_locked(a);
			drop = a;
		}
	}
	lck_mtx_unlock(&um_dax_reg_lock);
	if (drop != NULL) {
		um_dax_pager_deallocate((memory_object_t)drop);        /* the registry's reference */
	}
	if (a == NULL) {
		return NULL;
	}
	os_atomic_inc(share ? &um_dax_st_alias : &um_dax_st_alias_own, relaxed);
	if (os_atomic_inc_orig(&um_dax_alias_reports, relaxed) < 16) {
		char *buf = kalloc_data(MAXPATHLEN, Z_WAITOK | Z_ZERO);
		char comm[MAXCOMLEN + 1] = "";
		int len = MAXPATHLEN;

		proc_selfname(comm, sizeof(comm));
		/* only vp's path: the caller holds an iocount on vp; the other vnode is named by its create event */
		if (buf != NULL && vn_getpath(vp, buf, &len) != 0) {
			strlcpy(buf, "?", MAXPATHLEN);
		}
		printf("xnu-um dax: alias: vnode %p \"%s\" (blobs %d) is the same host extent pa 0x%llx size 0x%llx as pager %p "
		    "vnode %p (blobs %d); %s; proc %s\n", vp, buf != NULL ? buf : "?", vp_blobs, pa, size, a, avp, ablobs,
		    share ? "shared" : "kept apart", comm);
		if (buf != NULL) {
			kfree_data(buf, MAXPATHLEN);
		}
	}
	return share ? a : NULL;
}

/*
 * An extent of a file without a signature takes whole window slots, one of a signed file ends at the
 * file's last page. The host gives the same address back only for the same file AND the same size (dax.c), so a signed
 * and an unsigned vnode of one file would not meet in um_dax_alias_find. So look under the other size too: if a pager of
 * another vnode has that size, ask the host for the extent. It is that pager's address exactly when it is the same
 * file, unchanged since; um_dax_alias_find then decides as always. The host reference taken for the question goes back
 * at once: no page of it was used, and a pager found holds its own. Not found, as before: a pager made before the file
 * last changed on the host (the host then has a new extent for it).
 * False: the host could not answer.
 */
uint64_t um_dax_st_alias_ask, um_dax_st_alias_noans;

static bool
um_dax_alias_other(struct vnode *vp, um_hfd_t hfd, uint64_t size, um_dax_pager_t *aliasp)
{
	uint64_t pa = 0;
	bool any = false;

	lck_mtx_lock(&um_dax_reg_lock);
	for (uint32_t b = 0; b < UM_DAX_NBUCKET && !any; b++) {
		for (um_dax_pager_t p = um_dax_reg[b]; p != NULL && !any; p = p->next) {
			any = p->size == size && p->vp != NULL && p->vp != vp && !p->detached;
		}
	}
	lck_mtx_unlock(&um_dax_reg_lock);
	if (!any) {
		return true;
	}
	os_atomic_inc(&um_dax_st_alias_ask, relaxed);
	if (um_ops->hfs_dax_map(hfd, 0, size, &pa) != 0) {
		os_atomic_inc(&um_dax_st_alias_noans, relaxed);
		return false;
	}
	*aliasp = um_dax_alias_find(vp, pa, size);
	(void)um_ops->hfs_dax_unmap(pa, size);
	return true;
}

/* new pager for vp (no registry lock held: hfs_dax_map and memory_object_create_named may block); NULL with *aliasp
   set: vp uses the existing pager *aliasp of another vnode of the same host file (referenced for the caller) */
static um_dax_pager_t
um_dax_pager_create(struct vnode *vp, um_hfd_t hfd, uint64_t fsize, bool inode_ok, um_dax_pager_t *aliasp)
{
	/* an extent takes whole window slots anyway: without a signature map all of them, so that the file can grow in place */
	const uint64_t pages = round_page_64(fsize), slots = (fsize + UM_DAX_SLOT - 1) & ~(UM_DAX_SLOT - 1);
	const uint64_t size = ubc_get_cs_blobs(vp) == NULL ? slots : pages;
	uint64_t pa = 0;
	memory_object_control_t control;
	vm_object_t object;
	um_dax_pager_t p;
	uint64_t cs_gen = os_atomic_load(&um_cs_free_gen, acquire);     /* before the list */
	struct cs_blob *cs_head = ubc_get_cs_blobs(vp);

	*aliasp = NULL;
	/* a signed pager of the file goes first: an unsigned vnode looks for one before it looks at its own size */
	if (size != pages && (!um_dax_alias_other(vp, hfd, pages, aliasp) || *aliasp != NULL)) {
		return NULL;
	}
	if (um_ops->hfs_dax_map(hfd, 0, size, &pa) != 0 || !um_dax_pa_in(pa) || !um_dax_pa_in(pa + size - 1)) {
		return NULL;
	}
	*aliasp = um_dax_alias_find(vp, pa, size);
	if (*aliasp != NULL) {
		(void)um_ops->hfs_dax_unmap(pa, size);       /* our host reference; the alias pager holds its own */
		return NULL;
	}
	/* a signed vnode: an older unsigned pager of the file leaves the registry (or, if it got a signature, is used) */
	if (size == pages && pages != slots &&
	    (!um_dax_alias_other(vp, hfd, slots, aliasp) || *aliasp != NULL)) {
		(void)um_ops->hfs_dax_unmap(pa, size);
		return NULL;
	}
	um_dax_extent_hold(pa, size);
	p = kalloc_type(struct um_dax_pager, Z_WAITOK | Z_ZERO | Z_NOFAIL);
	p->hdr.mo_ikot = IKOT_MEMORY_OBJECT;
	p->hdr.mo_pager_ops = &um_dax_pager_ops;
	p->hdr.mo_control = MEMORY_OBJECT_CONTROL_NULL;
	p->hdr.mo_last_unmap_ctid = 0;
	lck_mtx_init(&p->lock, &um_dax_lck_grp, LCK_ATTR_NULL);
	os_ref_init_raw(&p->hdr.mo_ref, NULL);                 /* the registry's reference */
	p->pa = pa;
	p->size = size;
	p->eof = fsize;
	p->fend = round_page_64(fsize);
	p->inode_ok = inode_ok;
	p->vp = vp;
	p->vid = vnode_vid(vp);
	p->had_blobs = ubc_get_cs_blobs(vp) != NULL;
	p->cs_head = cs_head;
	p->cs_gen = cs_gen;
	memory_object_create_named((memory_object_t)p, size, &control);
	object = memory_object_control_to_vm_object(control);
	assert(object != VM_OBJECT_NULL);
	vm_object_lock(object);
	VM_OBJECT_SET_TRUE_SHARE(object, TRUE);
	vm_object_unlock(object);
	os_atomic_inc(&um_dax_st_pagers, relaxed);
	um_dax_ev(p, "create", fsize, 0);
	if (um_dax_log) {
		printf("xnu-um dax: vnode %p size %llu -> pa %#llx\n", vp, fsize, pa);
	}
	return p;
}

/* two first mappings of a growing file at once: the later one found the other's pager, made for a shorter file */
uint64_t um_dax_st_race_short, um_dax_st_race_repl;
uint64_t um_dax_st_push_refused, um_dax_st_push_again, um_dax_st_wr_older;
#define UM_DAX_RACE_TRIES 4

/* stores of a writable mapping that reach the host only at pageout. Not when Linux maps the file: for a private mapping (priv) the window is right */
static inline bool
um_dax_unpushed(struct vnode *vp, bool priv)
{
	return ubc_is_mapped_writable(vp) && !(priv && __improbable(um_fs_on) && um_fs_dax_ok(vp));
}

/* the DAX pager of vnode vp with a reference for the caller, made on first use; NULL: not eligible. priv: for a private mapping */
static um_dax_pager_t
um_dax_get(struct vnode *vp, bool priv)
{
	um_hfd_t hfd;
	uint64_t fsize;
	um_dax_pager_t p, old, n, alias;
	uint32_t mutated;
	int tries = 0;

again:
	old = NULL;
	if (!um_dax_on || vp == NULL || umhfs_dax_info(vp, &hfd, &fsize) != 0 || fsize == 0 ||
	    um_dax_unpushed(vp, priv)) {
		/* not UMHostFS, empty, or mapped MAP_SHARED writable: its stores reach the host only at pageout */
		return NULL;
	}
	/*
	 * The view shows the host page cache: push what is new only in UBC (umhostfs_vnops.c, umhfs_push_range). No lock is
	 * held here. A write(2) from now on is on the host before it returns. A writable mapping made during the push is
	 * still there at the second look (no view), or it came and went, perhaps with stores the push did not see: the count
	 * tells (push again, once). The flag is read before the count: the count moves before the flag is set and before it is
	 * cleared. Not covered: a writable mapping made after this, as for any view older than the writer.
	 */
	for (int tries = 0;; tries++) {
		const uint32_t w0 = umhfs_dax_wmaps(vp);
		if (tries == 2 || umhfs_dax_push(vp) != 0 || um_dax_unpushed(vp, priv)) {
			os_atomic_inc(&um_dax_st_push_refused, relaxed);
			return NULL;
		}
		os_atomic_thread_fence(seq_cst);
		if (umhfs_dax_wmaps(vp) == w0) {
			break;
		}
		os_atomic_inc(&um_dax_st_push_again, relaxed);
	}
	lck_mtx_lock(&um_dax_reg_lock);
	for (p = um_dax_reg[um_dax_bucket(vp)]; p != NULL; p = p->next) {
		if (p->vp == vp && p->vid == vnode_vid(vp)) {
			break;
		}
	}
	if (p != NULL) {
		bool can;

		um_dax_pager_reference((memory_object_t)p);
		lck_mtx_unlock(&um_dax_reg_lock);
		lck_mtx_lock(&p->lock);
		can = um_dax_grow_locked(p, vp);        /* moves eof up; may call the host, so not under the registry lock */
		lck_mtx_unlock(&p->lock);
		/* um_cs16k: a fat file gets a record per slice; pages filled before the newest one were not checked with it */
		if (can && (__improbable(um_cs16k) ? um_dax_cs_same(p, vp) :
		    (p->had_blobs || ubc_get_cs_blobs(vp) == NULL))) {
			return p;
		}
		/* the file grew past what this pager can show, or got its signature after pages were made: start over */
		lck_mtx_lock(&um_dax_reg_lock);
		if (!p->detached) {
			um_dax_ev(p, !can ? "detach_grow" : "detach_blobs", fsize, 0);
			um_dax_detach_locked(p);
			old = p;
		}
		lck_mtx_unlock(&um_dax_reg_lock);
		um_dax_pager_deallocate((memory_object_t)p);
	} else {
		lck_mtx_unlock(&um_dax_reg_lock);
	}
	if (old != NULL) {
		um_dax_pager_deallocate((memory_object_t)old);      /* the registry's reference */
	}
	if (um_dax_file_size(vp, 0, &hfd, &fsize, &mutated) != 0 || fsize == 0) {
		return NULL;
	}
	n = um_dax_pager_create(vp, hfd, fsize, mutated != 0, &alias);
	if (n == NULL && alias != NULL) {
		/* another vnode of the same host file: its pager; its eof may be from before a truncation */
		lck_mtx_lock(&alias->lock);
		if (fsize > alias->eof) {
			alias->eof = MAX(alias->eof, MIN(fsize, alias->fend));  /* its own vnode's faults and mappings follow further */
		}
		lck_mtx_unlock(&alias->lock);
		return alias;
	}
	if (n == NULL) {
		os_atomic_inc(&um_dax_st_fallback, relaxed);
		return NULL;
	}
	lck_mtx_lock(&um_dax_reg_lock);
	for (p = um_dax_reg[um_dax_bucket(vp)]; p != NULL; p = p->next) {
		if (p->vp == vp && p->vid == vnode_vid(vp)) {
			break;
		}
	}
	old = NULL;
	if (p == NULL && !n->inode_ok && umhfs_dax_size != NULL &&
	    um_dax_file_size(vp, UINT64_MAX, &hfd, &fsize, &mutated) == 0 && mutated != 0) {
		/* the file's first change came while we made the extent, and its zap did not find our pager: once more */
		lck_mtx_unlock(&um_dax_reg_lock);
		um_dax_pager_deallocate((memory_object_t)n);
		goto again;
	}
	if (__improbable(um_cs16k) && p != NULL && !um_dax_cs_same(p, vp)) {
		/* another thread's pager, made before the newest record: start over (the first look replaces it), or no view */
		lck_mtx_unlock(&um_dax_reg_lock);
		um_dax_pager_deallocate((memory_object_t)n);
		if (++tries < UM_DAX_RACE_TRIES) {
			goto again;
		}
		os_atomic_inc(&um_dax_st_fallback, relaxed);
		return NULL;
	}
	if (p != NULL && n->eof > os_atomic_load(&p->eof, relaxed)) {
		/*
		 * Another thread registered its pager after our first look, and it read the file size before the last
		 * append: with that pager our mapping would fault inside the file. Start over: the first look then moves
		 * its eof up or replaces it. After a few such losses ours takes its place here, as for a file that grew.
		 */
		os_atomic_inc(&um_dax_st_race_short, relaxed);
		if (++tries < UM_DAX_RACE_TRIES) {
			lck_mtx_unlock(&um_dax_reg_lock);
			um_dax_pager_deallocate((memory_object_t)n);
			goto again;
		}
		os_atomic_inc(&um_dax_st_race_repl, relaxed);
		um_dax_detach_locked(p);
		old = p;
		p = NULL;
	}
	if (p == NULL) {
		n->next = um_dax_reg[um_dax_bucket(vp)];
		um_dax_reg[um_dax_bucket(vp)] = n;
		p = n;
		n = NULL;
	}
	um_dax_pager_reference((memory_object_t)p);
	lck_mtx_unlock(&um_dax_reg_lock);
	if (n != NULL) {
		um_dax_pager_deallocate((memory_object_t)n);        /* lost a race */
	}
	if (old != NULL) {
		um_dax_pager_deallocate((memory_object_t)old);      /* the registry's reference */
	}
	return p;
}

/* vnode behind a vnode-pager VM object, or NULL */
static struct vnode *
um_dax_object_vnode(vm_object_t object)
{
	if (object == VM_OBJECT_NULL || object->internal || object->pager == MEMORY_OBJECT_NULL) {
		return NULL;
	}
	return vnode_pager_lookup_vnode(object->pager);
}

/* count only: a mapping that may write is made while a view of the file is mapped (that view will not show its stores) */
static void
um_dax_note_writer(struct vnode *vp)
{
	if (vp == NULL) {
		return;
	}
	lck_mtx_lock(&um_dax_reg_lock);
	for (um_dax_pager_t p = um_dax_reg[um_dax_bucket(vp)]; p != NULL; p = p->next) {
		if (p->vp == vp) {
			if (p->is_mapped) {
				os_atomic_inc(&um_dax_st_wr_older, relaxed);
			}
			break;
		}
	}
	lck_mtx_unlock(&um_dax_reg_lock);
}

/*
 * The file behind a pager of the window, with no lock: good while the caller keeps an object of it mapped. NULL: another pager, or a mapping that got no
 * usecount of the vnode (um_dax_st_map_novref), which then may be gone. vref_vp is set only once that usecount is held, and cleared at the last unmap.
 */
struct vnode *
um_dax_pager_file(memory_object_t mo, uint32_t *vid)
{
	const um_dax_pager_t p = um_dax_lookup_pager(mo);

	*vid = p != NULL ? p->vid : 0;
	return p != NULL ? os_atomic_load(&p->vref_vp, relaxed) : NULL;
}

bool
um_dax_vp_mapped(struct vnode *vp)
{
	bool mapped = false;

	if (!um_dax_on) {
		return false;
	}
	lck_mtx_lock(&um_dax_reg_lock);
	for (um_dax_pager_t p = um_dax_reg[um_dax_bucket(vp)]; p != NULL && !mapped; p = p->next) {
		mapped = p->vp == vp && os_atomic_load(&p->is_mapped, relaxed);
	}
	lck_mtx_unlock(&um_dax_reg_lock);
	return mapped;
}

/* mmap(2) and exec map_segment: read-only or private mappings of a UMHostFS file use the DAX pager */
kern_return_t
vm_map_enter_mem_object_control(vm_map_t target_map, vm_map_offset_ut *address_u, vm_map_size_ut initial_size_u,
    vm_map_offset_ut mask_u, vm_map_kernel_flags_t vmk_flags, memory_object_control_t control,
    vm_object_offset_ut offset_u, boolean_t needs_copy, vm_prot_ut cur_protection_u, vm_prot_ut max_protection_u,
    vm_inherit_ut inheritance_u)
{
	const kern_return_t kr = um_dax_enter_control(target_map, address_u, initial_size_u, mask_u, vmk_flags, control,
	    offset_u, needs_copy,
	    cur_protection_u, max_protection_u, inheritance_u);

	if (__improbable(um_fs_on) && kr == KERN_SUCCESS && target_map == current_map() &&
	    control != MEMORY_OBJECT_CONTROL_NULL &&
	    !(VM_SANITIZE_UNSAFE_UNWRAP(cur_protection_u) & VM_PROT_EXECUTE)) {
		const uint64_t va = VM_SANITIZE_UNSAFE_UNWRAP(*address_u);
		um_fs_open(target_map, va, va + VM_SANITIZE_UNSAFE_UNWRAP(initial_size_u));
	}
	return kr;
}

static kern_return_t
um_dax_enter_control(vm_map_t target_map, vm_map_offset_ut *address_u, vm_map_size_ut initial_size_u,
    vm_map_offset_ut mask_u, vm_map_kernel_flags_t vmk_flags, memory_object_control_t control,
    vm_object_offset_ut offset_u, boolean_t needs_copy, vm_prot_ut cur_protection_u, vm_prot_ut max_protection_u,
    vm_inherit_ut inheritance_u)
{
	if (__improbable(um_fs_on) && control != MEMORY_OBJECT_CONTROL_NULL && (VM_SANITIZE_UNSAFE_UNWRAP(cur_protection_u) & VM_PROT_EXECUTE)) {
		um_fs_object_off(memory_object_control_to_vm_object(control), UM_FW_EXEC);
	}
	if (um_dax_on && target_map != kernel_map && control != MEMORY_OBJECT_CONTROL_NULL &&
	    (needs_copy || !(VM_SANITIZE_UNSAFE_UNWRAP(max_protection_u) & VM_PROT_WRITE))) {
		um_dax_pager_t p = um_dax_get(um_dax_object_vnode(memory_object_control_to_vm_object(control)), needs_copy);
		if (p != NULL) {
			kern_return_t kr = um_real_vm_map_enter_mem_object_control(target_map, address_u, initial_size_u,
			    mask_u, vmk_flags, p->hdr.mo_control, offset_u, needs_copy, cur_protection_u, max_protection_u,
			    inheritance_u);
			um_dax_pager_deallocate((memory_object_t)p);
			if (kr == KERN_SUCCESS) {
				os_atomic_inc(&um_dax_st_maps, relaxed);
			}
			return kr;
		}
	} else if (um_dax_on && target_map != kernel_map && control != MEMORY_OBJECT_CONTROL_NULL) {
		um_dax_note_writer(um_dax_object_vnode(memory_object_control_to_vm_object(control)));
	}
	return um_real_vm_map_enter_mem_object_control(target_map, address_u, initial_size_u, mask_u, vmk_flags, control,
	           offset_u, needs_copy, cur_protection_u, max_protection_u, inheritance_u);
}

/* vm_shared_region.c (um_w_vm_shared_region.c renames its calls): the shared cache file's VM object becomes the
   DAX object, for the cache mappings (always copy-on-write there) and as the slide pager's backing object.
   The registry keeps the object alive; the caller holds an iocount on the vnode. */
vm_object_t um_dax_sr_control_to_object(memory_object_control_t control);
vm_object_t
um_dax_sr_control_to_object(memory_object_control_t control)
{
	vm_object_t o = memory_object_control_to_vm_object(control);
	um_dax_pager_t p = um_dax_get(um_dax_object_vnode(o), false);
	if (p != NULL) {
		vm_object_t d = memory_object_control_to_vm_object(p->hdr.mo_control);
		/*
		 * The caller maps d without memory_object_map, so take what ubc_map would: the pager's mapped state
		 * and the vnode usecount, until d is down to its named reference (um_dax_pager_last_unmap). Without it
		 * the vnode could be reclaimed while the shared region still mapped d, and um_dax_vnode_reclaim destroyed
		 * d under it (no pager: unvalidated pages, "file <nil>", and the extent went back to the host), and a
		 * shared-region page in the DAX window failed its code-signing check.
		 */
		p->sc = true;
		um_dax_ev(p, "sr", os_ref_get_count_raw(&d->ref_count), p->is_mapped);
		if (!p->had_blobs && os_atomic_inc_orig(&um_dax_sr_unsigned_reports, relaxed) < 8) {
			/* a shared region on a pager whose pages fill unvalidated (vm_unix.c lets a root-owned cache
			   without a blob through); with an alias vnode this is the setup of a CODE SIGNING panic */
			struct vnode *svp = um_dax_object_vnode(o);
			char *buf = kalloc_data(MAXPATHLEN, Z_WAITOK | Z_ZERO);
			char comm[MAXCOMLEN + 1] = "";
			int len = MAXPATHLEN;

			proc_selfname(comm, sizeof(comm));
			if (buf != NULL && (svp == NULL || vn_getpath(svp, buf, &len) != 0)) {
				strlcpy(buf, "?", MAXPATHLEN);
			}
			printf("xnu-um dax: shared region maps unsigned pager %p (vnode %p \"%s\", pa 0x%llx size 0x%llx); proc %s\n",
			    p, svp, buf != NULL ? buf : "?", p->pa, p->size, comm);
			if (buf != NULL) {
				kfree_data(buf, MAXPATHLEN);
			}
		}
		(void)um_dax_pager_map((memory_object_t)p, VM_PROT_READ);
		um_dax_pager_deallocate((memory_object_t)p);
		os_atomic_inc(&um_dax_st_sr, relaxed);
		return d;
	}
	return o;
}

/* map_with_linking_np (um_w_vm_dyld_pager.c): the file object a private mapping's shadow chain must end at */
vm_object_t um_dax_link_control_to_object(memory_object_control_t control);
vm_object_t
um_dax_link_control_to_object(memory_object_control_t control)
{
	vm_object_t o = memory_object_control_to_vm_object(control);
	um_dax_pager_t p = um_dax_get(um_dax_object_vnode(o), false);
	if (p != NULL) {
		vm_object_t d = memory_object_control_to_vm_object(p->hdr.mo_control);
		um_dax_ev(p, "link", os_ref_get_count_raw(&d->ref_count), p->is_mapped);
		(void)um_dax_pager_map((memory_object_t)p, VM_PROT_READ);     /* as um_dax_sr_control_to_object */
		um_dax_pager_deallocate((memory_object_t)p);
		return d;
	}
	return o;
}

/*
 * UMHostFS zap hook: drop the vnode's DAX pages in [start, end) from every pmap and from its object.
 * start > 0, end INT64_MAX: before a shrinking truncate to <= start; eof drops to start.
 * start 0, end INT64_MAX: after the first host mutation through the node (maybe a copy-up to a new host inode): map
 * the extent again from the node's current handle; the next faults populate from it. May sleep; waits only on the
 * DAX object (never on the vnode's UBC object: this can run from a pageout of it).
 */
static void
um_dax_zap(vnode_t vp, off_t start, off_t end)
{
	um_dax_pager_t p;
	vm_object_t object;
	uint64_t s, e, oldpa = 0, newpa = 0, fsize = 0, oldused = 0;
	struct um_dax_tail *ot = NULL;
	uint32_t ont = 0, mutated;
	um_hfd_t hfd;
	bool whole = start <= 0 && end == INT64_MAX;

	if (!um_dax_on || vp == NULL) {
		return;
	}
	lck_mtx_lock(&um_dax_reg_lock);
	for (p = um_dax_reg[um_dax_bucket(vp)]; p != NULL; p = p->next) {
		if (p->vp == vp) {
			break;
		}
	}
	if (p != NULL) {
		um_dax_pager_reference((memory_object_t)p);
	}
	lck_mtx_unlock(&um_dax_reg_lock);
	if (p == NULL) {
		return;
	}
	s = trunc_page_64(start < 0 ? 0 : (uint64_t)start);
	lck_mtx_lock(&p->lock);
	e = um_dax_cover(p);
	lck_mtx_unlock(&p->lock);
	if (end != INT64_MAX) {
		e = MIN(round_page_64((uint64_t)end), e);
	}
	if (whole) {
		if (umhfs_dax_info(vp, &hfd, &fsize) != 0 || um_ops->hfs_dax_map(hfd, 0, p->size, &newpa) != 0 ||
		    !um_dax_pa_in(newpa) || !um_dax_pa_in(newpa + p->size - 1)) {
			newpa = 0;      /* cannot map it again: nothing more comes from the window for this pager */
		} else {
			um_dax_extent_hold(newpa, p->size);
		}
		lck_mtx_lock(&p->lock);
		oldpa = p->pa;
		if (newpa == 0 || um_dax_file_size(vp, 0, &hfd, &fsize, &mutated) != 0) {
			fsize = 0;
		}
		if (newpa != 0) {
			p->pa = newpa;
			oldused = p->used;
			p->used = 0;
		}
		p->eof = MIN(fsize, p->fend);     /* the rest with the next fault or mapping (um_dax_grow_locked) */
		p->inode_ok = newpa != 0;
		if (newpa == 0) {
			p->fend = 0;            /* the extent may be the old inode: no fault and no mapping moves eof up again */
		}
		e = MAX(e, um_dax_cover(p));
		ot = p->tail;
		ont = p->ntail;
		p->tail = NULL;
		p->ntail = 0;
		lck_mtx_unlock(&p->lock);
		os_atomic_inc(&um_dax_st_zap, relaxed);
	} else if (end == INT64_MAX) {
		lck_mtx_lock(&p->lock);
		e = MAX(e, um_dax_cover(p));
		if ((uint64_t)start < p->eof) {
			p->eof = (uint64_t)start;
		}
		lck_mtx_unlock(&p->lock);
		os_atomic_inc(&um_dax_st_trunc, relaxed);
	}
	object = memory_object_control_to_vm_object(p->hdr.mo_control);
	if (s < e && object != VM_OBJECT_NULL) {
		vm_object_lock(object);
		vm_object_paging_wait(object, THREAD_UNINT);     /* data_requests that used the old extent / eof */
		vm_object_page_remove(object, s, e);
		vm_object_unlock(object);
	}
	if (newpa != 0) {
		/* the host refcounts extents per (inode, range): an unchanged inode gave the same extent back */
		um_dax_pv_release(oldpa, p->size, oldused);     /* frees nothing when oldpa == newpa: newpa is held */
		(void)um_ops->hfs_dax_unmap(oldpa, p->size);
	}
	um_dax_tails_release(ot, ont);
	um_dax_pager_deallocate((memory_object_t)p);
}

/*
 * UMHostFS reclaim hook: forget vp. A mapped pager holds a usecount, so it normally gets here only unmapped; a forced
 * unmount (shutdown) reclaims a mapped one too: its fills then fail, and last_unmap drops the usecount through vref_vp.
 */
static void
um_dax_vnode_reclaim(vnode_t vp)
{
	um_dax_pager_t p;

	if (!um_dax_on) {
		return;
	}
	lck_mtx_lock(&um_dax_reg_lock);
	for (p = um_dax_reg[um_dax_bucket(vp)]; p != NULL; p = p->next) {
		if (p->vp == vp) {
			break;
		}
	}
	if (p != NULL) {
		vm_object_t o = memory_object_control_to_vm_object(p->hdr.mo_control);
		um_dax_ev(p, "reclaim", o != VM_OBJECT_NULL ? os_ref_get_count_raw(&o->ref_count) : 0, 0);
		um_dax_detach_locked(p);
		os_atomic_store(&p->vp, NULL, relaxed);         /* vref_vp stays until the last unmap */
	}
	lck_mtx_unlock(&um_dax_reg_lock);
	if (p != NULL) {
		um_dax_pager_deallocate((memory_object_t)p);
	}
}

/* um_trap.c: a stub took SIGBUS (BUS_ADRERR) at va; true if va is mapped from the window (the host file shrank) */
bool um_dax_user_sigbus(pmap_t pmap, uint64_t va);
bool
um_dax_user_sigbus(pmap_t pmap, uint64_t va)
{
	ppnum_t pn = pmap_find_phys(pmap, va);
	if (pn != 0 && um_dax_pa_in(ptoa_64(pn))) {
		os_atomic_inc(&um_dax_st_sigbus, relaxed);
		return true;
	}
	return false;
}

/*
 * vm_fault.c calls this before it rejects a page for code signing (diagnostic only, the decision is stock):
 * the page's object chain and, for a DAX object, its pager, vnode and signature state now.
 */
void um_dax_cs_diag(vm_page_t m, vm_object_t object);
void
um_dax_cs_diag(vm_page_t m, vm_object_t object)
{
	int depth = 0;

	printf("xnu-um cs diag: page %p phys 0x%x off 0x%llx private %d dax %d (fill novp %llu noblob %llu)\n", m,
	    VM_PAGE_GET_PHYS_PAGE(m), m->vmp_offset, vm_page_is_private(m), um_dax_pa_in(ptoa_64(VM_PAGE_GET_PHYS_PAGE(m))),
	    um_dax_st_fill_novp, um_dax_st_fill_noblob);
	for (vm_object_t o = VM_PAGE_OBJECT(m); o != VM_OBJECT_NULL && depth < 8; o = o->shadow, depth++) {
		memory_object_t mo = o->pager;
		const char *ops = mo == MEMORY_OBJECT_NULL ? "none" : mo->mo_pager_ops == &um_dax_pager_ops ? "dax" :
		    mo->mo_pager_ops->memory_object_pager_name != NULL ? mo->mo_pager_ops->memory_object_pager_name : "?";
		printf("xnu-um cs diag: [%d] object %p%s ref %u named %d internal %d sc %d size 0x%llx shadow_off 0x%llx "
		    "pager %p %s\n", depth, o, o == object ? " (faulting)" : "", os_ref_get_count_raw(&o->ref_count), o->named,
		    o->internal, o->object_is_shared_cache, (uint64_t)o->vo_size, o->vo_shadow_offset, mo, ops);
		if (mo != MEMORY_OBJECT_NULL && mo->mo_pager_ops == &um_dax_pager_ops) {
			um_dax_pager_t p = (um_dax_pager_t)mo;
			struct vnode *vp = p->vp;
			bool live = vp != NULL && vnode_getwithvid(vp, p->vid) == 0;
			int blobs = live ? ubc_get_cs_blobs(vp) != NULL : -1;
			int cover = live ? ubc_cs_blob_get(vp, -1, -1, (long long)m->vmp_offset) != NULL : -1;
			if (live) {
				(void)vnode_put(vp);
			}
			printf("xnu-um cs diag:     dax pager pa 0x%llx size 0x%llx eof 0x%llx vp %p vid %u live %d blobs %d "
			    "covers %d had_blobs %d mapped %d vref %d detached %d mo_ref %u\n", p->pa, p->size, p->eof, vp,
			    p->vid, live, blobs, cover, p->had_blobs, p->is_mapped, p->vref, p->detached,
			    os_ref_get_count_raw(&p->hdr.mo_ref));
			if (live && blobs > 0 && vm_page_is_private(m) && um_dax_pa_in(ptoa_64(VM_PAGE_GET_PHYS_PAGE(m))) &&
			    vnode_getwithvid(vp, p->vid) == 0) {
				/* what a fill would compute now (printed only; the decision above is stock) */
				int nv = 0, nt = 0, nn = 0;
				cs_validate_page(vp, NULL, m->vmp_offset,
				    (const void *)um_phystokv(ptoa_64(VM_PAGE_GET_PHYS_PAGE(m))), &nv, &nt, &nn);
				(void)vnode_put(vp);
				printf("xnu-um cs diag:     now: validated %d tainted %d nx %d (%s)\n", nv, nt, nn,
				    nv ? "valid now: the bit was cleared after the fill" : "no hash now either");
			}
		}
	}
	printf("xnu-um cs diag: fill nohash %llu (inside a blob %llu); resets upl-wire %llu upl %llu uiomove %llu cs_clear %llu "
	    "(dax %llu); slide fills %llu raced %llu\n", um_dax_st_fill_nohash, um_dax_st_fill_nohash_cov,
	    um_dax_st_cs_reset[0], um_dax_st_cs_reset[1],
	    um_dax_st_cs_reset[2], um_dax_st_cs_reset[3], um_dax_st_cs_reset[4], um_srp_fill_pages, um_srp_fill_raced);
}

/*
 * Diagnostic only (vm-um-dax-cs-diag.patch): stock code is about to clear vmp_cs_validated on private page m
 * (object locked). Count it by site and print the first 8 with the page, its object and a backtrace.
 */
void um_dax_cs_reset_note(vm_page_t m, int site);
void
um_dax_cs_reset_note(vm_page_t m, int site)
{
	const bool dax = um_dax_pa_in(ptoa_64(VM_PAGE_GET_PHYS_PAGE(m)));

	if (site < 0 || site > 3) {
		return;
	}
	os_atomic_inc(&um_dax_st_cs_reset[site], relaxed);
	if (dax) {
		os_atomic_inc(&um_dax_st_cs_reset[4], relaxed);
	}
	if (os_atomic_inc_orig(&um_dax_reset_n, relaxed) < 8) {
		uintptr_t bt[10] = { };
		char comm[MAXCOMLEN + 1] = "";
		vm_object_t o = VM_PAGE_OBJECT(m);

		(void)backtrace(bt, 10, NULL, NULL);
		proc_selfname(comm, sizeof(comm));
		printf("xnu-um dax: cs reset site %d: page %p phys 0x%x dax %d off 0x%llx object %p pager %s validated %u "
		    "tainted %u wpmapped %d dirty %d; proc %s; bt %lx %lx %lx %lx %lx %lx %lx %lx %lx %lx\n", site, m,
		    VM_PAGE_GET_PHYS_PAGE(m), dax, m->vmp_offset, o,
		    o != VM_OBJECT_NULL && o->pager != MEMORY_OBJECT_NULL && o->pager->mo_pager_ops == &um_dax_pager_ops ? "dax" :
		    "other", (unsigned)m->vmp_cs_validated, (unsigned)m->vmp_cs_tainted, m->vmp_wpmapped, m->vmp_dirty, comm,
		    bt[0], bt[1], bt[2], bt[3], bt[4], bt[5], bt[6], bt[7], bt[8], bt[9]);
	}
}

/* resident DAX pages (window-backed, not guest RAM) for diagnostics */
void um_dax_stats(uint64_t out[10]);
void
um_dax_stats(uint64_t out[10])
{
	out[0] = um_dax_st_pagers; out[1] = um_dax_st_maps; out[2] = um_dax_st_sr; out[3] = um_dax_st_pages;
	out[4] = um_dax_st_validated; out[5] = um_dax_st_sidt; out[6] = um_dax_st_eof; out[7] = um_dax_st_trunc;
	out[8] = um_dax_st_sigbus; out[9] = um_dax_st_fallback;
}

/*
 * machdep.um.pagecensus (diagnostic): resident pages on the active, inactive, anonymous, throttled and
 * speculative queues, by owner class: anonymous (internal), compressor, kernel_object, the DAX pager, device pagers,
 * other pagers, no object, and vnode pagers by the vnode's file system (vfs_name: the registered name, so umhostfs
 * shows as umhostfs even where f_fstypename says apfs). Plus the 10 vnode objects with the most queued pages (path
 * resolved after the walk with vnode_getwithvid, so a vnode that went away prints "(gone)"). Each queue is walked under
 * the page queues lock; nothing is changed. There is no bit recording how a speculative page was brought in.
 */
extern const struct memory_object_pager_ops vnode_pager_ops, device_pager_ops;
extern struct mount *vnode_mount(struct vnode *);
extern void vfs_name(struct mount *, char *);

#define UPC_NQ    5             /* active, inactive, anonymous, throttled, speculative */
#define UPC_NFS   6             /* distinct vnode file systems; more go to "vnode-other" */
enum { UPC_ANON, UPC_CMP, UPC_KERN, UPC_DAX, UPC_DEV, UPC_PGR, UPC_NOOBJ, UPC_VN0 };
#define UPC_NCLS  (UPC_VN0 + UPC_NFS + 1)
#define UPC_HASH  4096u         /* vnode objects tracked for the top 10 */

struct upc_obj {
	vm_object_t o;
	struct vnode *vp;
	uint32_t vid, n, fs;
};

struct upc {
	uint64_t cnt[UPC_NCLS][UPC_NQ];
	struct mount *mp[UPC_NFS];
	char fsn[UPC_NFS][16];
	uint32_t nfs, dropped;
	uint32_t busy;                  /* external objects whose lock was busy (counted as pager-other) */
	struct upc_obj *h;
};
static uint32_t upc_external(struct upc *c, vm_object_t o);

static uint32_t
upc_fs(struct upc *c, struct vnode *vp)
{
	struct mount *mp = vp != NULL ? vnode_mount(vp) : NULL;

	for (uint32_t i = 0; i < c->nfs; i++) {
		if (c->mp[i] == mp) {
			return i;
		}
	}
	if (mp == NULL || c->nfs == UPC_NFS) {
		return UPC_NFS;
	}
	c->mp[c->nfs] = mp;
	vfs_name(mp, c->fsn[c->nfs]);
	c->fsn[c->nfs][15] = 0;
	return c->nfs++;
}

static void
upc_page(struct upc *c, vm_page_t m, uint32_t q)
{
	vm_object_t o = VM_PAGE_OBJECT(m);
	uint32_t k;

	if (o == VM_OBJECT_NULL) {
		k = UPC_NOOBJ;
	} else if (o == compressor_object) {
		k = UPC_CMP;
	} else if (is_kernel_object(o)) {
		k = UPC_KERN;
	} else if (o->internal) {
		k = UPC_ANON;
	} else if (!vm_object_lock_try_shared(o)) {
		/* the pager and its vnode are only stable under the object lock (queue lock held: try only) */
		c->busy++;
		k = UPC_PGR;
	} else {
		k = upc_external(c, o);
		vm_object_unlock(o);
	}
	c->cnt[k][q]++;
}

/* an external object's class (o locked shared) */
static uint32_t
upc_external(struct upc *c, vm_object_t o)
{
	uint32_t k;

	if (o->pager == MEMORY_OBJECT_NULL || !o->alive || o->terminating) {
		k = UPC_PGR;
	} else if (o->pager->mo_pager_ops == &um_dax_pager_ops) {
		k = UPC_DAX;
	} else if (o->pager->mo_pager_ops == &device_pager_ops) {
		k = UPC_DEV;
	} else if (o->pager->mo_pager_ops == &vnode_pager_ops) {
		struct vnode *vp = vnode_pager_lookup_vnode(o->pager);
		uint32_t fs = upc_fs(c, vp);
		k = UPC_VN0 + fs;
		uint32_t i = (uint32_t)(((uintptr_t)o >> 6) * 0x9E3779B1u) & (UPC_HASH - 1);
		for (uint32_t probe = 0; probe < 32; probe++, i = (i + 1) & (UPC_HASH - 1)) {
			struct upc_obj *e = &c->h[i];
			if (e->o == o) {
				e->n++;
				break;
			}
			if (e->o == VM_OBJECT_NULL) {
				e->o = o;
				e->vp = vp;
				e->vid = vp != NULL ? vnode_vid(vp) : 0;
				e->n = 1;
				e->fs = fs;
				break;
			}
			if (probe == 31) {
				c->dropped++;
			}
		}
	} else {
		k = UPC_PGR;
	}
	return k;
}

static void
upc_queue(struct upc *c, vm_page_queue_head_t *qh, uint32_t q)
{
	vm_page_t m;

	vm_page_lock_queues();
	vm_page_queue_iterate(qh, m, vmp_pageq) {
		upc_page(c, m, q);
	}
	vm_page_unlock_queues();
}

int um_pagecensus(char *buf, size_t len);
int
um_pagecensus(char *buf, size_t len)
{
	static const char *const qn[UPC_NQ] = { "active", "inactive", "anon", "throttled", "spec" };
	static const char *const cn[UPC_VN0] = { "anonymous", "compressor", "kernel_object", "dax", "device",
		                                 "pager-other", "no-object" };
	struct upc *c = kalloc_data(sizeof(*c), Z_WAITOK | Z_ZERO);
	int n = 0;

	if (c == NULL) {
		return scnprintf(buf, len, "no memory");
	}
	c->h = kalloc_data(UPC_HASH * sizeof(struct upc_obj), Z_WAITOK | Z_ZERO);
	if (c->h == NULL) {
		kfree_data(c, sizeof(*c));
		return scnprintf(buf, len, "no memory");
	}
	upc_queue(c, &vm_page_queue_active, 0);
	upc_queue(c, &vm_page_queue_inactive, 1);
	upc_queue(c, &vm_page_queue_anonymous, 2);
	upc_queue(c, &vm_page_queue_throttled, 3);
	/*
	 * Only queues 0..vm_page_max_speculative_age_q are initialized (vm_page_bootstrap); the rest of the
	 * VM_PAGE_RESERVED_SPECULATIVE_AGE_Q + 1 array is zero, and iterating a zero head reads page NULL (a kernel
	 * fault at 0x1c)
	 */
	for (unsigned int i = 0; i <= vm_page_max_speculative_age_q && i <= VM_PAGE_RESERVED_SPECULATIVE_AGE_Q; i++) {
		upc_queue(c, &vm_page_queue_speculative[i].age_q, 4);
	}
	n += scnprintf(buf + n, len - (size_t)n, "class");
	for (uint32_t q = 0; q < UPC_NQ; q++) {
		n += scnprintf(buf + n, len - (size_t)n, " %s", qn[q]);
	}
	n += scnprintf(buf + n, len - (size_t)n, " (pages)\n");
	for (uint32_t k = 0; k < UPC_NCLS; k++) {
		uint64_t t = 0;
		for (uint32_t q = 0; q < UPC_NQ; q++) {
			t += c->cnt[k][q];
		}
		if (t == 0 && k >= UPC_VN0) {
			continue;
		}
		if (k < UPC_VN0) {
			n += scnprintf(buf + n, len - (size_t)n, "%s", cn[k]);
		} else if (k - UPC_VN0 < c->nfs) {
			n += scnprintf(buf + n, len - (size_t)n, "vnode-%s", c->fsn[k - UPC_VN0]);
		} else {
			n += scnprintf(buf + n, len - (size_t)n, "vnode-other");
		}
		for (uint32_t q = 0; q < UPC_NQ; q++) {
			n += scnprintf(buf + n, len - (size_t)n, " %llu", c->cnt[k][q]);
		}
		n += scnprintf(buf + n, len - (size_t)n, "\n");
	}
	n += scnprintf(buf + n, len - (size_t)n, "top vnodes by queued pages (untracked objects: %u, busy objects: %u):\n", c->dropped, c->busy);
	char *path = kalloc_data(MAXPATHLEN, Z_WAITOK | Z_ZERO);
	for (int t = 0; t < 10; t++) {
		struct upc_obj *best = NULL;
		for (uint32_t i = 0; i < UPC_HASH; i++) {
			if (c->h[i].o != VM_OBJECT_NULL && c->h[i].n != 0 && (best == NULL || c->h[i].n > best->n)) {
				best = &c->h[i];
			}
		}
		if (best == NULL) {
			break;
		}
		const char *p = "(gone)";
		if (path != NULL && best->vp != NULL && vnode_getwithvid(best->vp, best->vid) == 0) {
			int plen = MAXPATHLEN;
			p = vn_getpath(best->vp, path, &plen) == 0 ? path : "(no path)";
			(void)vnode_put(best->vp);
		}
		n += scnprintf(buf + n, len - (size_t)n, "%u %s %s\n", best->n,
		    best->fs < c->nfs ? c->fsn[best->fs] : "other", p);
		best->n = 0;
	}
	if (path != NULL) {
		kfree_data(path, MAXPATHLEN);
	}
	kfree_data(c->h, UPC_HASH * sizeof(struct upc_obj));
	kfree_data(c, sizeof(*c));
	return n;
}
