/*
 * xnu-um x86_64 wrapper TU: unmodified xnu-12377.121.6 osfmk/vm/vm_map.c compiled with the paravirtual prelude um_pv.h
 * (CR/MSR access -> virtual register file, cpuid -> virtual view, cli/sti/hlt -> soft mask). Replaces vm_map.o.
 * Four functions are renamed and wrapped below: in-process mode keeps the range of the kernel and the host program in
 * every user map taken. With the mode off each wrapper is the stock function and one compare.
 * Host-owned private memory (um_hosted.c): the calls below that read, share, wire or protect a range convert it first, page
 * queries add what the host holds, and fork may clone. With um_hosted off each of those wrappers is the stock function and one compare.
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * UM-COMPONENT: osfmk
 */
#define VM_UNSAFE_TYPES 1  /* per-object flag of the stock build */
#include "um_pv.h"
/* DAX: um_dax.c defines vm_map_enter_mem_object_control (hostfs read-only/private mappings use the DAX pager)
   and calls the stock one under this name */
#define vm_map_enter_mem_object_control um_real_vm_map_enter_mem_object_control
#define vm_map_fork      um_real_vm_map_fork
#define vm_map_exec      um_real_vm_map_exec
#define vm_map_terminate um_real_vm_map_terminate
#define vm_map_inherit   um_real_vm_map_inherit
/* host-owned private memory: these are defined below, around the stock ones */
#define vm_map_copyin um_real_vm_map_copyin
#define vm_map_copyin_common um_real_vm_map_copyin_common
#define vm_map_copyin_internal um_real_vm_map_copyin_internal
#define vm_map_remap um_real_vm_map_remap
#define vm_map_copy_extract um_real_vm_map_copy_extract
#define vm_map_wire_external um_real_vm_map_wire_external
#define vm_map_wire_kernel um_real_vm_map_wire_kernel
#define vm_map_wire_and_extract um_real_vm_map_wire_and_extract
#define vm_map_protect um_real_vm_map_protect
#define vm_map_purgable_control um_real_vm_map_purgable_control
#define vm_map_behavior_set um_real_vm_map_behavior_set
#define vm_map_copy_overwrite um_real_vm_map_copy_overwrite
#define vm_map_relocate um_real_vm_map_relocate
#define vm_map_reallocate um_real_vm_map_reallocate
#define vm_map_read_user um_real_vm_map_read_user
#define vm_map_write_user um_real_vm_map_write_user
#define vm_map_region um_real_vm_map_region
#define vm_map_region_recurse_64 um_real_vm_map_region_recurse_64
#define vm_map_page_info um_real_vm_map_page_info
#define vm_map_page_range_info_internal um_real_vm_map_page_range_info_internal
#define vm_map_enter_mem_object um_real_vm_map_enter_mem_object
#define vm_map_enter um_real_vm_map_enter
#include <vm/pmap.h>
#include <vm/vm_map_internal.h>
#include <vm/vm_object_internal.h>     /* declares it, so before the macro */
#include <vm/vm_map_lock_internal.h>
#include "um_hosted.h"
#include "um_ho_adopt.h"
#include "um_shm.h"
#include "um_hand.h"
/* the two places that give a range's data up (the names fold to constants): the entry is deleted, or gets the object of a copy that is written
   over it (entry locked exclusively). The second one meets host-owned memory only when it was not converted first: the look said no and
   stock still did a part, or the protection changed in between */
#define pmap_remove(p, s, e) do { \
	const bool um_del = __builtin_strcmp(__func__, "vm_map_delete_handle_entry") == 0 || \
	    __builtin_strcmp(__func__, "vm_map_copy_overwrite_transfer_object") == 0; \
	if (um_del && __improbable(um_hand_on)) { \
		um_hand_gone(p, s, e);  /* handed-over pages of the range go, with their charge */ \
	} \
	if (um_del && __improbable(um_hosted_on) && um_ho_n != 0) { \
		um_hosted_before_delete(p, (uint64_t)((e) - (s)), false); \
		um_hosted_keep(p, s, e); \
		um_hosted_unmap(p, s, e); \
	} \
	pmap_remove_options(p, s, e, PMAP_OPTIONS_REMOVE | \
	    (um_del ? PMAP_OPTIONS_UM_DELETE | PMAP_OPTIONS_UM_HELD : 0)); \
} while (0)
/* vm_map_protect keeps its range locked until the page map has the new rights. Stock takes rights away here and leaves
   it to a fault to give some; Linux gets those of its own memory at once. (Its name is another one here: see above) */
#define pmap_protect_options(p, s, e, pr, o, a) do { \
	const bool um_vmp = __builtin_strcmp(__func__, "um_real_vm_map_protect") == 0; \
	(pmap_protect_options)(p, s, e, pr, (o) | (um_vmp ? PMAP_OPTIONS_UM_HELD : 0), a); \
	if (um_vmp && __improbable(um_hosted_on) && !entry->is_sub_map && !entry->needs_copy && \
	    VME_OBJECT(entry) != VM_OBJECT_NULL && \
	    VME_OBJECT(entry)->um_native && (entry->protection & VM_PROT_READ) != 0 && \
	    (entry->protection & VM_PROT_EXECUTE) == 0) { \
		um_ho_rights(VME_OBJECT(entry), p, s, e, VME_OFFSET(entry), entry->protection); \
	} \
} while (0)
/*
 * Fork by clone: vm_map_fork passes over the host-owned entries. Its preflight must not prepare them (needs_copy, read-only), and its
 * loop does not see them. Both places run in the forking thread; the entry is locked by it in the loop, not yet in the preflight.
 */
static bool um_hofk_skip(vm_map_entry_t e, bool locked);
/*
 * What the child of a clone fork gets is one moment: a thread that writes to XNU's memory and then to Linux's may not leave a child with the
 * second write only. Stock goes from entry to entry and lets each one go, and the clone comes last. So the loop runs twice:
 *  pass 1: what stock copies with the entry unlocked (delayed copies, wired memory: that can wait for a pager) and what is shared.
 *          Nothing is kept, as in stock.
 *  pass 2: what is copied on write at once. Takes object locks only. An entry that can be written stays locked, from the lowest address
 *          up as in an atomic range lock, until the clone is made (um_hofk_unhold); a write to it waits. What pass 1 copied is as it was.
 * A write to the source of a delayed copy leaves the old page in the child's object: seen after the clone (um_hofk_calm). So is the first write to
 * a part of the shared region: it cuts an entry of the task's own out of the submap's, which nobody keeps locked. Whatever does not
 * fit makes this fork useless, and it is made the old way. Not in it: wired and never-copied memory, which stock copies page by page.
 */
