/*
 * um_ho_adopt_map.h - part of um_w_vm_map.c: every plain private anonymous entry becomes host-owned, the entry side.
 *
 * An entry with plain private anonymous memory gets a new object that belongs to the host, and what its old object (with everything below that
 * one) shows through the entry is copied there, page by page. Nobody can tell the difference: the entry is private, so nothing
 * but this entry can show later writes. That holds for memory after a fork, a message or a vm_copy too: the others keep the old object.
 * Locks: the entry exclusively, for the whole time; the old objects shared, all of them, so that no page of them moves; then the new object.
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#include "um_ho_adopt.h"
#define UM_HO_CHAIN 16u         /* objects below one another. More: stock's collapse has to shorten it first */

/* what the entry alone says. Not here, with the reason: executable or once made for code (page validation); wired (the kernel uses the
   frames); permanent; shared by inheritance; memory accounted by a driver; no rights at all (nothing can be in it) */
static bool
um_ha_entry_ok(vm_map_entry_t e)
{
	return !e->is_sub_map && (e->protection & VM_PROT_READ) != 0 && (e->protection & VM_PROT_ALLEXEC) == 0 && !e->used_for_jit &&
	       !e->csm_associated && !e->translated_allow_execute && e->wired_count == 0 && e->user_wired_count == 0 && !e->vme_permanent &&
	       !e->is_shared && e->inheritance != VM_INHERIT_SHARE && !e->iokit_acct && e->use_pmap && !e->superpage_size && !e->vme_atomic &&
	       !e->vme_kernel_object && !e->no_cache && !e->zero_wired_pages && !e->vme_xnu_user_debug;
}

/* e is locked by the caller, object is its object and not marked for a copy: how many entries of map show object at the same distance? */
static uint32_t
um_ha_own_refs(vm_map_t map, vm_map_entry_t e, vm_object_t object)
{
	const uint64_t base = e->vme_start - VME_OFFSET(e);
	uint32_t n = 1, left = 4096;

	vm_map_ilk_lock_shared(map);
	for (int back = 0; back < 2; back++) {
		for (vm_map_entry_t o = back ? e->vme_prev : e->vme_next; o != vm_map_to_entry(map) && left != 0; o = back ? o->vme_prev : o->vme_next, left--) {
			if (back ? o->vme_end <= base : o->vme_start >= base + object->vo_size) {
				break;
			}
			n += !o->is_sub_map && !o->vme_kernel_object && VME_OBJECT(o) == object && o->vme_start - VME_OFFSET(o) == base;
		}
	}
	vm_map_ilk_unlock_shared(map);
	return n;
}

static bool
um_ha_page_ok(vm_page_t m)
{
	return !m->vmp_busy && !m->vmp_absent && !VMP_ERROR_GET(m) && !m->vmp_restart && !m->vmp_unusual && !m->vmp_cleaning && !m->vmp_overwriting &&
	       !m->vmp_laundry && !vm_page_is_guard(m) && !vm_page_is_private(m) && !vm_page_is_fictitious(m) && m->vmp_cs_validated == 0 && m->vmp_cs_tainted == 0 &&
	       m->vmp_cs_nx == 0 && !m->vmp_xpmapped;
}

/* the frame that shows at offset o of the entry, through the n objects of ch (all locked). 0: none */
static uint64_t
um_ha_pa(const vm_object_t *ch, const uint64_t *at, uint32_t n, uint64_t o)
{
	for (uint32_t i = 0; i < n; i++) {
		const vm_page_t m = at[i] + o < ch[i]->vo_size && ch[i]->resident_page_count != 0 ? vm_page_lookup(ch[i], at[i] + o) : VM_PAGE_NULL;
		if (m != VM_PAGE_NULL) {
			return ptoa_64(VM_PAGE_GET_PHYS_PAGE(m));
		}
	}
	return 0;
}

