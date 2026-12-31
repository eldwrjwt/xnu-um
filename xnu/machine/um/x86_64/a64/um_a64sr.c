/*
 * xnu-um x86_64: um_a64sr=1 (default 0), one shared arm64 cache for the programs the translator runs (docs/macos27.md).
 *
 * Stock XNU keeps one shared region per cpu type and gives a task one of them. A translated process needs two: the native one for the
 * translator's own libraries, and the arm64 one at 0x180000000. The second is kept here, in a table by task, and made, looked up, filled,
 * inserted and released by the stock functions. Call 536's checks are the stock ones: they run with the protections the cache asks for; only
 * afterwards the execute right is taken out of the entries, because this CPU never runs arm64 code. What was asked for is kept in a list and
 * given to the translator, which translates only from ranges with that right.
 *
 * The slide info is read by the kernel itself, from checked pages of the cache file, tested before anything is mapped, and never again
 * from the caller. Pages with pointers are made by um_a64sr_fill (um_sr5.c), 4 KiB at a time, from the original pages of the 16 KiB block.
 * Where the cache asks for a signed pointer the plain address is written: translated programs run with pointer signing off. ENTER says so
 * (signs 0), and a64run refuses a program for which that is wrong. There are no keys here.
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * UM-COMPONENT: osfmk
 */
#define VM_UNSAFE_TYPES 1
#include <mach/mach_types.h>
#include <mach/shared_region.h>
#include <mach/vm_param.h>
#include <kern/kalloc.h>
#include <kern/locks.h>
#include <kern/startup.h>
#include <kern/task.h>
#include <kern/thread.h>
#include <sys/errno.h>
#include <vm/pmap.h>
#include <vm/vm_fault_internal.h>
#include <vm/vm_map_internal.h>
#include <vm/vm_object_internal.h>
#include <vm/vm_page_internal.h>
#include <vm/vm_pageout_internal.h>
#include <vm/vm_shared_region_internal.h>
#include "um_sr5.h"
#include "um_a64sr_k.h"

TUNABLE(uint32_t, um_a64sr_on, "um_a64sr", 0);
TUNABLE(bool, um_os27, "um_os27", false);
#define UM_A64_INFO_MAX (2560u * 1024)  /* all slide info of one MAP; stock's bound for one piece */

extern kern_return_t um_a64sr_placeholder(vm_map_t map, vm_shared_region_t sr);        /* vm_shared_region.c */
extern kern_return_t um_a64sr_submap(vm_map_t map, vm_shared_region_t sr);             /* the same */
extern vm_object_t um_dax_sr_control_to_object(memory_object_control_t control);        /* um_dax.c, as um_w_vm_shared_region.c uses it */

/* hooks of the stock sources */
vm_shared_region_t um_a64sr_current(void);
bool um_a64sr_mapping(void);
kern_return_t um_a64sr_prepare(uint32_t files, struct _sr_file_mappings *fm);
bool um_a64sr_slide_info(uint64_t addr, uint64_t size, void *to);
void um_a64sr_mapped(vm_shared_region_t sr);
void um_a64sr_gone(vm_shared_region_t sr);
void um_a64sr_fork(task_t parent, task_t child);
void um_a64sr_end(task_t task);
kern_return_t um_a64sr_fill(vm_object_t src, vm_object_offset_t src_off, vm_shared_region_slide_info_t si, uint64_t off,
    struct vm_object_fault_info *fault_info, void *page, unsigned marks[3]);

/* the task's second region: one reference on the region per entry */
struct um_a64_task {
	struct um_a64_task *next;
	task_t              task;
	vm_shared_region_t  sr;
	bool                inserted;   /* the region is in the task's map, else its placeholder */
};
/* what the cache asked for, one per filled region */
struct um_a64_list {
	struct um_a64_list *next;
	vm_shared_region_t  sr;         /* no reference: um_a64sr_gone takes the list away with the region */
	uint32_t            n;
	struct um_a64sr_map map[UM_A64SR_MAPS];
};
/* one MAP in progress, by thread */
struct um_a64_ctx {
	struct um_a64_ctx  *next;
	thread_t            thread;
	vm_shared_region_t  sr;
	struct um_a64_list *list;
	uint32_t            ninfo;
	struct um_a64_info {
		uint64_t addr, size;
		void    *data;
	} info[UM_A64SR_MAPS];
};