static bool
um_hofk_slow(vm_map_entry_t e)            /* as vm_map_fork_compute_extended_inheritance */
{
	const vm_object_t o = e->is_sub_map ? VM_OBJECT_NULL : VME_OBJECT(e);
	return o != VM_OBJECT_NULL && (o->copy_strategy != MEMORY_OBJECT_COPY_SYMMETRIC || e->wired_count != 0 || o->true_share);
}
static __attribute__((noinline)) vm_map_entry_t
um_hofk_walk(vm_map_lock_ctx_t ctx, struct um_hofk *f)
{
	for (;;) {
		if (f->cur != VM_MAP_ENTRY_NULL) {
			if (ctx->vmlc_vme != f->cur || f->nh == f->room) {
				f->bad = true;          /* stock has let it go */
			} else {
				vm_map_found_entry_ex_pop_curr(ctx);
				f->t0 = f->nh == 0 ? mach_absolute_time() : f->t0;
				f->h[f->nh++] = f->cur;
			}
			f->cur = VM_MAP_ENTRY_NULL;
		}
		if (f->bad) {
			return VM_MAP_ENTRY_NULL;       /* the map is thrown away; stock unlocks what the context has */
		}
		const vm_map_entry_t e = vm_map_range_stream_next(ctx);
		if (e == VM_MAP_ENTRY_NULL) {
			if (f->pass != 0) {
				f->bad = f->bad || f->di != f->nd || f->pass == 1;       /* 1: other threads have unmapped everything */
				return VM_MAP_ENTRY_NULL;
			}
			/* again from the start, as in a new lock of the range: the context holds no entry now, and its next look is by address */
			ctx->vmlc_req_start = ctx->__original_req_start;
			ctx->__vmlc_streaming.last_processed_addr = ctx->__original_req_start;
			f->pass = 1;
			continue;
		}
		f->pass = f->pass != 0 ? 2 : 0;         /* the second pass has seen an entry */
		const bool none = e->inheritance == VM_INHERIT_NONE, share = e->inheritance == VM_INHERIT_SHARE;
		if (f->pass == 0) {
			if (none || um_hofk_skip(e, false) || (!share && !um_hofk_slow(e))) {
				continue;
			}
			if (f->nd == f->room) {
				f->bad = true;
				continue;
			}
			const vm_object_t o = e->is_sub_map ? VM_OBJECT_NULL : VME_OBJECT(e);
			f->d[f->nd++] = (struct um_hofk_d){ .start = e->vme_start, .end = e->vme_end, .off = e->is_sub_map ? 0 : VME_OFFSET(e), .object = o,
				.needs_copy = e->needs_copy, .share = share, .sub = e->is_sub_map,
				.pushed = !share && (e->protection & VM_PROT_WRITE) != 0 && !e->needs_copy && e->wired_count == 0 && o != VM_OBJECT_NULL &&
				    (o->copy_strategy == MEMORY_OBJECT_COPY_DELAY || o->copy_strategy == MEMORY_OBJECT_COPY_DELAY_FORK) };
			return e;
		}
		const struct um_hofk_d *const d = f->di < f->nd ? &f->d[f->di] : NULL;
		if (d != NULL && d->start < e->vme_end) {
			if (d->start != e->vme_start || d->end != e->vme_end || share != d->share || none ||
			    (!share && (e->is_sub_map || VME_OBJECT(e) != d->object || VME_OFFSET(e) != d->off || e->needs_copy != d->needs_copy))) {
				f->bad = true;
				continue;
			}
			f->di++;
			f->cur = !share && (e->protection & VM_PROT_WRITE) != 0 ? e : VM_MAP_ENTRY_NULL;
			continue;
		}
		if (um_hofk_skip(e, true) || none) {
			continue;
		}
		if (share || um_hofk_slow(e)) {
			f->bad = true;          /* it came, or changed, since pass 1 */
			continue;
		}
		f->cur = (e->protection & VM_PROT_WRITE) != 0 ? e : VM_MAP_ENTRY_NULL;
		return e;
	}
}
static __attribute__((always_inline)) inline vm_map_entry_t
um_hofk_next(vm_map_lock_ctx_t ctx, bool in_fork)
{
	struct um_hofk *const f = in_fork && __improbable(um_hosted_fork != 0) ? um_hofk_cur() : NULL;
	return __improbable(f != NULL) ? um_hofk_walk(ctx, f) : vm_map_range_stream_next(ctx);
}
static bool
um_hofk_unprepared(vm_map_entry_t e)      /* the preflight: pass 1 has no use for write protection */
{
	const struct um_hofk *const f = um_hofk_cur();
	return f != NULL && (f->pass == 0 || um_hofk_skip(e, false));
}
#define vm_map_range_stream_next(ctx) um_hofk_next(ctx, __builtin_strcmp(__func__, "um_real_vm_map_fork") == 0)
#undef VMRL_ERR_SETUP_SYMMETRIC_COW
#define VMRL_ERR_SETUP_SYMMETRIC_COW (__improbable(um_hosted_fork != 0) && um_hofk_unprepared(vme) ? VMRL_ERR_SKIP_PREPARE : err_vm_map_lock(3))
/* the early address space (vm_map_fork): not when the clone brings one. If the clone fails the map goes and stock runs again, with it */
#define um_pmap_prepare um_hofk_prepare
/* free advice: stock has checked that the pages may go (vm_map_msync, vm_map_reusable_pages; entry and object locked) */
#define vm_object_deactivate_pages(o, off, sz, kill, reusable, nowrite, pm, pva) do { \
	if ((kill) && __improbable((o)->um_native) && um_hosted_on) { \
		um_hosted_free(o, off, sz, (reusable) != 0); \
	} \
	if ((kill) && __improbable((o)->um_native) && um_shm_on) { \
		um_shm_free(o, off, sz); \
	} \
	if ((kill) && __improbable((o)->um_native) && um_hand_on) { \
		um_hand_free(o, off, sz);       /* handed-over pages back first, stock decides */ \
	} \
	vm_object_deactivate_pages(o, off, sz, kill, reusable, nowrite, pm, pva); \
} while (0)
/* a delayed copy sees later writes only when they fault: a file that Linux maps goes off first (all callers are in this file) */
#include "um_fs.h"
#define vm_object_copy_strategically(o, ...) \
	((void)(__improbable(um_fs_on) ? um_fs_object_off(o, UM_FW_COPY) : (void)0), vm_object_copy_strategically(o, __VA_ARGS__))
#include "src/osfmk/vm/vm_map.c"
#undef vm_object_copy_strategically
#undef um_pmap_prepare
#undef vm_object_deactivate_pages
#undef vm_map_range_stream_next
#undef pmap_remove
#undef pmap_protect_options
#undef vm_map_fork
#undef vm_map_exec
#undef vm_map_terminate
#undef vm_map_inherit
#undef vm_map_copyin
#undef vm_map_copyin_common
#undef vm_map_copyin_internal
#undef vm_map_remap
#undef vm_map_copy_extract
#undef vm_map_wire_external
#undef vm_map_wire_kernel
#undef vm_map_wire_and_extract
#undef vm_map_protect
#undef vm_map_purgable_control
#undef vm_map_behavior_set
#undef vm_map_copy_overwrite
#undef vm_map_relocate
#undef vm_map_reallocate
#undef vm_map_read_user
#undef vm_map_write_user
#undef vm_map_region
#undef vm_map_region_recurse_64
#undef vm_map_page_info
#undef vm_map_page_range_info_internal
#undef vm_map_enter_mem_object
#undef vm_map_enter
#include <um/hostops.h>
#include <um/hostops_b.h>
#include "um_private.h"

/*
 * In-process mode: every guest process has this kernel and the host program mapped at [UM_KWIN_BASE, UM_IP_END), so that
 * range is taken in every 64-bit user map: a permanent entry without access, from exec on (no user code runs before), and
 * copied by fork. As stock's reserved regions (ml_get_vm_reserved_regions), but not in map->size: RLIMIT_AS, RLIMIT_DATA
 * and the size that ps shows are those of the program. map->reserved_regions says that a map has it (x86_64 has no
 * reserved regions of its own).
 */

/* interlock held: every hole in the range becomes such an entry. Insert counts it in map->size, so the whole range is
   taken out of the size again */