/* want: open the step with this address too; ~0: only what holds pages */
static bool
um_ha_adopt(vm_map_t map0, uint64_t start, uint64_t end, uint64_t want, vm_prot_t prot, struct um_ho_need *need)
{
	vm_map_t map = map0;
	const pmap_t pmap = vm_map_pmap(map0);
	const uint64_t size = end - start;
	const uint8_t sh = um_ho_shift(size);
	vm_object_t ch[UM_HO_CHAIN], old = VM_OBJECT_NULL, fresh = VM_OBJECT_NULL;
	uint64_t at[UM_HO_CHAIN], open[UM_HO_STEPS / 64] = { 0 }, had[UM_HO_STEPS / 64];       /* had: steps with pages of XNU */
	uint32_t n = 0, refs = 0;
	uint64_t oldoff = 0;
	bool done = false, any = want != ~0ull, ours = false;

	VM_MAP_LOCK_CTX_DECLARE(ctx);
	vm_map_lock_ctx_init(ctx);
	if (vm_map_range_ex_lock(ctx, &map, start, end, VMRL_EX_ATOMIC) != KERN_SUCCESS) {
		return false;
	}
	const vm_map_entry_t e = vm_map_range_atomic_next(ctx);
	if (e == VM_MAP_ENTRY_NULL || e->vme_start != start || e->vme_end != end || !um_ha_entry_ok(e) || (prot & ~e->protection & VM_PROT_ALL) != 0) {
		goto out;                       /* changed since the caller looked */
	}
	const vm_object_t top = VME_OBJECT(e);
	if (top != VM_OBJECT_NULL && top->um_native) {
		done = want != ~0ull && !e->needs_copy && um_ho_open(top, pmap, want, start, end, VME_OFFSET(e), e->protection, need);
		goto out;
	}
	if ((VME_OFFSET(e) & PAGE_MASK) != 0) {
		goto out;
	}
	if (top != VM_OBJECT_NULL) {
		/* before the count and after it: a neighbour that goes away between the two must not hide somebody else's reference */
		const uint32_t before = os_ref_get_count_raw(&top->ref_count);
		refs = e->needs_copy ? 0 : um_ha_own_refs(map0, e, top);
		uint64_t o = VME_OFFSET(e);
		for (vm_object_t c = top; c != VM_OBJECT_NULL; o += c->vo_shadow_offset, c = c->shadow) {
			if (n == UM_HO_CHAIN) {
				UM_HA_INC(UM_HA_N_DEEP);
				goto unlock;
			}
			vm_object_lock_shared(c);
			ch[n] = c;
			at[n++] = o;
			/* anonymous all the way down, not purgeable, not a driver's, nothing a signature check could ask about, not being torn down */
			if (!c->internal || !c->alive || c->terminating || c->purgable != VM_PURGABLE_DENY || c->vo_ledger_tag || c->private || c->phys_contiguous ||
			    c->code_signed || c->blocked_access || c->shadow_severed || c->um_native || c->object_is_shared_cache || c->transposed ||
			    (o & PAGE_MASK) != 0 || (c->wimg_bits & VM_WIMG_MASK) != VM_WIMG_USE_DEFAULT || (n == 1 && c->wired_page_count != 0)) {
				UM_HA_INC(!c->internal ? UM_HA_N_FILE : c->purgable != VM_PURGABLE_DENY || c->vo_ledger_tag ? UM_HA_N_PURGE :
				    c->code_signed ? UM_HA_N_SIGNED : UM_HA_N_CHAIN);
				goto unlock;
			}
			if (c->pager_created || c->pager != MEMORY_OBJECT_NULL) {
				UM_HA_INC(UM_HA_N_PAGED);       /* some of it may be in the compressor */
				goto unlock;
			}
		}
		/* not marked for a copy: is it ours alone? A delayed copy of it holds one reference and reads it as it is now, which stays so */
		if (!e->needs_copy && (top->named || top->paging_in_progress != 0 || top->activity_in_progress != 0 ||
		    before != refs + (top->vo_copy != VM_OBJECT_NULL) || os_ref_get_count_raw(&top->ref_count) != refs + (top->vo_copy != VM_OBJECT_NULL))) {
			UM_HA_INC(UM_HA_N_SHARED);
			goto unlock;
		}
		for (uint32_t i = 0; i < n; i++) {
			vm_page_t m;
			vm_page_queue_iterate(&ch[i]->memq, m, vmp_listq) {
				const uint64_t po = m->vmp_offset - at[i];
				if (m->vmp_offset < at[i] || po >= size) {
					continue;
				}
				if (!um_ha_page_ok(m)) {
					UM_HA_INC(UM_HA_N_PAGE);
					goto unlock;
				}
				open[(po >> sh) / 64] |= 1ull << ((po >> sh) & 63);
				any = true;
			}
		}
	}
	if (!any) {
		goto unlock;
	}
	memcpy(had, open, sizeof(had));
	const uint64_t most = want != ~0ull ? um_ho_opening() : 0;
	bool near = false, in = false;          /* the page of the fault: must it be there at the end, is it */
	uint64_t opened = 0;                    /* bytes given that nobody has touched */
	uint64_t bs = 0, be = 0, less = 0;      /* the first block, offsets, when nothing of its step is XNU's: open still says what is there */
	/* what the program cannot write and what is not there is not charged: Linux shows its zero page (UMNR_ZERO) */
	const bool ro = um_hosted_exact != 0 && (e->protection & VM_PROT_WRITE) == 0;
	const uint8_t g0 = want != ~0ull && !ro ? um_ho_grow0() : 0;
	if (want != ~0ull) {
		const uint64_t k = (want - start) >> sh;
		if (g0 != 0 && (open[k / 64] & (1ull << (k & 63))) == 0) {
			bs = (want - start) >> g0 << g0;
			be = MIN(bs + (1ull << g0), size);
			less = MIN(1ull << sh, size - (k << sh)) - (be - bs);
		}
		if (!ro && (open[k / 64] & (1ull << (k & 63))) != 0) {
			struct um_ho_need n1 = { .last = true };        /* XNU's pages of the step decide its size; only: must the page of the fault be there? */
			(void)um_ho_ask(PAGE_SIZE, &n1, &near);
		} else if (!ro) {
			const uint64_t len = be != 0 ? be - bs : MIN(1ull << sh, size - (k << sh)), q = um_ho_ask(len, need, &near);
			if (q == 0) {
				goto unlock;
			}
			if (q < len) {          /* only the page of the fault; the rest of the step is a hole */
				bs = want - start;
				be = bs + q;
				less = MIN(1ull << sh, size - (k << sh)) - q;
			}
		}
		open[k / 64] |= 1ull << (k & 63);
		if (!ro && !near && be == 0 && most > 1ull << sh && (had[k / 64] & (1ull << (k & 63))) == 0) {
			const uint64_t w = (want - start) / most * most, lim = (MIN(w + most, size) + (1ull << sh) - 1) >> sh;
			uint64_t a = k, b = k + 1;
			while (a > w >> sh && (had[(a - 1) / 64] & (1ull << ((a - 1) & 63))) == 0) {
				a--;
			}
			while (b < lim && (had[b / 64] & (1ull << (b & 63))) == 0) {
				b++;
			}
			if (b - a > 1 && um_ho_opening_ok(MIN(b << sh, size) - (a << sh))) {
				for (uint64_t i = a; i < b; i++) {
					open[i / 64] |= 1ull << (i & 63);
				}
			}
		}
	}
	if (ro) {
		uint64_t runs = 1;
		bool was = false;
		for (uint64_t o = 0; o < size; o += PAGE_SIZE) {
			if ((open[(o >> sh) / 64] & (1ull << ((o >> sh) & 63))) == 0) {
				o = (((o >> sh) + 1) << sh) - PAGE_SIZE;
				continue;
			}
			const bool there = um_ha_pa(ch, at, n, o) != 0;
			less += there ? 0 : PAGE_SIZE;
			runs += there != was || (o & ((1ull << sh) - 1)) == 0;
			was = there;
		}
		if (um_pmap_pieces(pmap) + runs > UM_HO_PIECES) {
			UM_HA_INC(UM_HA_N_MANY);
			goto unlock;
		}
		os_atomic_add(&um_ha_n[UM_HA_N_ZKIB], less >> 10, relaxed);
	}
	struct um_nobj *const h = um_ho_make(map0, start, size, VME_ALIAS(e), open, sh, less,
	    e->needs_copy ? VM_OBJECT_NULL : top, &fresh, need);
	if (h == NULL) {
		goto unlock;
	}
	const uint64_t cookie = um_ho_cookie(h), stp = 1ull << sh;
	const uint32_t np = (uint32_t)(MIN(MAX(stp, most), size) >> PAGE_SHIFT);
	uint64_t *pa = kalloc_data(np * sizeof(*pa), Z_WAITOK);         /* a step of an entry over 4 GiB is large: not Z_NOFAIL */
	bool given = false, bad = false;
	if (pa == NULL) {
		um_ho_unmake(h, fresh);
		goto unlock;
	}
	/* from here no thread of the program gets at the pages: a new fault waits for the entry. What was mapped leaves the ledgers */
	pmap_remove_options(pmap, start, end, PMAP_OPTIONS_REMOVE);
	for (uint64_t s = 0, run; s < size && !bad; s += run) {
		run = stp;
		if ((open[(s >> sh) / 64] & (1ull << ((s >> sh) & 63))) == 0) {
			continue;
		}
		const bool block = be != 0 && s >> sh == bs >> sh;
		/* neighbours without a page of XNU go in one piece; one with pages alone, because the host copies them with a lock held */
		while (!block && (had[(s >> sh) / 64] & (1ull << ((s >> sh) & 63))) == 0 && run + stp <= most && s + run < size) {
			const uint64_t i = (s + run) >> sh;
			if ((open[i / 64] & ~had[i / 64] & (1ull << (i & 63))) == 0 || (be != 0 && i == bs >> sh)) {
				break;
			}
			run += stp;
		}
		const uint64_t p = block ? bs : s, len = block ? be - bs : MIN(run, size - s);
		for (uint64_t o = 0; o < len; o += PAGE_SIZE) {
			pa[o >> PAGE_SHIFT] = um_ha_pa(ch, at, n, p + o);
			os_atomic_add(&um_ha_n[UM_HA_N_PAGES], pa[o >> PAGE_SHIFT] != 0, relaxed);
			opened += pa[o >> PAGE_SHIFT] == 0 && !ro ? PAGE_SIZE : 0;
			in |= pa[o >> PAGE_SHIFT] != 0 && start + p + o == want;
		}
		if (um_pmap_hosted_give(pmap, start + p, len, cookie + p, e->protection, pa) != KERN_SUCCESS) {
			UM_HA_INC(UM_HA_N_GIVE);
			if (given) {            /* the program may have written to the first part by now: neither side has all of it */
				panic("xnu-um hosted: the host has no room for the rest of 0x%llx-0x%llx", (unsigned long long)start, (unsigned long long)end);
			}
			bad = true;
		} else {
			given = true;
			os_atomic_add(&um_ha_n[UM_HA_N_KIB], len >> 10, relaxed);
		}
	}
	kfree_data(pa, np * sizeof(*pa));
	if (bad) {
		um_ho_unmake(h, fresh);         /* the old object has it all, and the next fault maps it again */
		goto unlock;
	}
	um_ho_given(h, be != 0 ? g0 : 0);
	VME_OBJECT_SET(e, fresh, false, 0);
	VME_OFFSET_SET(e, 0);
	const bool was_cow = e->needs_copy;
	e->needs_copy = FALSE;
	um_ho_opened(h, pmap, want, opened, near && !in);
	vm_object_unlock(fresh);
	old = top;
	oldoff = at[0];
	ours = top != VM_OBJECT_NULL && !was_cow && top->vo_copy == VM_OBJECT_NULL && refs > 1;
	done = true;
	UM_HA_INC(UM_HA_N_ADOPT);
unlock:
	while (n > 0) {
		vm_object_unlock(ch[--n]);
	}
out:
	vm_map_range_ex_unlock(ctx, &map);
	if (old != VM_OBJECT_NULL) {
		if (ours) {
			/* other entries of this map keep the object, but none of them shows this part, and nobody else has the object */
			vm_object_lock(old);
			for (uint64_t o = oldoff; o < oldoff + size && old->vo_copy == VM_OBJECT_NULL && old->resident_page_count != 0; o += PAGE_SIZE) {
				const vm_page_t m = vm_page_lookup(old, o);
				if (m != VM_PAGE_NULL && um_ha_page_ok(m) && !VM_PAGE_WIRED(m)) {
					if (m->vmp_pmapped) {
						pmap_disconnect(VM_PAGE_GET_PHYS_PAGE(m));
					}
					VM_PAGE_FREE(m);
				}
			}
			vm_object_unlock(old);
		}
		vm_object_deallocate(old);
	}
	return done;
}

