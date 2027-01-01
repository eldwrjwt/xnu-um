/*
 * um_hand.c - the private copies a process has written of shared-region DATA pages move, page by page, to private memory of the
 * process's own host process, and XNU's page is freed. Boot-arg um_hand=1 (default 0), with um_inproc=1 and um_hosted=1 only
 * (test builds: um_hand_name=a,b limits it to those programs; empty: all).
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * UM-COMPONENT: osfmk
 *
 * When: after a user write fault in the shared-region range has ended (um_trap.c, no lock held). Stock's fault has found the page,
 * checked it, allowed the write and made the copy; nothing here runs before it or instead of it, and no signature state is read.
 * Which page: the faulting page only, when all of this holds under the entry lock (shared) and the object lock (exclusive):
 *   - the entry is the task's own (not in a submap), read/write and not executable, not shared, no needs_copy, not wired, plain;
 *   - its object is internal, private (one reference, no true_share, no copy object, symmetric), not purgeable, no owner, not
 *     paged or busy, has a shadow (the region's data), and is plain or ours;
 *   - the page is resident, not busy/cleaning/laundry/absent/error/wired/reusable, and mapped writable by this pmap only (checked
 *     on the leaf in um_pmap_hand_give); the faulting thread runs in the process's own host process.
 * How: um_pmap_hand_give removes the leaf and lets go of the pmap lock (the host has the unmap and no lockless
 * copy that found the leaf runs any more), then, under the lock again, the host copies the page to a spare place and moves it over
 * the address in one step (hand_give), and [va, va + 4K) becomes a host-owned range (UMNR_HOSTED, cookie = record base + offset)
 * that carries the page's charge. Then the bit is set and XNU's page is freed. A touch in between waits on the object lock and then
 * takes the page back. Host refusal: only the leaf is gone; the next touch faults and stock maps XNU's page again.
 * The object gets um_native, so vm_fault_page asks here first for an absent page (take: a page with the bit comes back as a changed
 * page; one without goes on to the shadow, i.e. stock decides); a share or a copy takes everything back first (demote, and the map
 * calls in um_w_vm_map.c: fork, copyin, remap, extract, wire, protect to execute, inherit, ...); zero and kill advice take their range
 * back (discard, um_hand_free). Lost: where a take back finds the data gone with a delete while the object lives on (another reference,
 * a fork child, a shadow above it), the offset is marked lost for the life of the object, and every touch of it gets a fresh page in
 * error (vm_fault_page frees a page in error at the touch it answers), never the old shadow page below: the record and um_native stay
 * until the object ends, also after a demote. Collapse and fault-around leave such an object alone (vm-um-shm.patch). The pmap does the rest, as for
 * every host-owned range: a delete unmaps it, a protect lowers it (never execute), a leaf never enters it, copyio uses the user address.
 * The way back is um_pmap_hosted_take, one page at a time (a piece never spans two Linux maps).
 * Charge: the leaf's internal charge moves to the range at the hand-over (um_pmap_hand_acct) and back at the take; what a delete took
 * with it is let go at the end of the object or of the pmap. Exactly once: the count is changed under the lock of its um_nprog only.
 * Slow spots, for later (one line each):
 *   - one page per hand-over: one host call and one Linux map per page (no runs, no minimum age)
 *   - the hand-over holds UM_LOCK (global) across the host call, as the take does
 *   - pages come back one at a time (fork, copyin, protect to execute, demote): one host call each
 *   - every fault on an absent page of such an object takes the slow path (um_native)
 *   - a deleted piece's charge waits for the end of its object
 *   - one host-owned range per page in the pmap's sorted range array (insert moves the tail; a process at login has ~8K of them)
 *   - fork takes every handed page back first (one host call each), and the child and parent hand them over again on their next writes
 */
#include <mach/mach_types.h>
#include <mach/vm_param.h>
#include <mach/shared_region.h>
#include <kern/kalloc.h>
#include <kern/startup.h>
#include <kern/thread.h>
#include <kern/task.h>
#include <kern/ledger.h>
#include <kern/misc_protos.h>
#include <vm/pmap.h>
#include <vm/vm_page_internal.h>
#include <vm/vm_object_internal.h>
#include <vm/vm_map_internal.h>
#include <vm/vm_map_lock_internal.h>
#include <vm/vm_fault_internal.h>
#include <pexpert/pexpert.h>
#include <um/hostops.h>
#include "um_private.h"
#include <um/hostops_b.h>
#include "um_native_kind.h"
#include "um_hosted.h"
#include "um_hand.h"

TUNABLE(uint32_t, um_hand_arg, "um_hand", 0);
#if XNU_UM_TESTS
static TUNABLE_STR(um_hand_name, 64, "um_hand_name", "");
extern const char *proc_best_name(struct proc *);
extern void *get_bsdtask_info(task_t);
#endif

bool um_hand_on;
uint32_t um_hand_live;
#define UM_HD_COOKIE0 (UM_HOSTED_PA | (1ull << 50))     /* hosted grants count up from UM_HOSTED_PA; these never meet them */
static uint64_t um_hd_cookie = UM_HD_COOKIE0;
static uint32_t um_hd_pass;

