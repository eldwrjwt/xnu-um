/*
 * um_fs_pmap.h - file mappings that belong to Linux (um_fs.h), the pmap's part. Included by um_pmap.c only.
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 *
 * Every record made here has reached the host when the call returns, so no map op with the number of an open file is ever left in a queue when that file is
 * closed. An op queued later for such a record only takes away or lowers, and names no file.
 */
#include "um_fs.h"

bool
um_pmap_fs_possible(void)
{
	return um_ip_self != NULL && um_cio_fast;
}

/* can pmap have file ranges at all? A look without a lock; the map calls decide */
bool
um_pmap_fs_ok(pmap_t pmap)
{
	const struct um_pmap_ext *x = pmap == kernel_pmap ? NULL : um_ext(pmap);

	return x != NULL && x->ip && x->as_valid && !x->destroying && x->grands == NULL && um_ip_self != NULL;
}

/* the range of a file alone, not a private one, which has UMNR_HOSTED as well */
static inline bool
um_nr_shfile(const struct umnr *r)
{
	return (r->flags & (UMNR_FILE | UMNR_HOSTED)) == UMNR_FILE;
}

/*
 * Map the file range pa at [va, end), shared, and wait until the host has done it. File ranges that are there already are replaced, and so are pages
 * of the DAX window: the same file. The caller holds the entry of va shared and the fs lock of the file.
 */
kern_return_t
um_pmap_fs_map(pmap_t pmap, uint64_t va, uint64_t end, uint64_t pa, vm_prot_t prot)
{
	struct um_pmap_ext *x = um_ext(pmap);
	const uint32_t hw = um_vmprot_to_ump(prot) & (UMP_R | UMP_W);
	kern_return_t kr = KERN_FAILURE;

	x->nr_ever = true;      /* also when it fails below: the file has pmap on its list already, so pmap_destroy must end the pins and tell it */
	if (pmap == kernel_pmap || end <= va || ((va | end | pa) & PAGE_MASK) != 0 || (pa & UM_FS_PA) == 0 || (pa & UM_FS_PRIV) != 0 ||
	    !(hw & UMP_R) || (prot & VM_PROT_EXECUTE) != 0) {
		return KERN_INVALID_ARGUMENT;
	}
	if (!um_nr_room_n(x, 4, true)) {
		return KERN_RESOURCE_SHORTAGE;
	}
	UM_LOCK();
	bool ok = x->ip && x->as_valid && !x->destroying && x->grands == NULL && x->nr.cap - x->nr.n >= 3;
	for (uint32_t i = umnr_first(&x->nr, va); ok && i < x->nr.n && x->nr.r[i].va < end; i++) {
		ok = um_nr_shfile(&x->nr.r[i]);         /* anything else here: not ours to touch */
	}
	if (ok) {
		um_remove_range_locked(x, va, end, false);
		if (umnr_add_fl(&x->nr, va, end, pa, hw, UMNR_FILE, um_nr_op, x, um_nr_st) == 0) {
			x->fs_gen++;
			kr = KERN_SUCCESS;
		}
		um_q_flush_locked(x);
	}
	UM_UNLOCK();
	return kr;
}

struct um_fs_priv_op {
	struct um_pmap_ext *x;
	uint64_t            fpa;
};
static void
um_fs_priv_op(void *ctx, uint32_t op, uint64_t va, __unused uint64_t pa, uint64_t size, uint32_t prot)
{
	const struct um_fs_priv_op *c = ctx;

	um_q_push_locked(c->x, op, va, c->fpa, size, prot);
}

/*
 * The same for a private mapping, for a new host-owned object (um_fs_hosted.h): the record is a host-owned one with the object's cookie, what Linux
 * maps is the file range fpa, copy on write. The caller holds the entry exclusive, and the object has no page: what is mapped here are pages of the
 * file from the DAX window.
 */