static LCK_GRP_DECLARE(um_a64_grp, "um_a64sr");
static LCK_MTX_DECLARE(um_a64_lock, &um_a64_grp);       /* tasks. Taken before map locks and the region lock, never while waiting for a MAP */
static LCK_MTX_DECLARE(um_a64_list_lock, &um_a64_grp);  /* lists. Nothing is taken inside */
static LCK_SPIN_DECLARE(um_a64_ctx_lock, &um_a64_grp);
static struct um_a64_task *um_a64_tasks;
static struct um_a64_list *um_a64_lists;
static struct um_a64_ctx *um_a64_ctxs;
static vm_shared_region_t um_a64_kept;                  /* the filled region, with one reference for ever: nobody can fill another. Written with um_a64_lock */

enum { S_ENTER, S_CHECK, S_EMPTY, S_INSERT, S_LEAVE, S_FORK, S_MAP, S_MAPFAIL, S_PAGE, S_PAGEBAD, S_READ, S_INFO, S_LIVE, S_REGIONS, S_N };
static _Atomic uint64_t um_a64_st[S_N];
uint64_t um_a64sr_rw;                   /* um_pmap.c: pages of the region's addresses given to the x86 rewriter. Must stay 0 */
#define ST(i)     os_atomic_inc(&um_a64_st[i], relaxed)
#define ST_DEC(i) os_atomic_dec(&um_a64_st[i], relaxed)

static struct um_a64_task **
um_a64_find(task_t task)
{
	struct um_a64_task **p = &um_a64_tasks;

	LCK_MTX_ASSERT(&um_a64_lock, LCK_MTX_ASSERT_OWNED);
	while (*p != NULL && (*p)->task != task) {
		p = &(*p)->next;
	}
	return p;
}

/* the task's region with a reference, or NULL */
static vm_shared_region_t
um_a64_region(task_t task)
{
	struct um_a64_task *e;
	vm_shared_region_t sr = NULL;

	lck_mtx_lock(&um_a64_lock);
	if ((e = *um_a64_find(task)) != NULL) {
		sr = e->sr;
		vm_shared_region_reference(sr);
	}
	lck_mtx_unlock(&um_a64_lock);
	return sr;
}

/* takes the entry off the table; the caller drops e->sr and frees e with no lock held */
static struct um_a64_task *
um_a64_take(task_t task)
{
	struct um_a64_task **p = um_a64_find(task), *e = *p;

	if (e != NULL) {
		*p = e->next;
		ST_DEC(S_LIVE);
	}
	return e;
}

static void
um_a64_drop(struct um_a64_task *e)
{
	if (e != NULL) {
		vm_shared_region_deallocate(e->sr);
		kfree_type(struct um_a64_task, e);
	}
}

static int um_a64sr_enter_task(task_t task, vm_map_t map, void *root_dir);
static int um_a64sr_check_task(task_t task, vm_map_t map, struct um_a64sr_rep *rep);

int
um_a64sr_enter(void *root_dir)
{
	return um_a64sr_enter_task(current_task(), get_task_map(current_task()), root_dir);
}

/* without the lock: only from no to yes, and the pointer is not followed */
bool
um_a64sr_filled(void)
{
	return os_atomic_load(&um_a64_kept, relaxed) != NULL;
}

int
um_a64sr_exec(task_t task, vm_map_t map, void *root_dir, struct um_a64sr_rep *rep, bool *in)
{
	const vm_shared_region_t sr = vm_shared_region_lookup(root_dir, CPU_TYPE_ARM64, CPU_SUBTYPE_ARM64_ALL, TRUE, PAGE_SHIFT, FALSE, FALSE, 0);
	int error = 0;

	if (sr == NULL) {
		return ENOMEM;
	}
	*in = sr == os_atomic_load(&um_a64_kept, relaxed);
	vm_shared_region_deallocate(sr);
	if (*in) {
		error = um_a64sr_enter_task(task, map, root_dir);
	}
	if (*in && error == 0) {
		error = um_a64sr_check_task(task, map, rep);
	}
	return error;
}