int
um_hosted_touch(vm_map_t map, uint64_t va, vm_prot_t prot)
{
	struct um_ho_need need = { 0 };
	uint32_t folds = 0;
	uint64_t s, t;
	bool nat;

	if (__probable(um_hosted_all == 0) || !um_hosted_on || (prot & VM_PROT_ALLEXEC) != 0 || map == VM_MAP_NULL || map != current_map() ||
	    !um_ho_can_adopt(map)) {
		return false;
	}
	va = trunc_page_64(va);
again:
	s = t = 0;
	nat = false;
	vm_map_ilk_lock_shared(map);
	const vm_map_entry_t e = vm_map_is_sealed(map) ? VM_MAP_ENTRY_NULL : vm_map_lookup(map, va);
	if (e != VM_MAP_ENTRY_NULL && um_ha_entry_ok(e) && (prot & ~e->protection & VM_PROT_ALL) == 0) {
		const vm_object_t o = VME_OBJECT(e);
		if (o == VM_OBJECT_NULL || o->internal) {
			s = e->vme_start;
			t = e->vme_end;
			nat = o != VM_OBJECT_NULL && o->um_native;
		}
	}
	vm_map_ilk_unlock_shared(map);
	if (t == 0) {
		return false;
	}
	if (nat && um_pmap_hosted_there(vm_map_pmap(map), va, prot)) {
		return true;                    /* touch it again */
	}
	need.why = UM_HO_NEED_NONE;
	if (um_ha_adopt(map, s, t, va, prot, &need)) {
		return true;
	}
	/* no lock is held here */
	if (need.why == UM_HO_NEED_FOLD && folds < 3) {
		need.last = ++folds >= 2;
		um_ho_slim(map);
		goto again;
	}
	if (need.why == UM_HO_NEED_ROOM) {
		const int w = um_ho_wait(need.size, need.cause);
		if (w < 0) {
			return 2;
		}
		if (w > 0) {
			goto again;
		}
	}
	um_ho_due_again(vm_map_pmap(map));      /* stock brings a page in now: the sweep tries again */
	return false;
}