/* machdep.um.hand. [0] write faults looked at, [1] handed over, [2] entry no, [3] object no, [4] page no, [5] leaf no (pmap),
   [6] host refused or no room, [7] back by a fault, [8] back by a map call, demote or advice, [9] of those all zero,
   [10] faults on data that is gone: page in error (must be 0), [11] bits of deleted pieces, [12] records made, [13] records ended,
   [14] no free page for a take, [15] object busy (try lock), [16] other program, [17] not the task's own thread / map,
   [18] demote or advice left pages (no page or room), [19] no room for the range at the fault, [20] not now: a gate of the map
   is up (fork or map call), [21] kept: signature marks on the page (validated, tainted, nx, executed) or a code-signed object,
   [22] deleted while others refer to the object: taken back, not let go, [23] of those a page that could not come back (no page or
   no room): its bit stays, [24] of those refused (another task's thread): its bit stays, [25]-[27] not used, [28] not a fault and
   the data went with a delete: the offset is lost (must be 0), [29] the same with the pmap gone (an object that outlives its pmap),
   [30] offsets marked lost (by a fault or not), [31] touches of a lost offset: a page in error */
#define UM_HD_NST 32
static uint64_t um_hd_st[UM_HD_NST];
static uint64_t um_hd_pages;            /* handed-over pages now (all records) */
static uint64_t um_hd_chg;              /* pages charged now (all records): equal to um_hd_pages, 0 when no process has any */
uint64_t um_hd_ungone;                  /* pages ever uncharged, only grows: a count of um_hosted.c sees what went during it */
static uint64_t um_hd_nlost;            /* lost offsets now (all records) */
#define ST(i) os_atomic_inc(&um_hd_st[i], relaxed)

struct um_hd {
	struct um_nobj e;               /* first: kind um_kind_hand; e.va: address of offset 0, e.pa: cookie of offset 0, e.size: the object's */
	uint64_t      *bits;            /* page i of the object is Linux's (object lock) */
	uint64_t      *lost;            /* page i's data went with a delete: every touch errs, for the life of the object (object lock; after bits,
	                                   in the same allocation) */
	uint32_t       words;
	uint32_t       n;               /* bits set (object lock) */
	uint32_t       nlost;           /* lost bits set (object lock): the record stays while any is */
	uint32_t       charged;         /* pages charged to the pmap's ledger (lock of np) */
	uint32_t       pass;            /* um_hand_back_map: looked at in this pass */
};
extern const struct um_nkind um_kind_hand;

/* um_ip_enable, after um_hosted_enable: on only with host-owned private memory on and the host's hand_give */
void
um_hand_enable(const struct um_slot_ops_b1 *ops)
{
	if (!um_hand_arg) {
		return;
	}
	if (!um_hosted_on || ops == NULL || !UM_SLOT_OPS_HAS(ops, hand_give)) {
		printf("xnu-um hand: off, %s\n", !um_hosted_on ? "host-owned private memory is off (um_inproc=1 um_hosted=1)" :
		    "the host has no hand_give");
		return;
	}
	um_hand_give_op = ops->hand_give;
	um_hand_on = true;
#if XNU_UM_TESTS
	printf("xnu-um hand: on for \"%s\": written shared-region copies go to the process's host process\n",
	    um_hand_name[0] != 0 ? um_hand_name : "*");
#else
	printf("xnu-um hand: on: written shared-region copies go to the process's host process\n");
#endif
}

/* without the in-process mode um_ip_enable does not run: the one line comes from here */
static void
um_hand_start(void)
{
	uint32_t ip = 0;

	if (um_hand_arg && (!PE_parse_boot_argn("um_inproc", &ip, sizeof(ip)) || ip == 0)) {
		printf("xnu-um hand: off (um_hand=1 needs um_inproc=1 and um_hosted=1)\n");
	}
}
STARTUP(EARLY_BOOT, STARTUP_RANK_LAST, um_hand_start);

uint64_t
um_hand_bytes(void)
{
	return ptoa_64(os_atomic_load(&um_hd_pages, relaxed));
}

static inline bool
um_hd_bit(const struct um_hd *h, uint64_t off)
{
	const uint64_t i = off >> PAGE_SHIFT;
	return i < (uint64_t)h->words * 64 && (h->bits[i >> 6] >> (i & 63) & 1) != 0;
}

static inline void
um_hd_set(struct um_hd *h, uint64_t off, bool on)
{
	const uint64_t i = off >> PAGE_SHIFT, b = 1ull << (i & 63);
	if (on) {
		h->bits[i >> 6] |= b;
		h->n++;
		os_atomic_inc(&um_hd_pages, relaxed);
	} else {
		h->bits[i >> 6] &= ~b;
		h->n--;
		os_atomic_dec(&um_hd_pages, relaxed);
	}
}

static inline bool
um_hd_lost(const struct um_hd *h, uint64_t off)
{
	const uint64_t i = off >> PAGE_SHIFT;
	return i < (uint64_t)h->words * 64 && (h->lost[i >> 6] >> (i & 63) & 1) != 0;
}

/* object locked exclusive, the bit at off clear: its data is gone, for good */
static void
um_hd_lose(struct um_hd *h, uint64_t off)
{
	const uint64_t i = off >> PAGE_SHIFT, b = 1ull << (i & 63);
	if ((h->lost[i >> 6] & b) == 0) {
		h->lost[i >> 6] |= b;
		h->nlost++;
		os_atomic_inc(&um_hd_nlost, relaxed);
		ST(30);
	}
}