static void
um_ip_fill(vm_map_t map)
{
	vm_map_offset_t a = UM_KWIN_BASE;

	while (a < UM_IP_END) {
		const vm_map_size_t n = vm_map_store_lookup_hole(map, a, UM_IP_END);
		if (n == 0) {
			const vm_map_entry_t o = vm_map_store_lookup_entry(map, a, false);
			if (o == VM_MAP_ENTRY_NULL || o->max_protection != VM_PROT_NONE) {
				panic("um_ip_fill: a new map has other memory in the kernel's range");
			}
			o->vme_permanent = true;        /* a crash copy may share the entry instead of copying it, without this bit */
			a = o->vme_end;
			continue;
		}
		vm_map_entry_t e = vm_map_entry_create_locked(map, a, a + n);

		e->use_pmap = true;
		e->vme_permanent = true;
		e->protection = VM_PROT_NONE;
		e->max_protection = VM_PROT_NONE;
		VME_ALIAS_SET(e, VM_MEMORY_GUARD);
		vm_map_store_insert(map, e);
		vm_entry_unlock_exclusive(map, e);
		a += n;
	}
	map->size -= UM_IP_END - UM_KWIN_BASE;
}

static kern_return_t
um_ip_reserve(vm_map_t map)
{
	kern_return_t kr = KERN_NO_SPACE;       /* a binary with a segment there */

	vm_map_ilk_lock(map);
	if (vm_map_store_lookup_hole(map, UM_KWIN_BASE, UM_IP_END) == UM_IP_END - UM_KWIN_BASE) {
		um_ip_fill(map);
		map->reserved_regions = TRUE;   /* fork copies this too */
		kr = KERN_SUCCESS;
	}
	vm_map_ilk_unlock(map);
	return kr;
}

/*
 * The new map of a fork, which nobody else sees yet. Stock copies the entry, but not when a shared mach_vm_remap out of
 * the range has given it an object: then it goes the slow way, which skips memory that can never be read.
 */
static void
um_ip_forked(vm_map_t map)
{
	if (map == VM_MAP_NULL) {
		return;
	}
	vm_map_ilk_lock(map);
	if (map->reserved_regions) {
		um_ip_fill(map);
	}
	vm_map_ilk_unlock(map);
}

/* before the entries of an ending map go, the range is counted again, once */
static void
um_ip_ending(vm_map_t map)
{
	vm_map_ilk_lock(map);
	if (map->reserved_regions) {
		map->size += UM_IP_END - UM_KWIN_BASE;
		map->reserved_regions = FALSE;
	}
	vm_map_ilk_unlock(map);
}

#define H_U(v) VM_SANITIZE_UNSAFE_UNWRAP(v)
#define H_PROTO(ret, name, ...) ret name(__VA_ARGS__); ret name(__VA_ARGS__)
/* um_hosted.h, the look before pages are moved. Nothing of it is kept. No VM locks held */
int
um_ho_look(vm_map_t map, uint64_t start, uint64_t end, uint32_t need)
{
	const vm_prot_t cur = need & VM_PROT_ALL, max = need >> 8 & VM_PROT_ALL;
	uint64_t va = start;
	bool ok = !vm_map_is_sealed(map);

	while (ok && va < end) {
		vm_map_ilk_lock_shared(map);
		for (int i = 0; ok && va < end && i < 256; i++) {
			const vm_map_entry_t e = vm_map_lookup(map, va);
			ok = e != VM_MAP_ENTRY_NULL && !e->is_sub_map &&
			    (((e->protection & cur) == cur && (e->max_protection & max) == max) || ((need & UM_HN_WIRED) && e->wired_count != 0));
			va = !ok ? va : (need & UM_HN_FIRST) ? end : e->vme_end;
		}
		vm_map_ilk_unlock_shared(map);
	}
	return ok ? 1 : va > start ? -1 : 0;
}

/* what stock asks: vm_map_copy_extract (vm_map_remap_extract) */
static uint32_t
h_extract(vm_map_kernel_flags_t f, bool copy, vm_prot_t cur, vm_prot_t max)
{
	return f.vmkf_remap_legacy_mode || f.vmkf_remap_prot_copy ? UM_HN(0, 0) : copy ? UM_HN(0, VM_PROT_READ) : UM_HN(cur, max) | UM_HN_SHARE;
}
/* vm_map_protect: a copy for writing needs no right to write; with set_max stock may add the right to execute itself */
static uint32_t
h_protect(vm_prot_t p, bool set_max)
{
	return (p & VM_PROT_COPY) ? UM_HN(0, 0) : UM_HN(0, set_max ? p & ~VM_PROT_EXECUTE : p);
}
#define H_READ UM_HN(VM_PROT_READ, VM_PROT_READ)

/*
 * The caller's own memory, and stock's own functions, asked with what vm_map_copyin_internal asks them, choose its kernel buffer: the bytes are
 * copied with copyinmap and nothing refers to the object afterwards. What they answer depends on constants of the map only.
 */
static bool
h_buffer(vm_map_t map, vm_map_address_ut addr, vm_map_size_ut size, int flags)
{
	vm_map_offset_t start, end, exact;
	vm_map_size_t len;

	if (__probable(!um_hosted_on) || (um_hosted_bytes & 1) == 0 || map == VM_MAP_NULL || map == kernel_map || map != current_map() ||
	    VM_SANITIZE_UNSAFE_IS_ZERO(size) || vm_map_copyin_sanitize(map, addr, size, &start, &end, &len, &exact) != KERN_SUCCESS) {
		return false;
	}
	const vm_map_copyin_strategy s = _vm_map_copyin_select_strategy(map, len, start, end, (flags & VM_MAP_COPYIN_USE_MAXPROT) != 0,
	    (flags & VM_MAP_COPYIN_PRESERVE_PURGEABLE) != 0, flags);
	if (s != VM_MAP_COPYIN_STRATEGY_KERNEL_BUFFER) {
		return false;
	}
	os_atomic_inc(&um_hosted_bytes_n[0], relaxed);
	return true;
}

/* run call with [a, a + n) of map converted first */
#define H_AROUND(map, a, n, why, need, call) \
	/* um_hand: no hand-over of map until the call has ended (gate), and the handed-over pages back first; if some are left, fail */ \
	const int h_g = __improbable(um_hand_on) ? um_hosted_gate(map) : 0; \
	if (h_g != 0 && !um_hand_back_map(map, trunc_page_64(a), round_page_64((uint64_t)(a) + (n)))) { \
		um_hosted_end(h_g, map); \
		return KERN_RESOURCE_SHORTAGE; \
	} \
	const int h_b = um_hosted_begin(map, trunc_page_64(a), round_page_64((uint64_t)(a) + (n)), why, need); \
	if (h_b < 0) { \
		if (h_g != 0) { \
			um_hosted_end(h_g, map); \
		} \
		return KERN_MEMORY_FAILURE; \
	} \
	const kern_return_t h_kr = (call); \
	um_hosted_end_kr(h_b, why, h_kr, map, trunc_page_64(a), round_page_64((uint64_t)(a) + (n))); \
	if (h_g != 0) { \
		um_hosted_end(h_g, map); \
	} \
	if (__improbable(um_shm_on) && h_kr == KERN_SUCCESS && ((why) == UM_HO_EXTRACT || (why) == UM_HO_REMAP)) { \
		um_ho_due_again(vm_map_pmap(map));      /* it may be shared from now on: um_shm_sweep */ \
	} \
	return h_kr
/* stock's own test, for um_hosted.c */
bool
um_hosted_nocow(int alias)
{
	return vm_memory_malloc_no_cow(alias);
}

/*
 * Can Linux copy the memory of this entry for us? It is private, with nothing special about it; its object is host-owned, plain or with the
 * marks of a malloc zone (a copy at fork is what those allow), all its data is at its place in the process, and refs references to it are all
 * there are. Any part of the object, and any rights but execute: the child gets the same entry. UM_HOFK_ODD_*, 0: yes
 */
