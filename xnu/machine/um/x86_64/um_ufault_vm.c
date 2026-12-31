/*
 * xnu-um: um_ufault_log's VM description of a faulting user address (25 Dec, Safari cold-launch SIGSEGV hunt;
 * coordinator: which mapping is behind the fault address and rip: file or anonymous, DAX or RAM, slid shared-cache
 * page, shared / named-entry memory, a page whose protection went writable -> executable). Called from
 * um_w_trap.c's um_ufault_report (only with boot-arg um_ufault_log=N, for the first N user traps that become
 * exceptions), in the faulting thread's context. Read-only. Per address it prints:
 *   - the map entry (shared lock on that one entry, descending into submaps such as the shared region): range,
 *     cur / max protection, offset, flags;
 *   - each object of its shadow chain: internal / external, pager name, offset, copy strategy, refs, and the page
 *     at that offset if resident (physical page, DAX window or RAM, dirty / wpmapped / xpmapped / pmapped);
 *   - the pmap translation of the address (physical page, DAX or RAM) as the thread would use it;
 *   - the file path and file offset of a vnode- or DAX-pager-backed bottom object;
 *   - the first 32 bytes at the address as the thread sees them (copyin).
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#include <mach/mach_types.h>
#include <mach/memory_object_types.h>
#include <kern/kern_types.h>
#include <kern/kalloc.h>
#include <kern/misc_protos.h>
#include <kern/thread.h>
#include <kern/task.h>
#include <vm/memory_object_internal.h>
#include <vm/vm_map_xnu.h>
#include <vm/vm_map_internal.h>
#include <vm/vm_map_lock_internal.h>
#include <vm/vm_page_internal.h>
#include <vm/vm_object_internal.h>
#include <vm/vm_compressor_pager_internal.h>
#include <vm/vm_protos.h>
#include <vm/pmap.h>

struct vnode;
extern struct vnode *vnode_pager_lookup_vnode(memory_object_t);
extern int um_dax_pager_vnode_get(memory_object_t mo, struct vnode **vpp);            /* um_dax.c */
extern bool um_pa_is_dax(uint64_t pa);                                                 /* um_dax.c */
extern bool um_pmap_discarded(ppnum_t pn);                                             /* um_pmap.c */
extern uint32_t vnode_vid(struct vnode *vp);
extern int vnode_getwithvid(struct vnode *vp, uint32_t vid);
extern int vnode_put(struct vnode *vp);
extern int vn_getpath(struct vnode *vp, char *pathbuf, int *len);

void um_ufault_vmdesc(const char *what, uint64_t va);
void um_ufault_vmstate(thread_t th);

/*
 * Was the faulting task already exiting? (coordinator 25 Dec: shutdown ufaults are "teardown noise" only if the task
 * was terminating.) task_terminate_internal marks each thread for termination (asynchronously) and then runs
 * vm_map_terminate, so a thread still in user mode can fault on an emptied map: then task active 0 and map terminated
 * 1. A fault with task active 1 and map terminated 0 is a live task. Unlocked reads of flags, diagnostics only.
 */
void
um_ufault_vmstate(thread_t th)
{
	task_t t = get_threadtask(th);
	vm_map_t m = (t != TASK_NULL) ? t->map : VM_MAP_NULL;

	printf("xnu-um ufault:   state task active %d halting %d map terminated %d%s thread state 0x%x%s%s\n",
	    t != TASK_NULL ? (int)t->active : -1, t != TASK_NULL ? (int)t->halting : -1,
	    m != VM_MAP_NULL ? (int)m->terminated : -1, (m != current_map()) ? " (current_map differs)" : "",
	    (unsigned)th->state, (th->state & TH_TERMINATE) ? " terminate" : "",
	    (th->sched_flags & TH_SFLAG_ABORT) ? " abort" : "");
}

#define UM_UFV_DEPTH 8

static void
um_ufault_vm_file(const char *what, memory_object_t mo, struct vnode *vp, uint32_t vid, uint64_t foff)
{
	char *path = NULL;
	int len = 0, err = -1;

	if (vp == NULL && mo != MEMORY_OBJECT_NULL) {
		if (um_dax_pager_vnode_get(mo, &vp) != 0) {         /* takes an iocount; not a DAX pager: ENOENT */
			printf("xnu-um ufault:   %s file: pager has no vnode (offset 0x%llx)\n", what, (unsigned long long)foff);
			return;
		}
	} else if (vp != NULL && vnode_getwithvid(vp, vid) != 0) {
		printf("xnu-um ufault:   %s file: vnode gone\n", what);
		return;
	}
	if (vp == NULL) {
		return;
	}
	path = kalloc_data(1024, Z_WAITOK);
	if (path != NULL) {
		len = 1024;
		err = vn_getpath(vp, path, &len);
	}
	printf("xnu-um ufault:   %s file %s offset 0x%llx\n", what, (path != NULL && err == 0) ? path : "?",
	    (unsigned long long)foff);
	if (path != NULL) {
		kfree_data(path, 1024);
	}
	vnode_put(vp);
}