static bool
um_hd_name_ok(void)
{
#if XNU_UM_TESTS
	if (um_hand_name[0] == 0) {
		return true;
	}
	void *p = get_bsdtask_info(current_task());
	const char *n = p != NULL ? proc_best_name(p) : NULL;
	if (n == NULL) {
		return false;
	}
	const size_t l = strlen(n);
	for (const char *s = um_hand_name; *s != 0;) {
		const char *c = s;
		while (*c != 0 && *c != ',') {
			c++;
		}
		if ((size_t)(c - s) == l && strncmp(s, n, l) == 0) {
			return true;
		}
		s = *c == ',' ? c + 1 : c;
	}
	return false;
#else
	return true;
#endif
}

/* a plain entry of the task's own map, read/write, not executable, private (entry locked) */
static bool
um_hd_entry_ok(vm_map_entry_t e, vm_object_t object)
{
	return !e->is_sub_map && VME_OBJECT(e) == object && !e->needs_copy && !e->is_shared && e->wired_count == 0 &&
	       e->user_wired_count == 0 && e->protection == (VM_PROT_READ | VM_PROT_WRITE) && e->use_pmap && !e->no_cache &&
	       !e->vme_permanent && !e->superpage_size && !e->used_for_jit && !e->csm_associated && !e->iokit_acct && !e->vme_atomic &&
	       !e->vme_resilient_codesign && !e->vme_resilient_media && !e->vme_xnu_user_debug && !e->vme_no_copy_on_read &&
	       !e->translated_allow_execute && !e->zero_wired_pages;
}

/* the process's own copy of data it has written: one reference, nobody copies from it, nobody pages it (object locked) */
static bool
um_hd_object_ok(vm_object_t o)
{
	return o->internal && !o->phys_contiguous && !o->private && o->purgable == VM_PURGABLE_DENY &&
	       os_ref_get_count_raw(&o->ref_count) == 1 && o->vo_copy == VM_OBJECT_NULL && !o->true_share && !o->named &&
	       o->copy_strategy == MEMORY_OBJECT_COPY_SYMMETRIC && o->paging_in_progress == 0 && o->activity_in_progress == 0 &&
	       !o->blocked_access && o->shadow != VM_OBJECT_NULL && VM_OBJECT_OWNER(o) == TASK_NULL && o->vo_ledger_tag == 0;
}

static bool
um_hd_page_ok(vm_page_t m)
{
	return m != VM_PAGE_NULL && !m->vmp_busy && !m->vmp_cleaning && !m->vmp_laundry && !m->vmp_absent && !m->vmp_error &&
	       !m->vmp_restart && !m->vmp_unusual && !m->vmp_overwriting && !m->vmp_free_when_done && !m->vmp_reusable &&
	       !VM_PAGE_WIRED(m) && m->vmp_pmapped && vm_page_is_canonical(m);
}

/* object locked: our record of it, or NULL */
static struct um_hd *
um_hd_of(vm_object_t object)
{
	if (!object->um_native) {
		return NULL;
	}
	struct um_nobj *e = um_nreg_find(object);
	return e != NULL && e->kind == &um_kind_hand ? (struct um_hd *)e : NULL;
}

/* a um_native object without a page at offset, locked (shared is enough): may a walk look below it? Not past a page Linux holds or a lost one */
bool
um_hand_below(vm_object_t object, uint64_t offset)
{
	const struct um_hd *h = um_hd_of(object);

	return h != NULL && !um_hd_bit(h, offset) && !um_hd_lost(h, offset);
}

/* object locked exclusive, no handed-over page left or the object ends: off the registry, a stock object again */
static void
um_hd_forget(struct um_hd *h, vm_object_t object)
{
	struct um_nprog *const np = h->e.np;

	um_np_lock(np);
	const pmap_t pmap = h->e.pmap;
	const uint32_t c = h->charged;
	h->charged = 0;
	os_atomic_add(&um_hd_ungone, c, relaxed);
	os_atomic_sub(&um_hd_chg, c, relaxed);
	um_nreg_del_locked(&h->e);
	if (pmap != PMAP_NULL) {
		for (uint32_t i = 0; i < c; i++) {
			um_pmap_hand_acct(pmap, -1);
		}
	}
	um_np_unlock(np);
	os_atomic_sub(&um_hd_pages, h->n, relaxed);
	os_atomic_sub(&um_hd_nlost, h->nlost, relaxed);
	object->um_native = FALSE;
	os_atomic_dec(&um_hand_live, relaxed);
	ST(13);
	kfree_data(h->bits, (size_t)h->words * 2 * sizeof(uint64_t));
	kfree_type(struct um_hd, h);
}

/* the pmap of h, held so it cannot go while it is used; NULL: gone, its data with it */
static pmap_t
um_hd_pin(struct um_hd *h)
{
	um_np_lock(h->e.np);
	const pmap_t pmap = h->e.pmap;
	const pmap_t pin = pmap != PMAP_NULL && um_pmap_pin(pmap) ? pmap : PMAP_NULL;
	um_np_unlock(h->e.np);
	return pin;
}

static void
um_hd_unpin(pmap_t pin)
{
	if (pin != PMAP_NULL) {
		um_pmap_unpin(pin);
	}
}

/* one page's charge less (the page is XNU's again, or its data is gone) */
static void
um_hd_uncharge(struct um_hd *h)
{
	um_np_lock(h->e.np);
	if (h->charged != 0) {
		h->charged--;
		os_atomic_inc(&um_hd_ungone, relaxed);
		os_atomic_dec(&um_hd_chg, relaxed);
		if (h->e.pmap != PMAP_NULL) {
			um_pmap_hand_acct(h->e.pmap, -1);
		}
	}
	um_np_unlock(h->e.np);
}