static uint8_t
um_hofk_odd(vm_map_entry_t e, uint32_t refs)
{
	const vm_object_t o = VME_OBJECT(e);

	if (e->needs_copy || e->is_shared || e->wired_count != 0 || e->user_wired_count != 0 || (e->protection & VM_PROT_ALLEXEC) != 0 ||
	    (e->inheritance != VM_INHERIT_COPY && e->inheritance != VM_INHERIT_NONE) || e->behavior != VM_BEHAVIOR_DEFAULT || !e->use_pmap || e->no_cache ||
	    e->vme_permanent || e->superpage_size || e->used_for_jit || e->csm_associated || e->iokit_acct ||
	    e->vme_atomic || e->vme_resilient_codesign || e->vme_resilient_media || e->vme_xnu_user_debug ||
	    e->vme_no_copy_on_read || e->translated_allow_execute || e->zero_wired_pages) {
		return UM_HOFK_ODD_ENTRY;
	}
	if ((uint32_t)os_ref_get_count_raw(&o->ref_count) != refs || o->purgable != VM_PURGABLE_DENY || o->shadow != VM_OBJECT_NULL ||
	    o->vo_copy != VM_OBJECT_NULL || o->copy_strategy != (o->true_share ? MEMORY_OBJECT_COPY_DELAY_FORK : MEMORY_OBJECT_COPY_SYMMETRIC)) {
		return UM_HOFK_ODD_REFS;
	}
	return o->resident_page_count != 0 || o->pager_created || o->pager != MEMORY_OBJECT_NULL ? UM_HOFK_ODD_PAGES : UM_HOFK_ODD_NONE;
}

/* before the fork: a first look, so that what does not fit is converted. The one that counts is made with the entry locked (um_hofk_skip) */
uint32_t
um_hofk_entries(vm_map_t map, struct um_hofk_e *v, uint32_t max)
{
	uint32_t n = 0;

	vm_map_ilk_lock_shared(map);
	for (vm_map_entry_t e = vm_map_first_entry(map); e != vm_map_to_entry(map); e = e->vme_next) {
		if (e->is_sub_map || e->vme_kernel_object || VME_OBJECT(e) == VM_OBJECT_NULL || !VME_OBJECT(e)->um_native) {
			continue;
		}
		if (n < max) {
			const uint32_t refs = (uint32_t)os_ref_get_count_raw(&VME_OBJECT(e)->ref_count);
			v[n] = (struct um_hofk_e){ .start = e->vme_start, .end = e->vme_end, .off = VME_OFFSET(e), .object = VME_OBJECT(e), .refs = refs,
				.alias = (uint16_t)VME_ALIAS(e), .prot = (uint8_t)e->protection, .maxprot = (uint8_t)e->max_protection,
				.why = um_hofk_odd(e, refs), .copy = e->inheritance == VM_INHERIT_COPY };
		}
		n++;
	}
	vm_map_ilk_unlock_shared(map);
	return n;
}

/* does vm_map_fork leave this entry to the clone? Every host-owned one: what is not as listed spoils this fork, and it is made the old way. A record
   is on the list since before the gate went up, so an object that is not has memory of another kind (window, shared), which is stock's to copy.
   With the map interlock held at times: no mutex, no sleep */
static bool
um_hofk_skip(vm_map_entry_t e, bool locked)
{
	struct um_hofk *f;

	if (e->is_sub_map || e->vme_kernel_object || VME_OBJECT(e) == VM_OBJECT_NULL || !VME_OBJECT(e)->um_native || (f = um_hofk_cur()) == NULL) {
		return false;
	}
	uint32_t lo = 0, hi = f->no;
	while (lo < hi) {
		const uint32_t m = (lo + hi) / 2;
		if ((uintptr_t)f->o[m].object < (uintptr_t)VME_OBJECT(e)) {
			lo = m + 1;
		} else {
			hi = m;
		}
	}
	if (lo == f->no || f->o[lo].object != VME_OBJECT(e)) {
		return false;
	}
	if (!locked) {
		return true;
	}
	lo = 0;
	hi = f->ne;
	while (lo < hi) {
		const uint32_t m = (lo + hi) / 2;
		if (f->e[m].start < e->vme_start) {
			lo = m + 1;
		} else {
			hi = m;
		}
	}
	struct um_hofk_e *const w = lo < f->ne ? &f->e[lo] : NULL;
	if (w == NULL || w->seen || w->start != e->vme_start || w->end != e->vme_end || w->object != VME_OBJECT(e) || w->off != VME_OFFSET(e) ||
	    w->prot != e->protection || w->maxprot != e->max_protection || w->alias != VME_ALIAS(e) || w->copy != (e->inheritance == VM_INHERIT_COPY) ||
	    um_hofk_odd(e, w->refs) != UM_HOFK_ODD_NONE) {
		f->bad = true;
	} else {
		w->seen = true;
		f->seen++;
	}
	return true;
}

bool
um_hofk_calm(const struct um_hofk *f, vm_map_t child)
{
	bool ok = true;

	vm_map_ilk_lock_shared(f->map);
	for (uint32_t i = 0; i < f->nd && ok; i++) {
		if (f->d[i].sub) {
			const vm_map_entry_t e = vm_map_lookup(f->map, f->d[i].start);
			ok = e != VM_MAP_ENTRY_NULL && e->is_sub_map && e->vme_start == f->d[i].start && e->vme_end == f->d[i].end;
		}
	}
	vm_map_ilk_unlock_shared(f->map);
	vm_map_ilk_lock_shared(child);
	for (uint32_t i = 0; i < f->nd && ok; i++) {
		if (!f->d[i].pushed) {
			continue;
		}
		const vm_map_entry_t e = vm_map_lookup(child, f->d[i].start);
		const vm_object_t o = e != VM_MAP_ENTRY_NULL && !e->is_sub_map ? VME_OBJECT(e) : VM_OBJECT_NULL;
		ok = o != VM_OBJECT_NULL;
		if (ok && o != f->d[i].object) {
			vm_object_lock_shared(o);
			ok = o->resident_page_count == 0 && !o->pager_created;
			vm_object_unlock(o);
		}
	}
	vm_map_ilk_unlock_shared(child);
	return ok;
}

void
um_hofk_unhold(struct um_hofk *f)
{
	uint64_t ns = 0;

	if (f->nh == 0) {
		return;
	}
	for (uint32_t i = 0; i < f->nh; i++) {
		vm_entry_unlock_exclusive(f->map, f->h[i]);
	}
	absolutetime_to_nanoseconds(mach_absolute_time() - f->t0, &ns);
	um_hofk_held(ns, f->nh);
	f->nh = 0;
}

/* the reference to object goes to the entry, unless this fails */
kern_return_t
um_hofk_enter(vm_map_t map, const struct um_hofk_e *e, vm_object_t object)
{
	vm_map_offset_t a = e->start;

	return um_real_vm_map_enter(map, &a, e->end - e->start, 0, VM_MAP_KERNEL_FLAGS_FIXED(.vm_tag = e->alias),
	    object, object != VM_OBJECT_NULL ? e->off : 0, FALSE,
	           e->prot, e->maxprot, VM_INHERIT_COPY);
}