static int
um_a64sr_enter_task(task_t task, vm_map_t map, void *root_dir)
{
	struct um_a64_task *e;
	int error = 0;

	/* one subtype for all: arm64 and arm64e programs use the same pages */
	const vm_shared_region_t sr = vm_shared_region_lookup(root_dir, CPU_TYPE_ARM64, CPU_SUBTYPE_ARM64_ALL, TRUE, PAGE_SHIFT, FALSE, FALSE, 0);
	if (sr == NULL) {
		return ENOMEM;
	}
	e = kalloc_type(struct um_a64_task, Z_WAITOK | Z_ZERO | Z_NOFAIL);
	e->task = task;
	e->sr = sr;
	lck_mtx_lock(&um_a64_lock);
	if (!task->active) {
		error = ESRCH;          /* being ended by another thread; um_a64sr_end comes later and takes this lock */
	} else if (*um_a64_find(task) != NULL) {
		error = EEXIST;
	} else if (um_a64sr_placeholder(map, sr) != KERN_SUCCESS) {
		error = ENOMEM;         /* something lies there */
	} else {
		e->next = um_a64_tasks;
		um_a64_tasks = e;
		ST(S_ENTER);
		ST(S_LIVE);
		e = NULL;
	}
	lck_mtx_unlock(&um_a64_lock);
	um_a64_drop(e);
	return error;
}

int
um_a64sr_check(struct um_a64sr_rep *rep)
{
	return um_a64sr_check_task(current_task(), get_task_map(current_task()), rep);
}

/* map: the task's own. Exec gives it, because its new task is not running yet */
static int
um_a64sr_check_task(task_t task, vm_map_t map, struct um_a64sr_rep *rep)
{
	const vm_shared_region_t sr = um_a64_region(task);
	struct um_a64_task *e;
	mach_vm_offset_t start = 0;
	int error = 0;

	ST(S_CHECK);
	if (sr == NULL) {
		return EINVAL;
	}
	if (vm_shared_region_start_address(sr, &start) != KERN_SUCCESS) {      /* waits for a MAP in progress: no lock of ours */
		ST(S_EMPTY);
		error = EINVAL;
		goto out;
	}
	lck_mtx_lock(&um_a64_lock);
	e = *um_a64_find(task);
	if (e == NULL || e->sr != sr) {
		error = EINVAL;                         /* left meanwhile */
	} else if (!e->inserted) {
		if (um_a64sr_submap(map, sr) == KERN_SUCCESS) {
			e->inserted = true;             /* once per map: it cannot be nested again */
			ST(S_INSERT);
		} else {
			error = ENOMEM;
		}
	}
	lck_mtx_unlock(&um_a64_lock);
	if (error == 0) {
		struct um_a64_list *l;

		error = EINVAL;
		lck_mtx_lock(&um_a64_list_lock);
		for (l = um_a64_lists; l != NULL && l->sr != sr; l = l->next) {
		}
		if (l != NULL) {
			rep->start = start;
			rep->slide = sr->sr_slide;
			rep->nmap = l->n;
			memcpy(rep->map, l->map, l->n * sizeof(l->map[0]));
			error = 0;
		}
		lck_mtx_unlock(&um_a64_list_lock);
	}
out:
	vm_shared_region_deallocate(sr);
	return error;
}

int
um_a64sr_leave(void)
{
	const task_t task = current_task();
	struct um_a64_task *e;

	lck_mtx_lock(&um_a64_lock);
	e = um_a64_take(task);
	if (e != NULL) {
		/* stock puts address space without any rights in place of the submap or placeholder; here the addresses then become free */
		vm_shared_region_remove(task, e->sr);
		(void)mach_vm_deallocate_kernel(get_task_map(task), UM_A64SR_BASE, UM_A64SR_SIZE_NOW);
		ST(S_LEAVE);
	}
	lck_mtx_unlock(&um_a64_lock);
	if (e == NULL) {
		return EINVAL;
	}
	um_a64_drop(e);
	return 0;
}