/*
 * object locked exclusive, the bit at off set: bring the page back. 1: it is in the object (with fault: or a page marked in error, which
 * vm_fault_page answers with a memory error; never zeros in place of data), 0: not a fault and its data went with a delete: the bit is
 * cleared and the offset lost, so another reference to the object (um_hand_gone could not take it back) gets a memory error at every
 * touch (um_hd_take), never the old file page below, -1: no free page or no room now, nothing changed, -2: not possible now (another
 * process may not, or the host said no), nothing changed
 */
static vm_page_t
um_hd_grab(bool wait)
{
	vm_page_t m = vm_page_grab_options(VM_PAGE_GRAB_NOPAGEWAIT);
	/* a demote must not leave a page behind: the reserve, then a wait (object locked: pageout only try-locks objects) */
	for (uint32_t i = 0; m == VM_PAGE_NULL && wait && i < 1000; i++) {
		thread_t th = current_thread();
		const bool priv = (th->options & TH_OPT_VMPRIV) != 0;
		th->options |= TH_OPT_VMPRIV;
		m = vm_page_grab_options(VM_PAGE_GRAB_NOPAGEWAIT);
		if (!priv) {
			th->options &= ~TH_OPT_VMPRIV;
		}
		if (m == VM_PAGE_NULL) {
			(void)vm_page_wait(THREAD_UNINT);
		}
	}
	return m;
}

/* object locked exclusive, no page at off: m (grabbed, busy) goes there as a page in error, which vm_fault_page answers with a memory error */
static void
um_hd_err_page(vm_object_t object, uint64_t off, vm_page_t m)
{
	vm_page_insert(m, object, off);
	m->vmp_unusual = TRUE;
	m->vmp_error = TRUE;
	vm_page_wakeup_done(object, m);
}

static int
um_hd_back(struct um_hd *h, vm_object_t object, uint64_t off, bool fault, bool wait)
{
	const pmap_t pin = um_hd_pin(h);
	const vm_page_t m = um_hd_grab(wait);
	kern_return_t kr = KERN_FAILURE;
	uint32_t present = 0;

	if (m == VM_PAGE_NULL) {
		um_hd_unpin(pin);
		ST(14);
		return -1;
	}
	uint64_t pa = ptoa_64(VM_PAGE_GET_PHYS_PAGE(m));
	if (pin != PMAP_NULL) {
		kr = um_pmap_hosted_take(pin, h->e.va + off, h->e.pa + off, PAGE_SIZE, &pa, &present);
	}
	um_hd_unpin(pin);
	if (kr == KERN_RESOURCE_SHORTAGE || (kr == KERN_FAILURE && pin != PMAP_NULL && !fault)) {
		vm_page_free_unlocked(m);
		return kr == KERN_RESOURCE_SHORTAGE ? -1 : -2;
	}
	if (kr == KERN_SUCCESS) {
		if (!(present & 1)) {
			vm_page_zero_fill(m);           /* Linux had it all zero and did not copy it */
			ST(9);
		}
		const vm_page_t old = vm_page_lookup(object, off);
		if (old != VM_PAGE_NULL) {
			/* only our page in error (a take that failed in a fault) may be there: it gives way to the data */
			if (!old->vmp_error || old->vmp_busy || old->vmp_pmapped || VM_PAGE_WIRED(old)) {
				panic("xnu-um hand: page %#llx of an object is in XNU and in Linux", (unsigned long long)off);
			}
			VM_PAGE_FREE(old);
		}
		um_hd_set(h, off, false);
		um_hd_uncharge(h);
		vm_page_insert(m, object, off);
		m->vmp_dirty = TRUE;
		vm_page_wakeup_done(object, m);
		vm_page_lockspin_queues();
		vm_page_activate(m);
		vm_page_unlock_queues();
		ST(fault ? 7 : 8);
		return 1;
	}
	/* KERN_INVALID_ADDRESS: the piece was deleted with its address (vm_map_delete); KERN_FAILURE without a pmap: gone with it */
	const bool gone = kr == KERN_INVALID_ADDRESS || pin == PMAP_NULL;
	if (gone) {
		um_hd_set(h, off, false);
		um_hd_uncharge(h);
		um_hd_lose(h, off);             /* set whatever the references now: they can change later */
		ST(11);
	}
	if (!fault) {
		vm_page_free_unlocked(m);
		if (!gone) {
			return -2;
		}
		/* a fault's failed take may have left our page in error here, with the bit kept: it stays until a touch frees it */
		const vm_page_t old = vm_page_lookup(object, off);
		if (old != VM_PAGE_NULL && (!old->vmp_error || old->vmp_busy || old->vmp_pmapped || VM_PAGE_WIRED(old))) {
			panic("xnu-um hand: page %#llx of an object is in XNU and in Linux", (unsigned long long)off);
		}
		ST(pin == PMAP_NULL ? 29 : 28);
		return 0;
	}
	ST(10);
	um_hd_err_page(object, off, m);
	return 1;
}

/* object locked exclusive: every handed-over page of [start, end) comes back, from the lowest up (taking a piece's first page never
   splits it). true: none is left there */
