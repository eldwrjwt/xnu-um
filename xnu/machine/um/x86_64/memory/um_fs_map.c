/*
 * um_fs_map.c - what a map entry says about a file mapping (um_fs.h). No page is looked at and nothing is prepared or changed, but for
 * um_fs_locked_ex, where stock's own code resolves the copy on write of a private entry.
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 * UM-COMPONENT: osfmk
 */
#define VM_UNSAFE_TYPES 1  /* as vm_map.c */
#include <mach/mach_types.h>
#include <kern/kern_types.h>
#include <vm/vm_map_internal.h>
#include <vm/vm_map_lock_internal.h>
#include <vm/vm_fault_internal.h>
#include <vm/vm_object_internal.h>
#include <vm/vm_protos_internal.h>
#include <vm/vm_ubc.h>
#include <vm/pmap.h>
#include "um_fs.h"

extern uint32_t vnode_vid(struct vnode *);
extern void vnode_hold(struct vnode *);

/*
 * The entry is locked, so its object stays (the map's interlock is not enough: stock changes an entry's object with only the entry locked). hold: f->vp,
 * when set, gets a hold (vnode_hold: one atomic add) while the entry, or the object below that names the vnode, is still locked.
 */
static enum um_fs_kind
um_fs_entry_get(vm_map_entry_t e, struct um_fs_ent *f, bool hold)
{
	vm_object_t o = e->is_sub_map ? VM_OBJECT_NULL : VME_OBJECT(e);

	*f = (struct um_fs_ent){ .start = e->vme_start, .end = e->vme_end };
	if (o == VM_OBJECT_NULL) {
		return UM_FE_NONE;
	}
	f->object = o;
	f->off = VME_OFFSET(e);
	f->prot = e->protection;
	f->maxprot = e->max_protection;
	f->alias = VME_ALIAS(e);
	f->plain = e->wired_count == 0 && e->user_wired_count == 0 && !e->superpage_size && !e->used_for_jit && !e->iokit_acct &&
	    !e->vme_xnu_user_debug && !e->csm_associated && !e->vme_resilient_codesign && !e->vme_resilient_media && !e->vme_atomic;
	f->fresh = true;
	if (!o->internal && o->pager != MEMORY_OBJECT_NULL && (f->vp = vnode_pager_lookup_vnode(o->pager)) != NULL) {
		f->vid = vnode_vid(f->vp);      /* the mapping keeps the vnode: this is its number */
		if (hold) {
			vnode_hold(f->vp);
		}
		f->plain = f->plain && !e->needs_copy;
		return f->kind = UM_FE_FILE;
	}
	/* down through the copies: what has no page of its own on the way shows the file */
	const bool copies = o->internal;
	bool own = false;
	vm_object_lock_shared(o);
	for (int n = 0; o->internal && o->shadow != VM_OBJECT_NULL && n < 16; n++) {
		const vm_object_t s = o->shadow;
		f->fresh = f->fresh && o->resident_page_count == 0 && !o->pager_created && o->pager == MEMORY_OBJECT_NULL && !o->um_native && !o->shadow_severed;
		own = own || o->um_native;
		f->off += o->vo_shadow_offset;
		vm_object_lock_shared(s);
		vm_object_unlock(o);
		o = s;
	}
	if (!o->internal && o->pager != MEMORY_OBJECT_NULL) {
		f->vp = um_dax_pager_file(o->pager, &f->vid);
		if (hold && f->vp != NULL) {
			vnode_hold(f->vp);
		}
	}
	vm_object_unlock(o);
	if (f->vp == NULL) {
		return UM_FE_NONE;
	}
	if (!copies) {
		return f->kind = UM_FE_DAX;
	}
	/* private: with no page of its own and no right to write (now) it only reads the file */
	return f->kind = f->fresh && !own && !(f->prot & VM_PROT_WRITE) ? UM_FE_DAX : UM_FE_PRIV;
}