vm_map_t vm_map_fork(ledger_t ledger, vm_map_t old_map, int options);
vm_map_t
vm_map_fork(ledger_t ledger, vm_map_t old_map, int options)
{
	struct um_hofk *const f = __improbable(um_hosted_fork != 0) && options == 0 ? um_hofk_begin(old_map) : NULL;

	if (f != NULL) {
		/* from the second pass of the loop until the clone is made, the parent's writable entries stay locked by this thread */
		vm_map_t c = um_real_vm_map_fork(ledger, old_map, 0);
		if (um_ip_on != 0) {
			um_ip_forked(c);
		}
		if (c != VM_MAP_NULL && !um_hofk_finish(f, c)) {
			vm_map_deallocate(c);
			c = VM_MAP_NULL;
		}
		um_hofk_unhold(f);
		um_hofk_end(f);
		if (c != VM_MAP_NULL) {
			um_ho_due_again(vm_map_pmap(old_map));
			um_ho_due_again(vm_map_pmap(c));
			return c;
		}
	}
	const int b = um_hosted_begin(old_map, 0, ~0ull, UM_HO_FORK, 0);
	if (b < 0) {
		return VM_MAP_NULL;             /* a corpse of another task */
	}
	const int hg = __improbable(um_hand_on) ? um_hosted_gate(old_map) : 0;
	if (hg != 0 && !um_hand_back_map(old_map, 0, ~0ull)) {
		um_hosted_end(hg, old_map);
		um_hosted_end(b, old_map);
		return VM_MAP_NULL;             /* pages are left (no free page or room): the fork fails, as for a lack of memory */
	}
	vm_map_t m = um_real_vm_map_fork(ledger, old_map, options);

	if (__improbable(um_ip_on != 0)) {
		um_ip_forked(m);
	}
	if (hg != 0) {
		um_hosted_end(hg, old_map);
	}
	um_hosted_end(b, old_map);
	if (__improbable(um_hosted_on) && m != VM_MAP_NULL && !(options & VM_MAP_FORK_CORPSE_FOOTPRINT)) {
		um_ho_due_again(vm_map_pmap(old_map));  /* both sides go back to the host, unless they exec or end before */
		um_ho_due_again(vm_map_pmap(m));
	}
	return m;
}

kern_return_t vm_map_exec(vm_map_t new_map, task_t task, boolean_t is64bit, void *fsroot, cpu_type_t cpu,
    cpu_subtype_t cpu_subtype, boolean_t reslide, boolean_t is_driverkit, uint32_t rsr_version);
kern_return_t
vm_map_exec(vm_map_t new_map, task_t task, boolean_t is64bit, void *fsroot, cpu_type_t cpu, cpu_subtype_t cpu_subtype,
    boolean_t reslide, boolean_t is_driverkit, uint32_t rsr_version)
{
	kern_return_t kr = um_real_vm_map_exec(new_map, task, is64bit, fsroot, cpu, cpu_subtype, reslide, is_driverkit,
	    rsr_version);

	if (__improbable(um_ip_on != 0) && kr == KERN_SUCCESS && is64bit) {
		kr = um_ip_reserve(new_map);
	}
	return kr;
}

/* memory that is made to be shared (mmap, mach_vm_map) does not become host-owned: only plain private memory does */
H_PROTO(kern_return_t, vm_map_enter_mem_object, vm_map_t map, vm_map_offset_ut *address, vm_map_size_ut size, vm_map_offset_ut mask,
    vm_map_kernel_flags_t vmk_flags, ipc_port_t port, vm_object_offset_ut offset, boolean_t copy, vm_prot_ut cur, vm_prot_ut max,
    vm_inherit_ut inheritance, upl_page_list_ptr_t page_list, unsigned int page_list_count)
{
	const int g = __improbable(um_hosted_on) && !IP_VALID(port) && H_U(inheritance) == VM_INHERIT_SHARE && map != VM_MAP_NULL &&
	    map != kernel_map ? um_hosted_gate(map) : 0;
	const kern_return_t kr = um_real_vm_map_enter_mem_object(map, address, size, mask, vmk_flags, port, offset, copy, cur, max, inheritance,
	    page_list, page_list_count);

	um_hosted_end(g, map);
	/* shared memory without a name, and memory entries: usable from here on */
	if (__improbable(um_shm_on) && kr == KERN_SUCCESS && map == current_map() && (IP_VALID(port) ||
	    H_U(inheritance) == VM_INHERIT_SHARE)) {
		um_shm_open(map, H_U(*address), H_U(*address) + H_U(size));
	}
	return kr;
}

/* mach_vm_allocate: purgeable memory is the shared kind's too */
H_PROTO(kern_return_t, vm_map_enter, vm_map_t map, vm_map_offset_t *address, vm_map_size_t size, vm_map_offset_t mask,
    vm_map_kernel_flags_t vmk_flags,
    vm_object_t object, vm_object_offset_t offset, boolean_t needs_copy, vm_prot_t cur, vm_prot_t max,
        vm_inherit_t inheritance)
{
	const kern_return_t kr = um_real_vm_map_enter(map, address, size, mask, vmk_flags, object, offset, needs_copy,
	    cur, max, inheritance);

	if (__improbable(um_shm_on) && kr == KERN_SUCCESS && vmk_flags.vmf_purgeable && map == current_map()) {
		um_shm_open(map, *address, *address + size);
	}
	return kr;
}

kern_return_t vm_map_terminate(vm_map_t map);
kern_return_t
vm_map_terminate(vm_map_t map)
{
	if (__improbable(um_hosted_on) && um_ho_n != 0) {
		um_hosted_before_delete(vm_map_pmap(map), 0, true);        /* once for the whole map */
	}
	if (__improbable(um_ip_on != 0)) {
		um_ip_ending(map);
	}
	return um_real_vm_map_terminate(map);
}

kern_return_t vm_map_inherit(vm_map_t map, vm_map_offset_ut start, vm_map_offset_ut end, vm_inherit_ut inheritance);
kern_return_t
vm_map_inherit(vm_map_t map, vm_map_offset_ut start, vm_map_offset_ut end, vm_inherit_ut inheritance)
{
	if (__improbable(um_ip_on != 0) && map != VM_MAP_NULL && map->reserved_regions &&
	    VM_SANITIZE_UNSAFE_UNWRAP(start) < UM_IP_END && VM_SANITIZE_UNSAFE_UNWRAP(end) > UM_KWIN_BASE) {
		return KERN_PROTECTION_FAILURE;         /* without the range a child of fork could have memory there */
	}
	H_AROUND(map, H_U(start), H_U(end) - H_U(start), UM_HO_INHERIT, 0,
	    um_real_vm_map_inherit(map, start, end, inheritance));
}

H_PROTO(kern_return_t, vm_map_copyin, vm_map_t src_map, vm_map_address_ut src_addr, vm_map_size_ut len, boolean_t src_destroy,
    vm_map_copy_t *copy_result)
{
	if (h_buffer(src_map, src_addr, len, src_destroy ? VM_MAP_COPYIN_SRC_DESTROY : 0)) {
		return um_real_vm_map_copyin(src_map, src_addr, len, src_destroy, copy_result);
	}
	H_AROUND(src_map, H_U(src_addr), H_U(len), UM_HO_COPYIN, H_READ, um_real_vm_map_copyin(src_map, src_addr, len, src_destroy, copy_result));
}