static bool
um_hd_back_range(struct um_hd *h, vm_object_t object, uint64_t start, uint64_t end, bool wait)
{
	end = MIN(end, (uint64_t)h->words * 64 * PAGE_SIZE);
	for (uint64_t off = trunc_page_64(start); off < end && h->n != 0; off += PAGE_SIZE) {
		if (um_hd_bit(h, off) && um_hd_back(h, object, off, false, wait) < 0) {
			ST(18);
			return false;
		}
	}
	return true;
}

/* ---- the kind ---- */
static int
um_hd_take(struct um_nobj *e, vm_object_t object, vm_object_offset_t offset)
{
	struct um_hd *h = (struct um_hd *)e;

	if (um_hd_bit(h, offset)) {
		return um_hd_back(h, object, offset, true, false);
	}
	if (!um_hd_lost(h, offset)) {
		return 0;
	}
	/* lost: a fresh page in error at each touch (the last one was freed by the touch it answered) */
	const vm_page_t m = um_hd_grab(false);
	if (m == VM_PAGE_NULL) {
		ST(14);
		return -1;
	}
	um_hd_err_page(object, offset, m);
	ST(31);
	return 1;
}

static void
um_hd_discard(struct um_nobj *e, vm_object_t object, vm_object_offset_t start, vm_object_offset_t end, __unused bool zero)
{
	(void)um_hd_back_range((struct um_hd *)e, object, start, end, false); /* back first; stock zeroes or keeps them as it would */
}

static void
um_hd_demote(struct um_nobj *e, vm_object_t object)
{
	struct um_hd *h = (struct um_hd *)e;

	/* lost offsets keep the record and um_native for the life of the object, also when it is shared from now on */
	if (um_hd_back_range(h, object, 0, h->e.size, true) && h->nlost == 0) {
		um_hd_forget(h, object);
	}
}

static void
um_hd_drop(struct um_nobj *e, vm_object_t object)
{
	struct um_hd *h = (struct um_hd *)e;
	uint64_t va, rpa, len;
	const pmap_t pin = um_hd_pin(h);

	/* normally a delete has unmapped them all; any piece left is ours by its cookie */
	while (pin != PMAP_NULL && um_pmap_hosted_next(pin, h->e.va, h->e.va + h->e.size, h->e.pa, h->e.size, &va, &rpa, &len)) {
		pmap_remove_options(pin, va, va + len, PMAP_OPTIONS_REMOVE | PMAP_OPTIONS_UM_DELETE);
	}
	um_hd_unpin(pin);
	um_hd_forget(h, object);
}

/* lock of np held: the pmap goes, the data of what still has a bit went with it */
static void
um_hd_pmap_gone(struct um_nobj *e)
{
	struct um_hd *h = (struct um_hd *)e;

	for (; h->charged != 0; h->charged--) {
		os_atomic_inc(&um_hd_ungone, relaxed);
		os_atomic_dec(&um_hd_chg, relaxed);
		um_pmap_hand_acct(h->e.pmap, -1);
	}
}

static int64_t
um_hd_present(struct um_nobj *e, uint64_t offset, uint64_t size)
{
	const struct um_hd *h = (const struct um_hd *)e;
	int64_t b = 0;

	/* a lost offset is not missing (um_native_absent): a copy must touch it and get the error, not leave it to the zero fill */
	for (uint64_t off = trunc_page_64(offset); off < offset + size; off += PAGE_SIZE) {
		b += um_hd_bit(h, off) || um_hd_lost(h, off) ? PAGE_SIZE : 0;
	}
	return b;
}

const struct um_nkind um_kind_hand = {
	.name = "hand", .take = um_hd_take, .discard = um_hd_discard, .demote = um_hd_demote, .drop = um_hd_drop,
	.pmap_gone = um_hd_pmap_gone, .present = um_hd_present,
};