kern_return_t
um_pmap_fs_private(pmap_t pmap, uint64_t va, uint64_t size, uint64_t cookie, uint64_t fpa, vm_prot_t prot)
{
	struct um_pmap_ext *x = um_ext(pmap);
	const uint32_t hw = um_vmprot_to_ump(prot) & (UMP_R | UMP_W);
	struct um_fs_priv_op c = { .x = x, .fpa = fpa };
	kern_return_t kr = KERN_FAILURE;

	if (pmap == kernel_pmap || size == 0 || va + size < va || ((va | size | cookie | fpa) & PAGE_MASK) != 0 || !(cookie & UM_HOSTED_PA) ||
	    cookie + size > UM_FS_PA || (fpa & (UM_FS_PA | UM_FS_PRIV)) != (UM_FS_PA | UM_FS_PRIV) || !(hw & UMP_R) || (prot & VM_PROT_EXECUTE) != 0) {
		return KERN_INVALID_ARGUMENT;
	}
	/* an object lock is held: never sleeps for memory */
	if (um_hosted_take_op == NULL || !um_nr_room_n(x, 4, false)) {
		return KERN_FAILURE;
	}
	UM_LOCK();
	if (x->ip && x->as_valid && !x->destroying && x->grands == NULL && x->nr.cap - x->nr.n >= 3 &&
	    umnr_hosted_in(&x->nr, va, va + size) == NULL) {
		um_remove_range_locked(x, va, va + size, false);
		if (umnr_add_fl(&x->nr, va, va + size, cookie, hw, UMNR_HOSTED | UMNR_FILE, um_fs_priv_op, &c, um_nr_st) == 0) {
			x->fs_gen++;
			x->nr_ever = true;
			kr = KERN_SUCCESS;
		}
		um_q_flush_locked(x);
	}
	UM_UNLOCK();
	return kr;
}

/*
 * No thread of pmap reaches the shared file range [pa, pa + size) once this returns, neither from user code nor in a kernel copy, which uses the
 * program's own address. The host has done the unmaps, also when no thread of pmap runs: the file can be closed. The caller keeps pmap
 * (um_pmap_pin) and holds no lock but the fs state.
 */
void
um_pmap_fs_unmap(pmap_t pmap, uint64_t pa, uint64_t size)
{
	struct um_pmap_ext *x = um_ext(pmap);

	(void)um_nr_room(x, false);     /* no room: the clip drops the cut-off piece too */
	UM_LOCK();
	for (uint32_t i = 0; i < x->nr.n;) {
		const struct umnr r = x->nr.r[i];
		if (um_nr_shfile(&r) && r.pa - pa < size) {     /* a range lies in one file: whole */
			um_nr_clip_locked(x, r.va, r.end);
			continue;               /* the next one is at i now */
		}
		i++;
	}
	um_q_flush_locked(x);
	UM_UNLOCK();
}

/* the file range at va, shared or private: its rights (UMP_*), 0: none. *priv: which of them */
uint32_t
um_pmap_fs_at(pmap_t pmap, uint64_t va, bool *priv)
{
	struct um_pmap_ext *x = um_ext(pmap);
	uint32_t hw = 0;

	*priv = false;
	if (pmap == kernel_pmap || __atomic_load_n(&x->nr.n, __ATOMIC_RELAXED) == 0) {
		return 0;
	}
	UM_LOCK_SH(x);
	const uint32_t i = umnr_first(&x->nr, va);
	if (i < x->nr.n && x->nr.r[i].va <= va && (x->nr.r[i].flags & UMNR_FILE)) {
		hw = x->nr.r[i].hw;
		*priv = (x->nr.r[i].flags & UMNR_HOSTED) != 0;
	}
	UM_UNLOCK_SH(x);
	return hw;
}

/* the calling thread runs in the process of pmap: it can use the program's addresses */
bool
um_pmap_fs_inside(pmap_t pmap)
{
	const struct um_pmap_ext *x = um_ext(pmap);

	return pmap != kernel_pmap && x->as_valid && um_ip_self != NULL && um_ip_self(x->as) == 1;
}