/*
 * fork only: the child has got the parent's map. If another thread of the parent is in ENTER, CHECK or LEAVE meanwhile, the child's entry may
 * not fit its map: then the child alone has a wrong view of these addresses.
 */
void
um_a64sr_fork(task_t parent, task_t child)
{
	struct um_a64_task *n, *e;

	if (os_atomic_load(&um_a64_st[S_LIVE], relaxed) == 0) {
		return;
	}
	n = kalloc_type(struct um_a64_task, Z_WAITOK | Z_ZERO | Z_NOFAIL);
	lck_mtx_lock(&um_a64_lock);
	if ((e = *um_a64_find(parent)) != NULL) {
		n->task = child;
		n->sr = e->sr;
		n->inserted = e->inserted;
		vm_shared_region_reference(n->sr);
		n->next = um_a64_tasks;
		um_a64_tasks = n;
		ST(S_FORK);
		ST(S_LIVE);
		n = NULL;
	}
	lck_mtx_unlock(&um_a64_lock);
	if (n != NULL) {
		kfree_type(struct um_a64_task, n);
	}
}

/* the task ends, its map is empty already */
void
um_a64sr_end(task_t task)
{
	struct um_a64_task *e;

	lck_mtx_lock(&um_a64_lock);             /* always: an ENTER of another thread may be in it */
	e = um_a64_take(task);
	lck_mtx_unlock(&um_a64_lock);
	um_a64_drop(e);
}

/* ---- MAP: the stock call 536 on this region ---- */

static struct um_a64_ctx *
um_a64_ctx(void)
{
	const thread_t self = current_thread();
	struct um_a64_ctx *c;

	lck_spin_lock(&um_a64_ctx_lock);
	for (c = um_a64_ctxs; c != NULL && c->thread != self; c = c->next) {
	}
	lck_spin_unlock(&um_a64_ctx_lock);
	return c;                               /* only this thread ends it */
}

int
um_a64sr_map_begin(struct um_a64_ctx **ctx)
{
	const vm_shared_region_t sr = um_a64_region(current_task());
	struct um_a64_ctx *c;

	if (sr == NULL) {
		return EINVAL;
	}
	lck_mtx_lock(&um_a64_lock);
	const bool filled = um_a64_kept != NULL;
	lck_mtx_unlock(&um_a64_lock);
	if (filled) {
		vm_shared_region_deallocate(sr);
		return EEXIST;
	}
	c = kalloc_type(struct um_a64_ctx, Z_WAITOK | Z_ZERO | Z_NOFAIL);
	c->thread = current_thread();
	c->sr = sr;
	lck_spin_lock(&um_a64_ctx_lock);
	c->next = um_a64_ctxs;
	um_a64_ctxs = c;
	lck_spin_unlock(&um_a64_ctx_lock);
	*ctx = c;
	return 0;
}

void
um_a64sr_map_end(struct um_a64_ctx *c, int error)
{
	struct um_a64_ctx **p;

	lck_spin_lock(&um_a64_ctx_lock);
	for (p = &um_a64_ctxs; *p != c; p = &(*p)->next) {
	}
	*p = c->next;
	lck_spin_unlock(&um_a64_ctx_lock);
	for (uint32_t i = 0; i < c->ninfo; i++) {
		kfree_data(c->info[i].data, c->info[i].size);
	}
	if (c->list != NULL) {
		kfree_type(struct um_a64_list, c->list);
	}
	lck_mtx_lock(&um_a64_lock);
	const bool first = um_a64_kept == NULL;
	if (error == 0 && first) {
		vm_shared_region_reference(c->sr);
		os_atomic_store(&um_a64_kept, c->sr, release);
	}
	lck_mtx_unlock(&um_a64_lock);
	if (error != 0 && first) {
		printf("um_a64sr: the shared arm64 region is still not filled: error %d\n", error);
	}
	vm_shared_region_deallocate(c->sr);
	kfree_type(struct um_a64_ctx, c);
	ST(error == 0 ? S_MAP : S_MAPFAIL);
}