/* ---- hand-over ---- */
/* entry locked (shared), object locked exclusive; va the faulting address of pmap, at offset of object */
static void
um_hd_give(vm_map_t map, vm_object_t object, uint64_t offset, uint64_t va)
{
	const pmap_t pmap = vm_map_pmap(map);
	struct um_hd *h, *fresh = NULL;
	vm_page_t m;

	if (!um_hd_object_ok(object) || va < offset) {
		ST(3);
		return;
	}
	m = vm_page_lookup(object, offset);
	if (!um_hd_page_ok(m)) {
		ST(4);
		return;
	}
	/* signature marks: only refused, never copied or cleared. A page that comes back is a fresh one, with none of them */
	if (m->vmp_cs_validated != VMP_CS_ALL_FALSE || m->vmp_cs_tainted != VMP_CS_ALL_FALSE || m->vmp_cs_nx != VMP_CS_ALL_FALSE ||
	    m->vmp_xpmapped || object->code_signed) {
		ST(21);
		return;
	}
	h = um_hd_of(object);
	if (h == NULL && object->um_native) {
		ST(3);                          /* another kind's */
		return;
	}
	if (h != NULL && (h->e.va != va - offset || h->e.pmap != pmap || offset >= (uint64_t)h->words * 64 * PAGE_SIZE || um_hd_lost(h, offset))) {
		ST(3);
		return;
	}
	if (h == NULL) {
		const uint64_t size = round_page_64(object->vo_size);
		const uint32_t words = (uint32_t)((atop_64(size) + 63) / 64);
		if (offset >= size || words == 0) {
			ST(3);
			return;
		}
		fresh = kalloc_type(struct um_hd, Z_NOWAIT | Z_ZERO);
		/* the lost bits with them: no allocation later, under the locks of a take back */
		uint64_t *bits = fresh != NULL ? kalloc_data((size_t)words * 2 * sizeof(uint64_t), Z_NOWAIT | Z_ZERO) : NULL;
		if (bits == NULL) {
			if (fresh != NULL) {
				kfree_type(struct um_hd, fresh);
			}
			ST(6);
			return;
		}
		h = fresh;
		h->bits = bits;
		h->lost = bits + words;
		h->words = words;
		h->e.kind = &um_kind_hand;
		h->e.object = object;
		h->e.va = va - offset;
		h->e.size = size;
		h->e.pa = os_atomic_add_orig(&um_hd_cookie, size, relaxed);
		h->e.pmap = pmap;
		h->e.np = um_np_get(pmap);
		/* the gate is read in the same hold of the list as the record goes on it: a walk under a later gate finds the record */
		um_np_lock(h->e.np);
		if (h->e.np == NULL || um_hosted_gated(map)) {
			um_np_unlock(h->e.np);
			kfree_data(bits, (size_t)words * 2 * sizeof(uint64_t));
			kfree_type(struct um_hd, fresh);
			ST(20);
			return;
		}
		/* before any range of it exists: fault-around and collapse look at this bit under the object lock */
		object->um_native = TRUE;
		um_nreg_add_locked(&h->e, VM_KERN_MEMORY_NONE);
		os_atomic_inc(&um_hand_live, relaxed);  /* in this hold: um_hand_back_map under a later gate must not read 0 */
		um_np_unlock(h->e.np);
		ST(12);
	}
	if (fresh == NULL) {
		/* an old record: the gate just before the hand-over (object locked: a walk under a gate that comes up after this waits for it) */
		if (um_hosted_gated(map)) {
			ST(20);
			return;
		}
	}
	const kern_return_t kr = um_pmap_hand_give(pmap, va, ptoa_64(VM_PAGE_GET_PHYS_PAGE(m)), h->e.pa + offset);
	if (kr != KERN_SUCCESS) {
		ST(kr == KERN_INVALID_ARGUMENT ? 5 : 6);
		if (fresh != NULL) {
			um_hd_forget(fresh, object);
		}
		return;
	}
	um_hd_set(h, offset, true);
	um_np_lock(h->e.np);
	h->charged++;                           /* um_pmap_hand_give moved the leaf's charge to the range */
	os_atomic_inc(&um_hd_chg, relaxed);
	um_np_unlock(h->e.np);
	/* no map of it is left anywhere and no copy runs on it: XNU's page goes */
	VM_PAGE_FREE(m);
	ST(1);
}

void
um_hand_after_fault(vm_map_t map, uint64_t va)
{
	struct vm_object_fault_info fi = {
		.interruptible = THREAD_UNINT,
	};
	vm_map_t m = map, real_map = VM_MAP_NULL;
	vm_object_t object = VM_OBJECT_NULL;
	vm_map_entry_t entry = VM_MAP_ENTRY_NULL;
	vm_object_offset_t offset = 0;
	vm_prot_t prot = VM_PROT_NONE;
	boolean_t wired = FALSE;

	if (!um_hand_on || va - SHARED_REGION_BASE_X86_64 >= SHARED_REGION_SIZE_X86_64 || map == VM_MAP_NULL || map == kernel_map) {
		return;
	}
	ST(0);
	if (map != current_task()->map || um_hand_give_op == NULL) {
		ST(17);
		return;
	}
	if (!um_hd_name_ok()) {
		ST(16);
		return;
	}
	va = trunc_page_64(va);
	/* room for the range first, while this thread holds nothing and may wait (the growth under the locks may not, and fails
	   once the array is above the small sizes) */
	if (!um_pmap_hand_room(vm_map_pmap(map))) {
		ST(19);
		return;
	}
	VM_MAP_LOCK_CTX_DECLARE(ctx);
	vm_map_lock_ctx_init(ctx);
	if (vm_map_lookup_object_and_lock_entry(&m, va, VM_PROT_READ, &object, &entry, &offset, &prot, &wired, &fi, &real_map, ctx, NULL,
	    false) != KERN_SUCCESS) {
		ST(2);
		return;
	}
	if (m != map || real_map != map || wired || object == VM_OBJECT_NULL || (offset & PAGE_MASK) != 0 || !um_hd_entry_ok(entry, object)) {
		vm_map_range_sh_unlock(ctx, NULL);
		ST(2);
		return;
	}
	vm_object_lock(object);
	um_hd_give(map, object, offset, va);
	vm_object_unlock(object);
	vm_map_range_sh_unlock(ctx, NULL);
}

/* ---- the way back, around map calls ---- */
/* an object lock could not be had, no spin lock is held: look again soon, but after 10 times really sleep, the holder may need this CPU
   (as um_ho_again) */