static void
um_ufault_vm_remember(vm_object_t o, vm_object_offset_t off, memory_object_t *fmo, struct vnode **fvp, uint32_t *fvid,
    uint64_t *foff)
{
	if (*fvp != NULL || *fmo != MEMORY_OBJECT_NULL || o->internal || o->pager == MEMORY_OBJECT_NULL) {
		return;
	}
	*fvp = vnode_pager_lookup_vnode(o->pager);
	if (*fvp != NULL) {
		*fvid = vnode_vid(*fvp);
	} else {
		*fmo = o->pager;
		memory_object_reference(*fmo);
	}
	*foff = off + o->paging_offset;
}

void
um_ufault_vmdesc(const char *what, uint64_t va)
{
	VM_MAP_FIND_LOCK_CTX_DECLARE(ctx);
	vm_map_t map = current_map(), lmap;
	vm_map_entry_t e;
	vm_object_t o, next;
	vm_object_offset_t off;
	vm_map_offset_t inmap;
	memory_object_t fmo = MEMORY_OBJECT_NULL;
	struct vnode *fvp = NULL;
	uint32_t fvid = 0;
	uint64_t foff = 0, pa;
	uint8_t b[32];
	int depth = 0;
	kern_return_t kr;

	if (va == 0 || map == VM_MAP_NULL) {
		return;
	}
	pa = ptoa_64(pmap_find_phys(vm_map_pmap(map), (addr64_t)va));
	printf("xnu-um ufault:   %s 0x%llx: pmap pa 0x%llx%s\n", what, (unsigned long long)va, (unsigned long long)pa,
	    pa == 0 ? " (none)" : (um_pa_is_dax(pa) ? " dax" : " ram"));
	if (map->terminated) {                  /* being torn down (task exit): no entry walk */
		printf("xnu-um ufault:   %s 0x%llx: map terminated\n", what, (unsigned long long)va);
		goto bytes;
	}
	vm_map_reference(map);
	lmap = map;
	kr = vm_map_find_entry_sh_locked(ctx, &lmap, (vm_map_address_t)va,
	    VMRL_FIND_SH_NO_MIN_MAX_CHECK | VMRL_FIND_SH_DESCEND_INTO_CONSTANT);
	if (kr != KERN_SUCCESS) {
		printf("xnu-um ufault:   %s 0x%llx: no map entry (kr %d)\n", what, (unsigned long long)va, kr);
		vm_map_deallocate(map);
		goto bytes;
	}
	e = vm_map_found_entry_get_entry(ctx);
	inmap = (vm_map_offset_t)va;
	if (vm_map_lock_ctx_is_descended(ctx) && ctx->vmlc_req_start >= e->vme_start && ctx->vmlc_req_start < e->vme_end) {
		inmap = ctx->vmlc_req_start;
	}
	printf("xnu-um ufault:   %s 0x%llx: %sentry [0x%llx, 0x%llx) at 0x%llx prot %d/%d off 0x%llx%s%s%s%s%s%s inh %d\n",
	    what, (unsigned long long)va, vm_map_lock_ctx_is_descended(ctx) ? "submap " : "",
	    (unsigned long long)e->vme_start, (unsigned long long)e->vme_end, (unsigned long long)inmap, e->protection,
	    e->max_protection, (unsigned long long)VME_OFFSET(e), e->is_sub_map ? " submap" : "",
	    e->needs_copy ? " needs_copy" : "", e->is_shared ? " shared" : "", e->used_for_jit ? " jit" : "",
	    e->wired_count ? " wired" : "", e->iokit_acct ? " iokit" : "", e->inheritance);
	if (e->is_sub_map || inmap < e->vme_start || inmap >= e->vme_end) {
		vm_map_found_entry_sh_unlock(ctx, &lmap);
		vm_map_deallocate(map);
		goto bytes;
	}
	o = VME_OBJECT(e);
	off = inmap - e->vme_start + VME_OFFSET(e);
	if (o != VM_OBJECT_NULL) {
		vm_object_lock_shared(o);
	}
	while (o != VM_OBJECT_NULL && depth < UM_UFV_DEPTH) {
		vm_page_t m = vm_page_lookup(o, vm_object_trunc_page(off));
		const char *pn = "-";
		char pb[112] = "absent";

		if (o->pager != MEMORY_OBJECT_NULL && o->pager->mo_pager_ops != NULL &&
		    o->pager->mo_pager_ops->memory_object_pager_name != NULL) {
			pn = o->pager->mo_pager_ops->memory_object_pager_name;
		}
		if (m != VM_PAGE_NULL) {
			uint64_t mpa = ptoa_64(VM_PAGE_GET_PHYS_PAGE(m));
			bool dax = um_pa_is_dax(mpa);

			/*
			 * fr: UMPV_DISCARDED (P-S5 free-page reporting) is set when the page's host copy was punched while it
			 * sat on the free queue and is cleared only when the page is freed again, so on an in-use page it
			 * means "punched before its current use" (normal: it was zero-filled or overwritten after the grab)
			 * or "punched while in use" (a bug); the 32 bytes tell zeroes apart. mismatch: the thread's pmap
			 * translation is not this page (stale mapping).
			 */
			snprintf(pb, sizeof(pb), "resident pa 0x%llx%s%s%s%s%s%s%s%s", (unsigned long long)mpa,
			    dax ? " dax" : " ram", m->vmp_dirty ? " dirty" : "",
			    m->vmp_wpmapped ? " wpmapped" : "", m->vmp_xpmapped ? " xpmapped" : "",
			    m->vmp_pmapped ? " pmapped" : "", m->vmp_busy ? " busy" : "",
			    (!dax && um_pmap_discarded(VM_PAGE_GET_PHYS_PAGE(m))) ? " fr-discarded" : "",
			    (pa != 0 && trunc_page_64(pa) != mpa) ? " pmap-mismatch" : "");
		}
		const char *cs = "";
		if (o->internal && o->pager != MEMORY_OBJECT_NULL) {    /* compressor pager: has this offset a compressed copy? */
			vm_external_state_t st = vm_compressor_pager_state_get(o->pager, vm_object_trunc_page(off) + o->paging_offset);
			cs = st == VM_EXTERNAL_STATE_EXISTS ? " compressed" : (st == VM_EXTERNAL_STATE_ABSENT ? " not-compressed" : " cstate?");
		}
		printf("xnu-um ufault:   %s   obj[%d] %p %s pager %s%s size 0x%llx off 0x%llx copy %d ref %d%s%s; page %s\n",
		    what, depth, o, o->internal ? "internal" : "external", pn, cs, (unsigned long long)o->vo_size,
		    (unsigned long long)off, (int)o->copy_strategy, (int)os_ref_get_count_raw(&o->ref_count),
		    o->true_share ? " true_share" : "", o->named ? " named" : "", pb);
		um_ufault_vm_remember(o, off, &fmo, &fvp, &fvid, &foff);
		if (m != VM_PAGE_NULL) {
			break;
		}
		next = o->shadow;
		if (next == VM_OBJECT_NULL) {
			break;
		}
		off += o->vo_shadow_offset;
		vm_object_lock_shared(next);
		vm_object_unlock(o);
		o = next;
		depth++;
	}
	if (o != VM_OBJECT_NULL) {
		vm_object_unlock(o);
	}
	vm_map_found_entry_sh_unlock(ctx, &lmap);
	vm_map_deallocate(map);
	if (fvp != NULL || fmo != MEMORY_OBJECT_NULL) {
		um_ufault_vm_file(what, fmo, fvp, fvid, foff);
		if (fmo != MEMORY_OBJECT_NULL) {
			memory_object_deallocate(fmo);
		}
	}
bytes:
	if (copyin((user_addr_t)va, b, sizeof(b)) == 0) {
		printf("xnu-um ufault:   %s bytes %02x%02x%02x%02x%02x%02x%02x%02x %02x%02x%02x%02x%02x%02x%02x%02x "
		    "%02x%02x%02x%02x%02x%02x%02x%02x %02x%02x%02x%02x%02x%02x%02x%02x\n", what,
		    b[0], b[1], b[2], b[3], b[4], b[5], b[6], b[7], b[8], b[9], b[10], b[11], b[12], b[13], b[14], b[15],
		    b[16], b[17], b[18], b[19], b[20], b[21], b[22], b[23], b[24], b[25], b[26], b[27], b[28], b[29], b[30], b[31]);
	} else {
		printf("xnu-um ufault:   %s bytes: copyin failed\n", what);
	}
}