static void
um_ha_sweep(vm_map_t map)
{
	uint64_t va = 0;

	UM_HA_INC(UM_HA_N_SWEEP);
	for (;;) {
		vm_map_entry_t e;
		uint64_t s = 0, t = 0;
		const void *mixed = NULL;
		vm_map_ilk_lock_shared(map);
		(void)vm_map_lookup_or_next(map, va, &e);
		for (; e != vm_map_to_entry(map) && e != VM_MAP_ENTRY_NULL; e = e->vme_next) {
			if (e->vme_start < va || !um_ha_entry_ok(e)) {
				continue;
			}
			/* the object belongs to the entry, whose reference keeps it while the map is locked. A guess: um_ha_adopt looks again */
			const vm_object_t o = VME_OBJECT(e);
			if (o == VM_OBJECT_NULL || !o->internal || (o->um_native && o->resident_page_count == 0) ||
			    (o->resident_page_count == 0 && o->shadow == VM_OBJECT_NULL)) {
				continue;
			}
			s = e->vme_start;
			t = e->vme_end;
			mixed = o->um_native ? o : NULL;
			break;
		}
		vm_map_ilk_unlock_shared(map);
		if (t == 0) {
			return;
		}
		if (mixed != NULL && !um_ho_is_anon(mixed)) {
			va = t;                 /* memory of another kind (um_shm.c), or of a file: it would not be taken again */
			continue;
		}
		if (mixed != NULL) {            /* some pages came back by faults: all of it to XNU first, then all to the host */
			um_ho_back(map, s, t);
			UM_HA_INC(UM_HA_N_MOVED);
		}
		(void)um_ha_adopt(map, s, t, ~0ull, VM_PROT_NONE, &(struct um_ho_need){ 0 });
		va = t;
	}
}

void
um_hosted_sweep(vm_map_t map)
{
	if (um_hosted_all != 0 && map == current_map() && um_ho_due(map)) {
		if (um_ho_can_adopt(map) && !vm_map_is_sealed(map)) {
			um_ha_sweep(map);
		}
		um_shm_sweep(map);              /* kind M: nothing with um_shm=0 */
	}
}

void
um_hosted_sweep_now(vm_map_t map)
{
	if (um_hosted_all != 0 && map == current_map() && um_ho_can_adopt(map) && !vm_map_is_sealed(map)) {
		um_ha_sweep(map);
	}
}