/* for this thread inside a MAP: the arm64 region with a reference, as vm_shared_region_get gives it. Else NULL: the task's own region */
vm_shared_region_t
um_a64sr_current(void)
{
	const struct um_a64_ctx *c = um_a64_ctx();

	if (c == NULL) {
		return NULL;
	}
	vm_shared_region_reference(c->sr);
	return c->sr;
}

bool
um_a64sr_mapping(void)
{
	return um_a64_ctx() != NULL;
}

/*
 * One original page of a cache file: faulted in and checked by the normal path, copied while it is busy, its marks taken, released.
 * Never two busy pages at a time. The steps are those of um_srp_window_page (vm_shared_region_pager.c).
 */
static kern_return_t
um_a64_read(vm_object_t top, vm_object_offset_t off, struct vm_object_fault_info *fi, void *to, unsigned marks[3])
{
	vm_page_t page, top_page;
	vm_object_t object;
	vm_prot_t prot;
	int error;
	const void *from;

retry:
	vm_page_grab_prime();
	vm_object_lock(top);
	vm_object_paging_begin(top);
	error = 0;
	prot = VM_PROT_READ;
	page = VM_PAGE_NULL;
	switch (vm_fault_page(top, off, VM_PROT_READ, FALSE, FALSE, &prot, &page, &top_page, NULL, &error, FALSE, fi, NULL)) {
	case VM_FAULT_SUCCESS:
		break;
	case VM_FAULT_RETRY:
		goto retry;
	case VM_FAULT_MEMORY_SHORTAGE:
		if (vm_page_wait(fi->interruptible)) {
			goto retry;
		}
		OS_FALLTHROUGH;
	case VM_FAULT_INTERRUPTED:
		return MACH_SEND_INTERRUPTED;
	case VM_FAULT_SUCCESS_NO_VM_PAGE:
		vm_object_paging_end(top);
		vm_object_unlock(top);
		OS_FALLTHROUGH;
	case VM_FAULT_MEMORY_ERROR:
		return error != 0 ? error : KERN_MEMORY_ERROR;
	case VM_FAULT_BUSY:
		return KERN_ALREADY_WAITING;
	}
	assert(page != VM_PAGE_NULL && page->vmp_busy);
	if (page->vmp_q_state != VM_PAGE_ON_SPECULATIVE_Q) {
		vm_page_lockspin_queues();
		if (page->vmp_q_state != VM_PAGE_ON_SPECULATIVE_Q) {
			vm_page_speculate(page, FALSE);
		}
		vm_page_unlock_queues();
	}
	from = (const void *)phystokv((pmap_paddr_t)VM_PAGE_GET_PHYS_PAGE(page) << PAGE_SHIFT);
	object = VM_PAGE_OBJECT(page);
	if (object->code_signed) {
		vm_page_validate_cs_mapped(page, PAGE_SIZE, 0, from);
	}
	marks[0] = page->vmp_cs_validated;
	marks[1] = page->vmp_cs_tainted;
	marks[2] = page->vmp_cs_nx;
	vm_object_unlock(object);
	memcpy(to, from, PAGE_SIZE);            /* busy: nobody frees or replaces it */
	vm_object_lock(object);
	vm_page_wakeup_done(object, page);
	vm_object_paging_end(object);
	vm_object_unlock(object);
	if (top_page != VM_PAGE_NULL) {
		vm_object_lock(top);
		VM_PAGE_FREE(top_page);
		vm_object_paging_end(top);
		vm_object_unlock(top);
	}
	ST(S_READ);
	return KERN_SUCCESS;
}

