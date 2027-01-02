/*
 * um_fs_hosted.h - private file mappings that belong to Linux (um_fs.h). Included at the end of um_hosted.c.
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 *
 * A private entry's own object (copy on write resolved by stock, no page yet) becomes a host-owned object of um_hosted.c like that of anonymous memory;
 * the only difference is what an untouched page is: the file's page, for Linux through the mapping, for XNU through the object's shadow, the DAX
 * window's object. So a conversion brings back the changed pages only (um_pmap_hosted_take, UMNR_FILE), and everything else, fork, remap, copies,
 * wiring, limits, deletion, is um_hosted.c's as it is.
 */
#include "um_fs.h"

/* [0] not this process's own map, [1] too large, [2] all tasks together have too much, [3] near the task's limit, [4] the object is not a new plain one,
   [5] a caller that converts is at work, [6] no account, [7] the mapping failed */
uint64_t um_fs_ref[UM_FS_REF_N];

static bool
um_fs_refuse(int why)
{
	os_atomic_inc(&um_fs_ref[why], relaxed);
	return false;
}

/* object locked: made by stock's copy on write for this entry alone, and nothing has happened to it since */
static bool
um_fs_object_new(vm_object_t o, uint64_t size)
{
	return o->internal && !o->um_native && o->resident_page_count == 0 && !o->pager_created && o->pager == MEMORY_OBJECT_NULL &&
	       os_ref_get_count_raw(&o->ref_count) == 1 && o->paging_in_progress == 0 && o->activity_in_progress == 0 &&
	       o->vo_copy == VM_OBJECT_NULL && o->shadow != VM_OBJECT_NULL && !o->shadow_severed && o->vo_size == size &&
	       o->purgable == VM_PURGABLE_DENY && o->copy_strategy == MEMORY_OBJECT_COPY_SYMMETRIC && !o->true_share && !o->named &&
	       o->wired_page_count == 0;
}

struct um_nobj *
um_fs_nobj_new(void)
{
	return kalloc_type(struct um_nobj, Z_WAITOK | Z_ZERO | Z_NOFAIL);
}

void
um_fs_nobj_free(struct um_nobj *h)
{
	if (h != NULL) {
		kfree_type(struct um_nobj, h);
	}
}

bool
um_fs_adopt(vm_map_t map, const struct um_fs_ent *e, uint64_t fpa, struct um_nobj **hp)
{
	const vm_object_t object = e->object;
	const pmap_t pmap = vm_map_pmap(map);
	const uint64_t size = e->end - e->start;

	if (!um_hosted_on || map != current_map() || map != current_task()->map || pmap == kernel_pmap || size == 0 || map->mapped_in_other_pmaps) {
		return um_fs_refuse(0);
	}
	struct um_ho_need need = { .last = true };
	bool near;
	if (um_ho_ask(size, &need, &near) < size) {
		return um_fs_refuse(3);
	}
	struct um_nobj *const h = *hp;
	h->pmap = pmap;
	h->kind = &um_kind_hosted;
	h->va = e->start;
	h->size = size;
	h->object = object;
	h->fvp = e->vp;
	vm_object_lock(object);
	if (!um_fs_object_new(object, size)) {
		vm_object_unlock(object);
		*h = (struct um_nobj){ 0 };
		return um_fs_refuse(4);
	}
	h->pa = os_atomic_add_orig(&um_ho_next, size, relaxed);
	/* from here as um_ho_grant */
	h->np = um_np_get(pmap);
	um_np_lock(h->np);
	const bool gated = um_ho_gated(pmap);
	if (gated || !um_ho_charge(h, size, size)) {
		um_np_unlock(h->np);
		vm_object_unlock(object);
		*h = (struct um_nobj){ 0 };
		return um_fs_refuse(gated ? 5 : 6);
	}
	*hp = NULL;                     /* the record is the object's now, also when the mapping fails (um_ho_forget) */
	um_nreg_add_locked(h, e->alias);
	os_atomic_inc(&um_ho_n, relaxed);
	um_np_unlock(h->np);
	object->um_native = TRUE;
	const uint64_t live = os_atomic_add(&um_ho_live, size, relaxed);
	os_atomic_max(&um_ho_peak, live, relaxed);
	const bool ok = um_pmap_fs_private(pmap, e->start, size, h->pa, fpa, e->prot) == KERN_SUCCESS;
	if (!ok) {
		um_ho_forget(h, object, false);         /* a stock object again */
	}
	vm_object_unlock(object);
	return ok ? true : um_fs_refuse(7);
}

uint32_t
um_fs_maps(const struct um_tasks *ts, vm_map_t *maps, uint32_t max)
{
	uint32_t n = 0;

	for (uint32_t i = 0; i < ts->n && n < max; i++) {
		const task_t t = ts->t[i];
		task_lock(t);                   /* its map stays while it is looked at; also one that is ending has its ranges still */
		if (t->map != VM_MAP_NULL && t->map != kernel_map) {
			vm_map_reference(t->map);
			maps[n++] = t->map;
		}
		task_unlock(t);
	}
	return n;
}

/* one private mapping of vp in the page map, as [*va, *end); false: none */
static bool
um_fs_private_of(pmap_t pmap, const struct vnode *vp, uint64_t *va, uint64_t *end)
{
	struct um_nprog *const np = um_np_of(pmap);
	struct um_nobj *h;

	um_np_lock(np);
	for (h = um_np_recs(np); h != NULL && (h->kind != &um_kind_hosted || h->pmap != pmap || h->fvp != vp); h = h->pnext) {
	}
	if (h != NULL) {
		*va = h->va;
		*end = h->va + h->size;
	}
	um_np_unlock(np);
	return h != NULL;
}

/*
 * A task made after the list was taken has no private range of vp: such a range is made in its own task at a fault, which counts it (privs), so the
 * caller asks again; and a fork converts them (UM_HO_FORK) or, by clone, gives the child plain ones
 */
uint32_t
um_fs_take_back(struct vnode *vp)
{
	struct um_tasks ts;
	uint32_t n, left = 0;

	um_tasks_take(&ts, "um_fs_take_back");
	vm_map_t *const maps = kalloc_type(vm_map_t, ts.size, Z_WAITOK | Z_NOFAIL);
	const uint32_t size = ts.size;
	n = um_fs_maps(&ts, maps, size);

	for (uint32_t i = 0; i < n; i++) {
		uint64_t va, end, last = 0;
		for (uint32_t tries = 0; um_fs_private_of(vm_map_pmap(maps[i]), vp, &va, &end); last = va) {
			tries = va == last ? tries + 1 : 0;
			if (tries > 40) {
				left++;
				break;
			}
			if (tries != 0) {
				mutex_pause(MIN(tries, 8));
			}
			um_hosted_end(um_hosted_begin(maps[i], va, end, UM_HO_SHARED, 0), maps[i]);
		}
	}
	um_fs_refs_put(maps, n, size, &ts);
	return left;
}