H_PROTO(kern_return_t, vm_map_copyin_common, vm_map_t src_map, vm_map_address_ut src_addr, vm_map_size_ut len, boolean_t src_destroy,
    boolean_t src_volatile, vm_map_copy_t *copy_result, boolean_t use_maxprot)
{
	if (h_buffer(src_map, src_addr, len, (src_destroy ? VM_MAP_COPYIN_SRC_DESTROY : 0) | (use_maxprot ? VM_MAP_COPYIN_USE_MAXPROT : 0))) {
		return um_real_vm_map_copyin_common(src_map, src_addr, len, src_destroy, src_volatile, copy_result, use_maxprot);
	}
	H_AROUND(src_map, H_U(src_addr), H_U(len), UM_HO_COPYIN, UM_HN(use_maxprot ? 0 : VM_PROT_READ, VM_PROT_READ),
	    um_real_vm_map_copyin_common(src_map, src_addr, len, src_destroy, src_volatile, copy_result, use_maxprot));
}

H_PROTO(kern_return_t, vm_map_copyin_internal, vm_map_t src_map, vm_map_address_ut src_addr, vm_map_size_ut len, int flags,
    vm_map_copy_t *copy_result)
{
	if (h_buffer(src_map, src_addr, len, flags)) {
		return um_real_vm_map_copyin_internal(src_map, src_addr, len, flags, copy_result);
	}
	H_AROUND(src_map, H_U(src_addr), H_U(len), UM_HO_COPYIN, UM_HN((flags & VM_MAP_COPYIN_USE_MAXPROT) ? 0 : VM_PROT_READ, VM_PROT_READ),
	    um_real_vm_map_copyin_internal(src_map, src_addr, len, flags, copy_result));
}

/* a shared mapping by or for another task: a file that Linux maps goes off first */
static inline void
um_fs_far(vm_map_t dst, vm_map_t src, uint64_t start, uint64_t size)
{
	if (__improbable(um_fs_on) && (dst != current_map() || src != current_map())) {
		um_fs_range_off(src, start, start + size, UM_FW_REMAP);
	}
}

H_PROTO(kern_return_t, vm_map_remap, vm_map_t target_map, vm_map_address_ut *address, vm_map_size_ut size, vm_map_offset_ut mask,
    vm_map_kernel_flags_t vmk_flags, vm_map_t src_map, vm_map_offset_ut memory_address, boolean_t copy, vm_prot_ut *cur, vm_prot_ut *max,
    vm_inherit_ut inheritance)
{
	um_fs_far(target_map, src_map, H_U(memory_address), H_U(size));
	H_AROUND(src_map, H_U(memory_address), H_U(size), UM_HO_REMAP, h_extract(vmk_flags, copy, H_U(*cur), H_U(*max)),
	    um_real_vm_map_remap(target_map, address, size, mask, vmk_flags, src_map, memory_address, copy, cur, max, inheritance));
}

H_PROTO(kern_return_t, vm_map_copy_extract, vm_map_t src_map, vm_map_address_t src_addr, vm_map_size_t len, boolean_t do_copy,
    vm_map_copy_t *copy_result, vm_prot_t *cur, vm_prot_t *max, vm_inherit_t inheritance, vm_map_kernel_flags_t vmk_flags)
{
	um_fs_far(src_map, src_map, src_addr, len);
	H_AROUND(src_map, src_addr, len, UM_HO_EXTRACT, h_extract(vmk_flags, do_copy, *cur, *max),
	    um_real_vm_map_copy_extract(src_map, src_addr, len, do_copy, copy_result, cur, max, inheritance, vmk_flags));
}

H_PROTO(kern_return_t, vm_map_wire_external, vm_map_t map, vm_map_offset_ut start, vm_map_offset_ut end, vm_prot_ut prot, boolean_t user_wire)
{
	H_AROUND(map, H_U(start), H_U(end) - H_U(start), UM_HO_WIRE, UM_HN(H_U(prot), 0) | UM_HN_WIRED,
	    um_real_vm_map_wire_external(map, start, end, prot, user_wire));
}

H_PROTO(kern_return_t, vm_map_wire_kernel, vm_map_t map, vm_map_offset_ut start, vm_map_offset_ut end, vm_prot_ut prot, vm_tag_t tag,
    boolean_t user_wire)
{
	H_AROUND(map, H_U(start), H_U(end) - H_U(start), UM_HO_WIRE, UM_HN(H_U(prot), 0) | UM_HN_WIRED,
	    um_real_vm_map_wire_kernel(map, start, end, prot, tag, user_wire));
}

H_PROTO(kern_return_t, vm_map_wire_and_extract, vm_map_t map, vm_map_offset_ut start, vm_prot_ut prot, boolean_t user_wire,
    ppnum_t *physpage_p)
{
	H_AROUND(map, H_U(start), PAGE_SIZE, UM_HO_WIRE, UM_HN(H_U(prot), 0) | UM_HN_WIRED,
	    um_real_vm_map_wire_and_extract(map, start, prot, user_wire, physpage_p));
}

/* less access stays with the host (mprotect); a new right to execute, or a copy, takes the stock way on stock pages */
H_PROTO(kern_return_t, vm_map_protect, vm_map_t map, vm_map_offset_ut start, vm_map_offset_ut end, boolean_t set_max, vm_prot_ut prot)
{
	if (!(H_U(prot) & ~(VM_PROT_READ | VM_PROT_WRITE))) {
		return um_real_vm_map_protect(map, start, end, set_max, prot);
	}
	if (__improbable(um_fs_on) && (H_U(prot) & VM_PROT_EXECUTE)) {
		um_fs_range_off(map, H_U(start), H_U(end), UM_FW_EXEC);
	}
	H_AROUND(map, H_U(start), H_U(end) - H_U(start), UM_HO_PROTECT, h_protect(H_U(prot), set_max),
	    um_real_vm_map_protect(map, start, end, set_max, prot));
}

H_PROTO(kern_return_t, vm_map_purgable_control, vm_map_t map, vm_map_offset_ut address, vm_purgable_t control, int *state)
{
	if (um_hosted_on && (um_hosted_bytes & 1) != 0) {
		/* a host-owned object is never purgeable (no grant for one, and none becomes it later): stock looks at that and says no */
		os_atomic_inc(&um_hosted_bytes_n[2], relaxed);
		return um_real_vm_map_purgable_control(map, address, control, state);
	}
	H_AROUND(map, H_U(address), PAGE_SIZE, UM_HO_PURGE, 0, um_real_vm_map_purgable_control(map, address, control, state));
}

H_PROTO(kern_return_t, vm_map_behavior_set, vm_map_t map, vm_map_offset_t start, vm_map_offset_t end, vm_behavior_t behavior)
{
	if (behavior <= VM_BEHAVIOR_WILLNEED && behavior != VM_BEHAVIOR_WILLNEED) {
		return um_real_vm_map_behavior_set(map, start, end, behavior);       /* access pattern hints */
	}
	/* none of these gives the object pages; MADV_ZERO lets go of the entry before it zeroes, MADV_WILLNEED makes pages: both convert */
	if ((behavior == VM_BEHAVIOR_FREE || behavior == VM_BEHAVIOR_REUSABLE || behavior == VM_BEHAVIOR_REUSE ||
	    behavior == VM_BEHAVIOR_CAN_REUSE || behavior == VM_BEHAVIOR_DONTNEED) && um_hosted_advice_ok(map)) {
		return um_real_vm_map_behavior_set(map, start, end, behavior);
	}
	H_AROUND(map, start, end - start, UM_HO_ADVICE, 0, um_real_vm_map_behavior_set(map, start, end, behavior));
}