/* size bytes of a cache file from offset off, only from pages that are checked and good */
static bool
um_a64_read_file(memory_object_control_t control, uint64_t off, uint64_t size, uint8_t *to)
{
	struct vm_object_fault_info fi = { .interruptible = THREAD_UNINT, .behavior = VM_BEHAVIOR_SEQUENTIAL, .stealth = TRUE };
	const vm_object_t o = control != MEMORY_OBJECT_CONTROL_NULL ? um_dax_sr_control_to_object(control) : VM_OBJECT_NULL;
	uint8_t *page;
	bool ok = true;

	if (o == VM_OBJECT_NULL || o->internal || off + size < off || off + size > o->vo_size) {
		return false;
	}
	vm_object_reference(o);
	fi.hi_offset = o->vo_size;
	page = kalloc_data(PAGE_SIZE, Z_WAITOK | Z_NOFAIL);
	while (ok && size != 0) {
		const uint64_t at = off & PAGE_MASK, n = MIN(PAGE_SIZE - at, size);
		unsigned marks[3] = { };
		const kern_return_t kr = um_a64_read(o, off - at, &fi, page, marks);

		if (kr != KERN_SUCCESS || marks[0] != VMP_CS_ALL_TRUE || marks[1] != VMP_CS_ALL_FALSE) {
			printf("um_a64sr: slide info at file offset %#llx refused: read %d, checked %#x, bad %#x\n", off, kr, marks[0], marks[1]);
			ok = false;
			break;
		}
		memcpy(to, page + at, n);
		to += n;
		off += n;
		size -= n;
	}
	kfree_data(page, PAGE_SIZE);
	vm_object_deallocate(o);
	return ok;
}

/* the slide info of mapping m: from the one read-only file mapping of this call that holds all of it */
static bool
um_a64_get_info(struct um_a64_ctx *c, uint32_t files, const struct _sr_file_mappings *fm, uint32_t slide,
    const struct shared_file_mapping_slide_np *m, uint64_t *total)
{
	const uint64_t at = m->sms_slide_start, size = m->sms_slide_size;
	struct um_sr5 s;

	if (size == 0 || size > UM_A64_INFO_MAX - *total || at + size < at) {
		return false;
	}
	for (uint32_t f = 0; f < files; f++) {
		for (uint32_t i = 0; i < fm[f].mappings_count; i++) {
			const struct shared_file_mapping_slide_np *q = &fm[f].mappings[i];

			if (at < q->sms_address || at - q->sms_address >= q->sms_size || size > q->sms_size - (at - q->sms_address)) {
				continue;
			}
			if (fm[f].fd == -1 || ((q->sms_init_prot | q->sms_max_prot) & (VM_PROT_WRITE | VM_PROT_ZF | VM_PROT_SLIDE)) != 0) {
				return false;
			}
			void *data = kalloc_data(size, Z_WAITOK);
			if (data == NULL) {
				return false;
			}
			if (!um_a64_read_file(fm[f].file_control, q->sms_file_offset + (at - q->sms_address), size, data)) {
				kfree_data(data, size);
				return false;
			}
			if (!um_sr5_init(&s, data, size, m->sms_size, UM_A64SR_BASE, UM_A64SR_SIZE_NOW, slide, NULL, NULL)) {
				uint32_t h[3] = { };
				memcpy(h, data, MIN(size, sizeof(h)));
				printf("um_a64sr: slide info refused: version %u page %u, table %u, mapping %llu blocks, %llu bytes, slide %#x\n",
				    h[0], h[1], h[2], m->sms_size / UM_SR5_BLOCK, size, slide);
				kfree_data(data, size);
				return false;
			}
			c->info[c->ninfo++] = (struct um_a64_info){ .addr = at, .size = size, .data = data };
			*total += size;
			ST(S_INFO);
			return true;
		}
	}
	return false;
}

/*
 * After all of 536's checks, before anything is mapped. Refuses what this region cannot take, keeps the list of what was asked for, reads
 * and tests all slide info, and takes the execute right out of the entries to be made.
 */