/*
 * vm_fault_um_around enters neighbours that are resident below the top object without a question to a host-owned one. So it does not run on an entry that
 * a private range may take over (um_faultaround.c looks after begin), and such a range waits for those that began before (wait).
 */
void
um_pmap_fs_around(pmap_t pmap, int d)
{
	__c11_atomic_fetch_add(&um_ext(pmap)->fs_around, (uint32_t)d, __ATOMIC_SEQ_CST);
}

bool
um_pmap_fs_around_busy(pmap_t pmap)
{
	return __c11_atomic_load(&um_ext(pmap)->fs_around, __ATOMIC_SEQ_CST) != 0;
}

void
um_pmap_fs_around_wait(pmap_t pmap)
{
	for (uint32_t n = 0; um_pmap_fs_around_busy(pmap); n++) {
		mutex_pause(n > 8 ? 8 : n);
	}
}

/*
 * May [va, va + len), inside one page, be copied on the program's own address (um_fs_copyio.h)? Yes for a file range with the rights for it, when
 * this host thread runs in the program's process and the kernel side is there and wired. The caller has preemption off from before this until its
 * copy is done, so it stays on this host thread. No lock is held during the copy: what the address is by then is up to Linux, as for the program's
 * own threads, and by the same rule: the vCPU is counted in nrun from before the look to the end of the copy, so who takes the address away sends
 * that to Linux before it lets go of the lock (um_q_sync_locked), and nothing older waits in the queue. Another thread may have unmapped it,
 * lowered its rights, or put something else there: then the copy does what a store by that program would do, or faults, and a fault ends the copy.
 * True: um_pmap_fs_copy_end must follow the copy.
 */
bool
um_pmap_fs_copy_begin(pmap_t pmap, uint64_t va, uint64_t len, uint32_t access, const void *kbuf, uint64_t klen, bool kwrite)
{
	struct um_pmap_ext *x = um_ext(pmap);
	const uint64_t k = (uint64_t)(uintptr_t)kbuf;
	const uint32_t kneed = UMP_R | (kwrite ? UMP_W : 0);

	if (__atomic_load_n(&x->nr.n, __ATOMIC_RELAXED) == 0 || !um_pmap_fs_inside(pmap)) {
		return false;
	}
	for (uint64_t p = trunc_page_64(k); kbuf != NULL && p < k + klen; p += PAGE_SIZE) {
		if (!(p - um_kheap_base < um_kheap_size) && !(p - um_kbasement_base < um_kbasement_size)) {
			continue;
		}
		const umpt_entry_t *ks = umpt_slot(&um_kernel_ext.pt, p, false);
		const umpt_entry_t ke = ks != NULL ? __atomic_load_n(ks, __ATOMIC_RELAXED) : 0;
		if ((ke & (UMPT_VALID | UMPT_WIRED)) != (UMPT_VALID | UMPT_WIRED) || (umpt_hwprot(ke) & kneed) != kneed) {
			return false;
		}
	}
	__atomic_fetch_add(&x->nrun, 1, __ATOMIC_SEQ_CST);      /* as um_pmap_user_enter */
	UM_LOCK_SH(x);
	const uint32_t i = umnr_first(&x->nr, va);
	const bool ok = i < x->nr.n && x->nr.r[i].va <= va && va + len <= x->nr.r[i].end && (x->nr.r[i].flags & UMNR_FILE) &&
	    (access & ~x->nr.r[i].hw & UMP_RWX) == 0;
	if (ok) {
		um_q_flush_locked(x);
	}
	UM_UNLOCK_SH(x);
	if (!ok) {
		um_pmap_fs_copy_end(pmap);
	}
	return ok;
}

void
um_pmap_fs_copy_end(pmap_t pmap)
{
	__atomic_fetch_sub(&um_ext(pmap)->nrun, 1, __ATOMIC_RELEASE);
}