H_PROTO(kern_return_t, vm_map_copy_overwrite, vm_map_t dst_map, vm_map_offset_ut dst_addr, vm_map_copy_t copy, vm_map_size_ut size,
#if HAS_MTE
    boolean_t sec_override,
#endif
    boolean_t interruptible)
{
	/* bytes in a kernel buffer are copied out (vm_map_copy_overwrite_impl); to the caller's own memory that is a plain copyout */
	if (um_hosted_on && (um_hosted_bytes & 1) != 0 && copy != VM_MAP_COPY_NULL && copy->type == VM_MAP_COPY_KERNEL_BUFFER &&
	    dst_map != kernel_map && dst_map == current_map()) {
		os_atomic_inc(&um_hosted_bytes_n[1], relaxed);
		return um_real_vm_map_copy_overwrite(dst_map, dst_addr, copy, size,
#if HAS_MTE
		           sec_override,
#endif
		           interruptible);
	}
	H_AROUND(dst_map, H_U(dst_addr), H_U(size), UM_HO_OVERWRITE, UM_HN(VM_PROT_WRITE, 0) | UM_HN_PART, um_real_vm_map_copy_overwrite(dst_map, dst_addr, copy, size,
#if HAS_MTE
	    sec_override,
#endif
	    interruptible));
}

H_PROTO(kern_return_t, vm_map_relocate, vm_map_t map, vm_map_address_t src, vm_map_size_t src_size, vm_map_address_t *dst, vm_map_size_t dst_size,
    vm_map_offset_t mask, int options, vm_map_kernel_flags_t vmk_flags)
{
	H_AROUND(map, src, src_size, UM_HO_MOVE, 0, um_real_vm_map_relocate(map, src, src_size, dst, dst_size, mask, options, vmk_flags));
}

H_PROTO(kern_return_t, vm_map_reallocate, vm_map_t map, vm_map_address_ut src, vm_map_size_ut src_size, vm_map_address_ut *dst,
    vm_map_size_ut dst_size, vm_map_offset_ut mask, int options, int flags)
{
	H_AROUND(map, H_U(src), H_U(src_size), UM_HO_MOVE, 0, um_real_vm_map_reallocate(map, src, src_size, dst, dst_size, mask, options, flags));
}

/* another task's memory: these switch the current map, not the task; refused when it is host-owned */
H_PROTO(kern_return_t, vm_map_read_user, vm_map_t map, vm_map_address_ut src, void *dst, vm_size_ut size)
{
	if (map == current_map()) {
		return um_real_vm_map_read_user(map, src, dst, size);
	}
	H_AROUND(map, H_U(src), H_U(size), UM_HO_COPYIN, UM_HN(VM_PROT_READ, 0), um_real_vm_map_read_user(map, src, dst, size));
}

H_PROTO(kern_return_t, vm_map_write_user, vm_map_t map, void *src, vm_map_address_ut dst, vm_size_ut size)
{
	if (map == current_map()) {
		return um_real_vm_map_write_user(map, src, dst, size);
	}
	H_AROUND(map, H_U(dst), H_U(size), UM_HO_COPYIN, UM_HN(VM_PROT_WRITE, 0) | UM_HN_PART, um_real_vm_map_write_user(map, src, dst, size));
}

/*
 * Map what is resident of want at [va, end), for reading; want's page for va is at off. No VM locks held, the caller has a reference
 * to want. The entry is looked up and stays locked: only pages of want itself are taken, seen through the objects on top of it, and
 * only plain ones: anonymous memory, nothing a signature check could ask about. Everything else is left for the program's own touch.
 * *next: go on there (behind the entry, or the page the lookup failed at).
 */
uint64_t um_ho_nocover[2];
uint32_t
um_hosted_enter(vm_map_t map, uint64_t va, uint64_t end, vm_object_t want, uint64_t off, uint64_t *next)
{
	struct vm_object_fault_info fi = { .interruptible = THREAD_UNINT };
	vm_map_t m2 = map, real = VM_MAP_NULL;
	vm_object_t object = VM_OBJECT_NULL;
	vm_map_entry_t entry = VM_MAP_ENTRY_NULL;
	vm_object_offset_t offset = 0;
	vm_prot_t prot = VM_PROT_NONE;
	boolean_t wired = FALSE;
	uint8_t lt = OBJECT_LOCK_SHARED;
	uint32_t n = 0;

	*next = va + PAGE_SIZE;
	VM_MAP_LOCK_CTX_DECLARE(ctx);
	vm_map_lock_ctx_init(ctx);
	if (vm_map_lookup_object_and_lock_entry(&m2, va, VM_PROT_READ, &object, &entry, &offset, &prot, &wired, &fi, &real, ctx, NULL,
	    false) != KERN_SUCCESS) {
		return 0;
	}
	const pmap_t pmap = real->pmap;
	end = MIN(end, va + (fi.hi_offset - offset));
	*next = MAX(end, va + PAGE_SIZE);
	if (m2 != map || real != map || wired || object == VM_OBJECT_NULL || !(prot & VM_PROT_READ) || (prot & VM_PROT_ALLEXEC) ||
	    (offset & PAGE_MASK) != 0) {
		goto out;
	}
	for (; va < end && lt == OBJECT_LOCK_SHARED; va += PAGE_SIZE, off += PAGE_SIZE, offset += PAGE_SIZE) {
		vm_object_t cur = object;
		vm_object_offset_t co = offset;
		vm_page_t m = VM_PAGE_NULL;
		bool retry = false, sleep = false;
		int tof = DBG_CACHE_HIT_FAULT;

		uint64_t hva, hpa, hlen;

		/* the top object stays locked to the end, as in vm_fault: a write of another thread opens its page at the host under that lock */
		vm_object_lock_shared(object);
		const bool host = um_pmap_hosted_next(pmap, va, va + PAGE_SIZE, 0, UINT64_MAX, &hva, &hpa, &hlen);
		if (host || pmap_find_phys(pmap, va) != 0) {
			os_atomic_add(&um_ho_nocover[0], host, relaxed);
			vm_object_unlock(object);
			continue;
		}
		while (cur != want && vm_page_lookup(cur, co) == VM_PAGE_NULL && cur->internal && !cur->pager_created && !cur->shadow_severed &&
		    cur->shadow != VM_OBJECT_NULL) {
			const vm_object_t s = cur->shadow;
			if (cur->um_native && !(__improbable(um_hand_on) && um_hand_below(cur, co))) {
				os_atomic_inc(&um_ho_nocover[1], relaxed);
				break;          /* cur is not want: left for the program's own touch */
			}
			co += cur->vo_shadow_offset;
			vm_object_lock_shared(s);
			if (cur != object) {
				vm_object_unlock(cur);
			}
			cur = s;
		}
		if (cur == want && co == off && cur->internal && !cur->code_signed && !cur->blocked_access && !cur->phys_contiguous &&
		    !VM_OBJECT_PURGEABLE_FAULT_ERROR(cur)) {
			m = vm_page_lookup(cur, co);
		}
		if (m != VM_PAGE_NULL && !m->vmp_busy && !m->vmp_laundry && !m->vmp_unusual && !vm_page_is_guard(m) && m->vmp_cs_validated == 0 &&
		    m->vmp_cs_tainted == 0 && m->vmp_cs_nx == 0 &&
		    vm_fault_enter(m, pmap, va, PAGE_SIZE, 0, prot & ~VM_PROT_WRITE, VM_PROT_READ, FALSE, VM_KERN_MEMORY_NONE, &fi, &retry, &tof,
		    &lt, &sleep) == KERN_SUCCESS && !retry && !sleep) {
			n++;
		}
		vm_object_unlock(cur);
		if (cur != object) {
			vm_object_unlock(object);
		}
		if (retry || sleep) {
			va += PAGE_SIZE;
			break;
		}
	}
	*next = va;
out:
	vm_map_range_sh_unlock(ctx, NULL);
	return n;
}