kern_return_t
um_a64sr_prepare(uint32_t files, struct _sr_file_mappings *fm)
{
	struct um_a64_ctx *const c = um_a64_ctx();
	uint64_t total = 0;
	struct um_a64_list *l;

	if (c == NULL) {
		return KERN_SUCCESS;            /* the native cache */
	}
	if (c->list != NULL) {
		return KERN_FAILURE;            /* once per MAP */
	}
	l = c->list = kalloc_type(struct um_a64_list, Z_WAITOK | Z_ZERO | Z_NOFAIL);
	for (uint32_t f = 0; f < files; f++) {
		const bool file = fm[f].fd != -1;

		for (uint32_t i = 0; i < fm[f].mappings_count; i++) {
			const struct shared_file_mapping_slide_np *m = &fm[f].mappings[i];
			const vm_prot_t both = m->sms_init_prot | m->sms_max_prot;
			const uint64_t bits = m->sms_address | m->sms_size | (file ? m->sms_file_offset : 0);

			if (l->n == UM_A64SR_MAPS || m->sms_size == 0 || (bits & (UM_SR5_BLOCK - 1)) != 0) {
				printf("um_a64sr: mapping %u at %#llx, size %#llx, offset %#llx refused\n", l->n, m->sms_address, m->sms_size, m->sms_file_offset);
				return KERN_INVALID_ARGUMENT;
			}
			/* code comes from a file, unchanged and never writable; pointers are corrected in file pages only */
			if (((both & VM_PROT_EXECUTE) != 0 && (!file || (both & (VM_PROT_WRITE | VM_PROT_ZF | VM_PROT_SLIDE)) != 0)) ||
			    ((both & VM_PROT_SLIDE) != 0 && (!file || (both & VM_PROT_ZF) != 0))) {
				printf("um_a64sr: mapping %u at %#llx: protections %#x/%#x refused\n", l->n, m->sms_address, m->sms_init_prot, m->sms_max_prot);
				return KERN_INVALID_ARGUMENT;
			}
			l->map[l->n++] = (struct um_a64sr_map){ .addr = m->sms_address, .size = m->sms_size,
				                                .prot = (uint32_t)m->sms_init_prot & VM_PROT_ALL, .max = (uint32_t)m->sms_max_prot & VM_PROT_ALL };
			if ((m->sms_max_prot & VM_PROT_SLIDE) != 0 && !um_a64_get_info(c, files, fm, fm[f].slide, m, &total)) {
				printf("um_a64sr: mapping %u at %#llx: no good slide info at %#llx, %#llx bytes\n", l->n - 1, m->sms_address,
				    m->sms_slide_start, m->sms_slide_size);
				return KERN_INVALID_ARGUMENT;
			}
		}
	}
	for (uint32_t f = 0; f < files; f++) {
		for (uint32_t i = 0; i < fm[f].mappings_count; i++) {
			fm[f].mappings[i].sms_init_prot &= ~VM_PROT_EXECUTE;
			fm[f].mappings[i].sms_max_prot &= ~VM_PROT_EXECUTE;
		}
	}
	return KERN_SUCCESS;
}

/* vm_shared_region_slide_mapping, in place of its copyin */
bool
um_a64sr_slide_info(uint64_t addr, uint64_t size, void *to)
{
	const struct um_a64_ctx *const c = um_a64_ctx();

	for (uint32_t i = 0; c != NULL && i < c->ninfo; i++) {
		if (c->info[i].addr == addr && c->info[i].size == size) {
			memcpy(to, c->info[i].data, size);
			return true;
		}
	}
	return false;
}

/* the region is filled and sealed; those who wait for it go on after this */
void
um_a64sr_mapped(vm_shared_region_t sr)
{
	struct um_a64_ctx *const c = um_a64_ctx();
	struct um_a64_list *l;

	if (c == NULL || c->sr != sr || (l = c->list) == NULL) {
		return;
	}
	c->list = NULL;
	l->sr = sr;
	lck_mtx_lock(&um_a64_list_lock);
	l->next = um_a64_lists;
	um_a64_lists = l;
	lck_mtx_unlock(&um_a64_list_lock);
	ST(S_REGIONS);
}