static void
um_hd_again(uint32_t *fails)
{
	if (++*fails > 10) {
		mutex_pause(MIN(*fails - 10, 8));
		return;
	}
	delay(1);
	(void)thread_block(THREAD_CONTINUE_NULL);
}
bool
um_hand_back_map(vm_map_t map, uint64_t start, uint64_t end)
{
	if (!um_hand_on || os_atomic_load(&um_hand_live, relaxed) == 0 || map == VM_MAP_NULL || map == kernel_map || end <= start) {
		return true;
	}
	const pmap_t pmap = vm_map_pmap(map);
	struct um_nprog *const np = um_np_of(pmap);
	const uint32_t pass = os_atomic_inc(&um_hd_pass, relaxed);
	(void)um_pmap_hand_room(pmap);          /* a take in the middle of a piece splits it: room first, while we may wait */
	/* a busy object is waited for (its lock is held for one short step: a hand-over, a take); only a lack of pages counts as a try */
	for (uint32_t tries = 0, busy = 0; tries < 64 && busy < 20000;) {
		struct um_nobj *e;
		struct um_hd *h = NULL;

		um_np_lock(np);
		for (e = um_np_recs(np); e != NULL; e = e->pnext) {
			if (e->kind == &um_kind_hand && e->pmap == pmap && ((struct um_hd *)e)->pass != pass && e->va < end && start < e->va + e->size) {
				h = (struct um_hd *)e;
				break;
			}
		}
		if (h == NULL) {
			um_np_unlock(np);
			return true;
		}
		const vm_object_t object = (vm_object_t)(uintptr_t)h->e.object;
		if (!vm_object_lock_try(object)) {      /* the order is object, then list */
			um_np_unlock(np);
			ST(15);
			um_hd_again(&busy);
			continue;
		}
		um_np_unlock(np);
		/* on the list and locked: not torn down, and only we take it off */
		vm_object_reference_locked(object);
		h->pass = pass;
		const uint64_t s = MAX(start, h->e.va) - h->e.va, t = MIN(end, h->e.va + h->e.size) - h->e.va;
		const bool all = um_hd_back_range(h, object, s, t, false);
		if (all && h->n == 0 && h->nlost == 0) {
			um_hd_forget(h, object);
		} else if (!all) {
			h->pass = 0;                    /* again, after a wait for pages */
		}
		vm_object_unlock(object);
		vm_object_deallocate(object);
		if (!all) {
			tries++;
			(void)vm_page_wait(THREAD_UNINT);
			(void)um_pmap_hand_room(pmap);
		}
	}
	ST(18);
	return false;
}

void
um_hand_gone(pmap_t pmap, uint64_t start, uint64_t end)
{
	if (!um_hand_on || os_atomic_load(&um_hand_live, relaxed) == 0 || pmap == PMAP_NULL || pmap == kernel_pmap || end <= start) {
		return;
	}
	struct um_nprog *const np = um_np_of(pmap);
	const uint32_t pass = os_atomic_inc(&um_hd_pass, relaxed);
	(void)um_pmap_hand_room(pmap);          /* a take in the middle of a piece splits it: room first, while no object is locked */
	/* only a busy object is waited for; if it stays busy, the end of the object lets the rest go (as before) */
	for (uint32_t busy = 0; busy < 20000;) {
		struct um_nobj *e;
		struct um_hd *h = NULL;

		um_np_lock(np);
		for (e = um_np_recs(np); e != NULL; e = e->pnext) {
			if (e->kind == &um_kind_hand && e->pmap == pmap && ((struct um_hd *)e)->pass != pass && e->va < end && start < e->va + e->size) {
				h = (struct um_hd *)e;
				break;
			}
		}
		if (h == NULL) {
			um_np_unlock(np);
			return;
		}
		const vm_object_t object = (vm_object_t)(uintptr_t)h->e.object;
		if (!vm_object_lock_try(object)) {
			um_np_unlock(np);
			ST(15);
			um_hd_again(&busy);
			continue;
		}
		um_np_unlock(np);
		/* the map entry's reference and others (read before ours): a shadow or a copy may still read these offsets, a split entry
		   other ones. Their data comes back then; where no page can be had now the bit stays, and a touch gets the error page */
		const bool others = os_ref_get_count_raw(&object->ref_count) > 1;
		vm_object_reference_locked(object);
		h->pass = pass;
		const uint64_t s = MAX(start, h->e.va) - h->e.va, t = MIN(MIN(end, h->e.va + h->e.size) - h->e.va, (uint64_t)h->words * 64 * PAGE_SIZE);
		if (others) {
			ST(22);
			for (uint64_t off = trunc_page_64(s); off < t && h->n != 0; off += PAGE_SIZE) {
				if (!um_hd_bit(h, off)) {
					continue;
				}
				const int r = um_hd_back(h, object, off, false, true);        /* waits for a page, as the demote */
				if (r == -1) {
					ST(23);
				} else if (r == -2) {
					ST(24);
				}
			}
		} else {
			for (uint64_t off = trunc_page_64(s); off < t && h->n != 0; off += PAGE_SIZE) {
				if (um_hd_bit(h, off)) {
					um_hd_set(h, off, false);
					um_hd_uncharge(h);
					ST(11);
				}
			}
		}
		if (h->n == 0 && h->nlost == 0) {
			um_hd_forget(h, object);
		}
		vm_object_unlock(object);
		vm_object_deallocate(object);
	}
}

uint64_t
um_hand_bytes_locked(pmap_t pmap)
{
	uint64_t n = 0;

	if (!um_hand_on || os_atomic_load(&um_hand_live, relaxed) == 0 || pmap == PMAP_NULL) {
		return 0;
	}
	for (struct um_nobj *e = um_np_recs(um_np_of(pmap)); e != NULL; e = e->pnext) {
		if (e->kind == &um_kind_hand && e->pmap == pmap) {
			n += ((struct um_hd *)e)->charged;
		}
	}
	return n * PAGE_SIZE;
}