/* bit i: the page at va + i pages is in the VM object there (n <= 64; no VM locks held). The query fault-around uses */
uint32_t
um_hosted_resident(vm_map_t map, uint64_t va, uint32_t n, uint64_t *bits)
{
	vm_page_info_basic_data_t info[64];
	mach_msg_type_number_t count = VM_PAGE_INFO_BASIC_COUNT;
	uint32_t k = 0;

	*bits = 0;
	if (n > 64 || um_real_vm_map_page_range_info_internal(map, va, va + ((uint64_t)n << PAGE_SHIFT), PAGE_SHIFT, VM_PAGE_INFO_UM_RESIDENT,
	    (vm_page_info_t)info, &count) != KERN_SUCCESS) {
		return 0;
	}
	for (uint32_t i = 0; i < n; i++) {
		if (info[i].disposition & VM_PAGE_QUERY_PAGE_PRESENT) {
			*bits |= 1ull << i;
			k++;
		}
	}
	return k;
}

/*
 * Page queries (mincore, mach_vm_region*, mach_vm_page_query, mach_vm_page_range_query). Stock looks for pages in the VM objects, where
 * host-owned memory has none. So stock answers first, with all its checks, and gives its locks up; then what the host holds is added. No lock is
 * held here. A range that changes in between can give an old answer for a page, as it can in stock once the lock is gone.
 */
static uint32_t
um_ho_add(uint32_t stock, uint64_t held, uint64_t size)
{
	return (uint32_t)MIN(stock + atop_64(held), MAX(stock, atop_64(size)));
}

kern_return_t vm_map_region(vm_map_t map, vm_map_offset_ut *address_u, vm_map_size_ut *size_u, vm_region_flavor_t flavor, vm_region_info_t info,
    mach_msg_type_number_t *count, mach_port_t *object_name);
kern_return_t
vm_map_region(vm_map_t map, vm_map_offset_ut *address_u, vm_map_size_ut *size_u, vm_region_flavor_t flavor, vm_region_info_t info,
    mach_msg_type_number_t *count, mach_port_t *object_name)
{
	const kern_return_t kr = um_real_vm_map_region(map, address_u, size_u, flavor, info, count, object_name);

	if (kr != KERN_SUCCESS || (flavor != VM_REGION_EXTENDED_INFO && flavor != VM_REGION_EXTENDED_INFO__legacy && flavor != VM_REGION_TOP_INFO)) {
		return kr;
	}
	const uint64_t va = VM_SANITIZE_UNSAFE_UNWRAP(*address_u), size = VM_SANITIZE_UNSAFE_UNWRAP(*size_u);
	const uint64_t held = um_hosted_held(map, va, va + size, NULL);
	if (held != 0 && flavor == VM_REGION_TOP_INFO) {
		const vm_region_top_info_t top = (vm_region_top_info_t)info;
		uint32_t *const n = top->share_mode == SM_PRIVATE ? &top->private_pages_resident : &top->shared_pages_resident;
		*n = um_ho_add(*n, held, size);
	} else if (held != 0) {
		const vm_region_extended_info_t e = (vm_region_extended_info_t)info;
		e->pages_resident = um_ho_add(e->pages_resident, held, size);
		e->pages_dirtied = um_ho_add(e->pages_dirtied, held, size);
	}
	return kr;
}

kern_return_t vm_map_region_recurse_64(vm_map_t map, vm_map_offset_ut *address_u, vm_map_size_ut *size_u, natural_t *nesting_depth,
    vm_region_submap_info_64_t info, mach_msg_type_number_t *count);
kern_return_t
vm_map_region_recurse_64(vm_map_t map, vm_map_offset_ut *address_u, vm_map_size_ut *size_u, natural_t *nesting_depth,
    vm_region_submap_info_64_t info, mach_msg_type_number_t *count)
{
	const bool pages = *count >= VM_REGION_SUBMAP_INFO_V0_COUNT_64;
	const kern_return_t kr = um_real_vm_map_region_recurse_64(map, address_u, size_u, nesting_depth, info, count);

	if (kr == KERN_SUCCESS && pages && !info->is_submap) {
		const uint64_t va = VM_SANITIZE_UNSAFE_UNWRAP(*address_u), size = VM_SANITIZE_UNSAFE_UNWRAP(*size_u);
		const uint64_t held = um_hosted_held(map, va, va + size, NULL);
		info->pages_resident = um_ho_add(info->pages_resident, held, size);
		info->pages_dirtied = um_ho_add(info->pages_dirtied, held, size);
	}
	return kr;
}

/* the n pages at va: mark those the host holds. By pieces of 16 MiB, one host call each when the ranges are not in more than 32 parts */
static void
um_ho_mark(vm_map_t map, uint64_t va, uint64_t n, vm_page_info_basic_data_t *info)
{
	uint64_t bits[64];

	for (uint64_t o = 0; o < n; o += 4096) {
		const uint64_t k = MIN(n - o, 4096);
		bzero(bits, sizeof(bits));
		if (um_hosted_held(map, va + ptoa_64(o), va + ptoa_64(o + k), bits) == 0) {
			continue;
		}
		for (uint64_t i = 0; i < k; i++) {
			if ((bits[i / 64] >> (i % 64) & 1) && !(info[o + i].disposition & VM_PAGE_QUERY_PAGE_PRESENT)) {
				info[o + i].disposition |= VM_PAGE_QUERY_PAGE_PRESENT | VM_PAGE_QUERY_PAGE_REF | VM_PAGE_QUERY_PAGE_DIRTY;
			}
		}
	}
}

kern_return_t vm_map_page_range_info_internal(vm_map_t map, vm_map_offset_ut start_u, vm_map_offset_ut end_u, int shift, vm_page_info_flavor_t flavor,
    vm_page_info_t info, mach_msg_type_number_t *count);
kern_return_t
vm_map_page_range_info_internal(vm_map_t map, vm_map_offset_ut start_u, vm_map_offset_ut end_u, int shift, vm_page_info_flavor_t flavor,
    vm_page_info_t info, mach_msg_type_number_t *count)
{
	const kern_return_t kr = um_real_vm_map_page_range_info_internal(map, start_u, end_u, shift, flavor, info, count);

	/* not for fault-around (UM_RESIDENT): it asks what the objects hold */
	if (kr == KERN_SUCCESS && flavor == VM_PAGE_INFO_BASIC && (shift == -1 || shift == PAGE_SHIFT)) {
		const uint64_t va = trunc_page_64(VM_SANITIZE_UNSAFE_UNWRAP(start_u)), end = round_page_64(VM_SANITIZE_UNSAFE_UNWRAP(end_u));
		um_ho_mark(map, va, atop_64(end - va), (vm_page_info_basic_data_t *)(void *)info);
	}
	return kr;
}

kern_return_t vm_map_page_info(vm_map_t map, vm_map_offset_ut offset_u, vm_page_info_flavor_t flavor, vm_page_info_t info, mach_msg_type_number_t *count);
kern_return_t
vm_map_page_info(vm_map_t map, vm_map_offset_ut offset_u, vm_page_info_flavor_t flavor, vm_page_info_t info, mach_msg_type_number_t *count)
{
	const kern_return_t kr = um_real_vm_map_page_info(map, offset_u, flavor, info, count);

	if (kr == KERN_SUCCESS && flavor == VM_PAGE_INFO_BASIC) {
		const uint64_t va = trunc_page_64(VM_SANITIZE_UNSAFE_UNWRAP(offset_u));
		um_ho_mark(map, va, 1, (vm_page_info_basic_data_t *)(void *)info);
	}
	return kr;
}


#include "um_ho_adopt_map.h"