/* the region is being destroyed: nobody can look it up any more */
void
um_a64sr_gone(vm_shared_region_t sr)
{
	struct um_a64_list **p, *l;

	lck_mtx_lock(&um_a64_list_lock);
	for (p = &um_a64_lists; *p != NULL && (*p)->sr != sr; p = &(*p)->next) {
	}
	if ((l = *p) != NULL) {
		*p = l->next;
	}
	lck_mtx_unlock(&um_a64_list_lock);
	if (l != NULL) {
		kfree_type(struct um_a64_list, l);
		ST_DEC(S_REGIONS);
	}
}

/*
 * The page at offset off of a pager with version 5 slide info, into page (4 KiB, the caller's own, nobody else sees it yet). The original
 * pages of its 16 KiB block are read in order, only as far as the chain needs, one busy page at a time. marks: checked = all pages read,
 * bad and not executable = any of them. On an error page may be half written and must be thrown away.
 */
kern_return_t
um_a64sr_fill(vm_object_t src, vm_object_offset_t src_off, vm_shared_region_slide_info_t si, uint64_t off,
    struct vm_object_fault_info *fault_info, void *page, unsigned marks[3])
{
	const uint64_t size = si->si_end - si->si_start, block = off / UM_SR5_BLOCK;
	const uint32_t want = (uint32_t)(off % UM_SR5_BLOCK) / UM_SR5_PAGE;
	struct um_sr5 s;
	struct um_sr5_walk w;
	struct um_sr5_marks m = { };
	bool first = true;

	if ((off & PAGE_MASK) != 0 || off >= size || src_off != si->si_start ||
	    !um_sr5_init(&s, si->si_slide_info_entry, si->si_slide_info_size, size, UM_A64SR_BASE, UM_A64SR_SIZE_NOW, si->si_slide, NULL, NULL) ||
	    !um_sr5_begin(&s, (uint32_t)block, &w)) {
		goto bad;
	}
	for (;;) {
		const uint32_t sub = um_sr5_ended(&w) ? want : MIN(want, w.next / UM_SR5_PAGE);
		const uint64_t at = block * UM_SR5_BLOCK + sub * UM_SR5_PAGE;
		unsigned k[3] = { };

		if (!um_sr5_skip_to(&w, sub)) {
			goto bad;
		}
		const kern_return_t kr = um_a64_read(src, src_off + at, fault_info, page, k);
		if (kr != KERN_SUCCESS) {
			return kr;
		}
		um_sr5_mark(&m, first, k[0], k[1], k[2]);
		first = false;
		if (!um_sr5_page(&s, &w, page, si->si_slid_address + at, sub == want)) {
			goto bad;
		}
		if (sub == want) {
			break;
		}
	}
	marks[0] = m.validated;
	marks[1] = m.tainted;
	marks[2] = m.nx;
	ST(S_PAGE);
	return KERN_SUCCESS;
bad:
	if (os_atomic_inc_orig(&um_a64_st[S_PAGEBAD], relaxed) < 8) {
		printf("um_a64sr: page refused: address %#llx offset %#llx\n", si->si_slid_address + off, off);
	}
	return KERN_MEMORY_ERROR;
}

int
um_a64sr_report(char *buf, size_t len)
{
	static const char *const name[S_N] = { "enter", "check", "empty", "insert", "leave", "fork", "map", "map_failed", "pages", "pages_bad",
		                               "read", "info", "tasks", "regions" };
	int n = scnprintf(buf, len, "um_a64sr %u", um_a64sr_on);
	if (um_os27) {
		n += scnprintf(buf + n, len - (size_t)n, " os27 1 size %#llx", UM_A64SR_SIZE_NOW);
	}

	for (uint32_t i = 0; i < S_N; i++) {
		n += scnprintf(buf + n, len - (size_t)n, " %s %llu", name[i], os_atomic_load(&um_a64_st[i], relaxed));
	}
	return n + scnprintf(buf + n, len - (size_t)n, " x86_rewriter %llu", os_atomic_load(&um_a64sr_rw, relaxed));
}