void
um_hand_free(vm_object_t object, uint64_t offset, uint64_t size)
{
	if (!um_hand_on || !object->um_native) {
		return;
	}
	struct um_hd *h = um_hd_of(object);
	if (h != NULL) {
		(void)um_hd_back_range(h, object, offset, offset + size, false);
	}
}

#if XNU_UM_TESTS
/* ---- machdep.um.hand: counters, and the checker ---- */
/*
 * Each bit: no XNU page at its offset, a host-owned piece of ours at its address, and the host holds the page (hosted_present over our
 * pieces = bits). Each of our pieces: every page has its bit. Executable: our pieces are never mapped so (UMNR hw is R|W only).
 */
static void
um_hd_check(uint64_t c[10])
{
	/* records are found by pmap only; walk the current task's (the checker runs in the asking process) */
	const pmap_t pmap = vm_map_pmap(current_task()->map);
	struct um_nprog *const np = um_np_of(pmap);

	for (uint32_t tries = 0; tries < 4096; tries++) {
		struct um_nobj *e;
		struct um_hd *h = NULL;

		um_np_lock(np);
		for (e = um_np_recs(np); e != NULL; e = e->pnext) {
			if (e->kind == &um_kind_hand && e->pmap == pmap && ((struct um_hd *)e)->pass != UINT32_MAX) {
				h = (struct um_hd *)e;
				break;
			}
		}
		if (h == NULL) {
			um_np_unlock(np);
			break;
		}
		const vm_object_t object = (vm_object_t)(uintptr_t)h->e.object;
		if (!vm_object_lock_try(object)) {
			um_np_unlock(np);
			delay(10);
			continue;
		}
		um_np_unlock(np);
		vm_object_reference_locked(object);
		h->pass = UINT32_MAX;
		c[0]++;
		uint64_t va, rpa, len, sum = 0, at = h->e.va;
		for (uint64_t off = 0; off < h->e.size; off += PAGE_SIZE) {
			if (um_hd_lost(h, off)) {
				c[8]++;
				c[9] += um_hd_bit(h, off);
			}
			if (!um_hd_bit(h, off)) {
				continue;
			}
			c[1]++;
			c[2] += vm_page_lookup(object, off) != VM_PAGE_NULL;
			c[3] += !um_pmap_hosted_next(pmap, h->e.va + off, h->e.va + off + PAGE_SIZE, h->e.pa + off, PAGE_SIZE, &va, &rpa, &len);
		}
		for (uint64_t s = h->e.va; um_pmap_hosted_next(pmap, s, h->e.va + h->e.size, h->e.pa, h->e.size, &va, &rpa, &len); s = va + len) {
			for (uint64_t p = 0; p < len; p += PAGE_SIZE) {
				c[4] += !um_hd_bit(h, rpa - h->e.pa + p);
			}
			at = va;        /* only this record's pieces: another kind's ranges may lie in the span (a replaced middle) */
			for (int more = 1; more == 1 && c[5] != UINT64_MAX;) {
				more = um_pmap_hosted_present(pmap, &at, va + len, &sum, false, 0, NULL);
				if (more < 0) {
					c[5] = UINT64_MAX;
				}
			}
		}
		if (c[5] != UINT64_MAX && sum != (uint64_t)h->n * PAGE_SIZE) {
			c[5]++;
		}
		um_np_lock(np);
		c[6] += h->charged != h->n;
		c[7] += h->charged;
		um_np_unlock(np);
		vm_object_unlock(object);
		vm_object_deallocate(object);
	}
	/* the marks off again */
	um_np_lock(np);
	for (struct um_nobj *e = um_np_recs(np); e != NULL; e = e->pnext) {
		if (e->kind == &um_kind_hand && ((struct um_hd *)e)->pass == UINT32_MAX) {
			((struct um_hd *)e)->pass = 0;
		}
	}
	um_np_unlock(np);
}

#define P(...) k += scnprintf(buf + k, len - (size_t)k, __VA_ARGS__)
int
um_hand_report(char *buf, size_t len)
{
	uint64_t c[10] = { 0 };
	int k = 0;

	if (um_hand_on && um_hand_give_op != NULL) {
		um_hd_check(c);
	}
	P("on:%u give_op:%u live:%u pages:%llu chg:%llu st:", um_hand_on, um_hand_give_op != NULL, os_atomic_load(&um_hand_live, relaxed),
	    os_atomic_load(&um_hd_pages, relaxed), os_atomic_load(&um_hd_chg, relaxed));
	for (uint32_t i = 0; i < UM_HD_NST; i++) {
		P("%s%llu", i ? "/" : "", os_atomic_load(&um_hd_st[i], relaxed));
	}
	/* this process's records: records, bits, bits with an XNU page too, bits without a piece, piece pages without a bit, records whose
	   host count differs from their bits, records whose charge differs from their bits (all these must be 0), then the charge */
	P(" check:%llu/%llu/%llu/%llu/%llu/%llu/%llu/%llu", c[0], c[1], c[2], c[3], c[4], c[5], c[6], c[7]);
	/* lost offsets now (all records; 0 in a normal boot), this process's, and of those with a bit too (must be 0) */
	P(" lost:%llu/%llu/%llu", os_atomic_load(&um_hd_nlost, relaxed), c[8], c[9]);
	return k;
}
#endif /* XNU_UM_TESTS */