int
um_fs_look(vm_map_t map, uint64_t va, struct um_fs_ent *f, bool wait)
{
	vm_map_t m2 = map;
	int k = UM_FE_NONE;

	if (!wait && current_thread()->vm_map_lock_ctx_held != NULL) {
		return UM_FE_BUSY;      /* this thread is inside a range lock of its own */
	}
	VM_MAP_LOCK_CTX_DECLARE(ctx);
	vm_map_lock_ctx_init(ctx);
	const kern_return_t kr = vm_map_range_sh_lock(ctx, &m2, va, va + PAGE_SIZE, wait ? VMRL_SH_ATOMIC : VMRL_SH_ATOMIC | VMRL_SH_TRY_LOCK_ENTRY);
	if (kr != KERN_SUCCESS) {
		return !wait && kr == VMRL_ERR_LOCK_ALREADY_HELD ? UM_FE_BUSY : -1;
	}
	const vm_map_entry_t e = vm_map_range_atomic_next(ctx);
	if (e != VM_MAP_ENTRY_NULL && vm_map_lock_ctx_get_map(ctx) == map) {
		k = um_fs_entry_get(e, f, true);
	} else {
		*f = (struct um_fs_ent){ .start = va, .end = va + PAGE_SIZE };  /* inside a transparent submap: other addresses, no file of ours */
	}
	vm_map_range_sh_unlock(ctx, NULL);
	return k;
}

int
um_fs_locked(vm_map_t map, uint64_t va, int (*fn)(void *ctx, vm_map_t map, const struct um_fs_ent *e), void *fctx)
{
	struct vm_object_fault_info fi = { .interruptible = THREAD_UNINT };
	vm_map_t m2 = map, real = VM_MAP_NULL;
	vm_object_t object = VM_OBJECT_NULL;
	vm_map_entry_t entry = VM_MAP_ENTRY_NULL;
	vm_object_offset_t offset = 0;
	vm_prot_t prot = VM_PROT_NONE;
	boolean_t wired = FALSE;
	struct um_fs_ent f;
	int ret = 0;

	/* asked for reading: that never makes a shadow object, whatever the entry is */
	VM_MAP_LOCK_CTX_DECLARE(ctx);
	vm_map_lock_ctx_init(ctx);
	if (vm_map_lookup_object_and_lock_entry(&m2, va, VM_PROT_READ, &object, &entry, &offset, &prot, &wired, &fi, &real, ctx, NULL,
	    false) != KERN_SUCCESS) {
		return 0;
	}
	if (m2 == map && real == map && !wired && um_fs_entry_get(entry, &f, false) != UM_FE_NONE && f.start <= va && va < f.end) {
		ret = fn(fctx, map, &f);
	}
	vm_map_range_sh_unlock(ctx, NULL);
	return ret;
}

int
um_fs_locked_ex(vm_map_t map, uint64_t start, uint64_t end, int (*fn)(void *ctx, vm_map_t map, const struct um_fs_ent *e), void *fctx)
{
	vm_map_t m2 = map;
	struct um_fs_ent f;
	int ret = 0;

	VM_MAP_LOCK_CTX_DECLARE(ctx);
	vm_map_lock_ctx_init(ctx);
	if (vm_map_range_ex_lock(ctx, &m2, start, end, VMRL_EX_ATOMIC | VMRL_EX_RESOLVE_COW_AND_OBJ) != KERN_SUCCESS) {
		return 0;
	}
	const vm_map_entry_t e = vm_map_range_atomic_next(ctx);
	/* the entry of before, whole, and with an object that is only its own */
	if (e != VM_MAP_ENTRY_NULL && e->vme_start == start && e->vme_end == end && !e->is_sub_map && !e->needs_copy && !e->is_shared &&
	    VME_OBJECT(e) != VM_OBJECT_NULL && VME_OFFSET(e) == 0 && um_fs_entry_get(e, &f, false) == UM_FE_PRIV) {
		ret = fn(fctx, map, &f);
	}
	vm_map_range_ex_unlock(ctx, &m2);
	return ret;
}
