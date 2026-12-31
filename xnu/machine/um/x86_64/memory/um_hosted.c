/*
 * um_hosted.c - host-owned private memory. In-process mode only, default off (boot-arg um_hosted=1), and then for every
 * program of that mode (test builds: those named in um_hosted_name).
 *
 * A plain private anonymous entry gets a VM object with the um_native bit and no pages. Its memory is Linux private anonymous
 * memory of the task's own host process: Linux resolves the first touch, and XNU hands out no page. The data dies with that
 * process, so before anything else can refer to the object it is converted: every page is copied into the object once and
 * the object becomes a stock one. The callers are the map entry points (um_w_vm_map.c) and, as a net, the um_native hooks.
 *
 * One home for each page, always: a piece of the pmap's host-owned records, or a page of the object, or nowhere (zero). The
 * object lock is held exclusively from before a piece is taken until its pages are in the object.
 * Lock order: object, um_nreg_lock (um_native_kind.h), pmap lock.
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#define VM_UNSAFE_TYPES 1
#include <mach/mach_types.h>
#include <kern/kern_types.h>
#include <kern/kalloc.h>
#include <kern/locks.h>
#include <kern/startup.h>
#include <kern/misc_protos.h>
#include <kern/task.h>
#include <kern/processor.h>
#include <kern/thread.h>
#include <kern/lock_stat.h>
#include <vm/vm_page_internal.h>
#include <vm/vm_object_internal.h>
#include <vm/vm_map_internal.h>
#include <vm/pmap.h>
#include <vm/vm_fault_xnu.h>
#include <kern/ledger.h>
#include <kern/backtrace.h>
#include <kern/thread_call.h>
#include <kern/clock.h>
#include <mach/vm_statistics.h>
#include <um/hostops.h>
#include "um_private.h"
#include <um/hostops_b.h>
#include "um_kb.h"
#include "um_hosted.h"
#include "um_native_kind.h"
#include "um_ho_adopt.h"
#include "um_hand.h"

/* the mode and fork by clone (boot-args um_hosted=1, um_hosted_fork=1; both need um_inproc=1) */
TUNABLE(uint32_t, um_hosted_arg, "um_hosted", 0);
static TUNABLE(uint32_t, um_hosted_fork_arg, "um_hosted_fork", 0);
#if XNU_UM_TESTS
static TUNABLE_STR(um_hosted_name, 64, "um_hosted_name", "*");          /* programs, comma separated; "*": all */
static TUNABLE_STR(um_p1_name, 64, "um_native_name", "");               /* the same for native memory (um_native.c); empty: any program */
#else
#define um_hosted_name "*"                                              /* every program of the in-process mode */
#define um_p1_name ""
#endif
static TUNABLE(uint32_t, um_hosted_max_mb, "um_hosted_max_mb", 256);    /* charged bytes, all tasks */

static TUNABLE(uint32_t, um_hosted_zones, "um_hosted_zones", 3);        /* malloc zones too, a mask: 1 TINY and SMALL; 2 tags 1, 3, 8, 9, 12 */
/* not 0: the bound for all tasks is on what is present, not on the size of the ranges; and so is the rule for one task's limit */
static TUNABLE(uint32_t, um_hosted_present_mb, "um_hosted_present_mb", 0);
TUNABLE(uint32_t, um_hosted_exact, "um_hosted_exact", 1);      /* 1: the charge is what can be written without a fault, and the balloon covers it: no cap, no share of a limit */

static struct thread_call um_ho_due_tc;
static uint32_t um_ho_due_ready;
static void um_ho_due_look(thread_call_param_t p0, thread_call_param_t p1);
extern int malloc_no_cow_except_fork;   /* vm_map.c */
extern const char *proc_best_name(struct proc *);
extern void *get_bsdtask_info(task_t);
extern uint64_t um_nr_st[12];           /* um_pmap.c */

bool um_hosted_on;
uint32_t um_ho_n;                       /* live host-owned objects */
static uint64_t um_ho_live, um_ho_peak; /* charged bytes: the whole size of each object */
static uint64_t um_ho_next = UM_HOSTED_PA;      /* next cookie; only goes up */
static uint64_t um_ho_why[UM_HO_NWHY];  /* objects converted, by caller */
static uint64_t um_ho_whyp[UM_HO_NWHY][2];      /* pages moved, by caller: all, of malloc zones */
/* [0] bound of all tasks (um_nreg_lock), [1] all bytes ever charged (um_nreg_lock), [2] bytes that left by a partial unmap, [3] present at the
   last count of all, [4] value of [1] when that began, [5] when it began (mach), [6] such counts, [7] longest (ns), [8] free,
   [9] grants refused: over the bound, [10] of these because the figure was too old, [11] a limit was passed by the bound only, [12] highest [3],
   [13] zone grants, [14] zone grants refused, any reason */
static uint64_t um_ho_m1[15];
static uint64_t um_ho_last[2];          /* the same two figures at the latest look at any process */
static uint64_t um_ho_first[3];          /* the last process whose bound passed a level: which, and at the first look its ledger, and that without what is not there */
static bool um_ho_pres_busy;
/* [0] grants, [1] refused: budget, [2] refused: page map, [3] pages copied, [4] pages found empty, [5] waits for free pages,
   [6] torn down, [7] torn down with memory still mapped, [8] list lock retries, [9] conversion left unfinished (no pages),
   [10] grants refused: a caller that converts was at work,
   [11] calls of another task refused, [12] faults of another task or on a lost object: memory error, [13] page map gone before
   its object, [14] longest conversion, object locked (ns), [15] take refused by the page map */
#define UM_HO_TRIES 10000u      /* waits for free pages in one map call, then it fails with a memory error */
static uint64_t um_ho_st[16];

static void um_ho_forget(struct um_nobj *h, vm_object_t object, bool owed);
static bool um_hosted_range(vm_map_t map, uint64_t start, uint64_t end, int why);
static bool um_ho_mine(pmap_t pmap);
extern int um_hosted_other;
uint64_t um_ho_oth[4];   /* another task's: [0] map calls that converted, [1] faults, [2] longest (ns), [3] map calls in all */

/*
 * object of h locked: may this thread take h's pages? 0: no, 1: its own task's, 2: another task's, and *pin keeps the page map and
 * its process until um_ho_unreach. A caller of a map function has a reference to the map; a fault may have come through another one.
 */
static int
um_ho_reach(struct um_nobj *h, pmap_t *pin)
{
	*pin = PMAP_NULL;
	if (um_ho_mine(h->pmap)) {
		return 1;
	}
	if (!um_hosted_other) {
		return 0;
	}
	um_nreg_take();
	if (h->pmap != PMAP_NULL && um_pmap_pin(h->pmap)) {
		*pin = h->pmap;
	}
	um_nreg_drop();
	return *pin != PMAP_NULL ? 2 : 0;
}

static void
um_ho_unreach(pmap_t pin)
{
	if (pin != PMAP_NULL) {
		um_nreg_take();
		um_pmap_unpin(pin);
		um_nreg_drop();
	}
}

/* callers of um_hosted_begin at work, by map (um_nreg_lock). Maps that share a counter only refuse each other a grant now and then */
#define UM_HO_GATES 64u
static uint32_t um_ho_gate[UM_HO_GATES];
static uint32_t um_ho_folding[UM_HO_GATES];     /* folds at work, by map like the gate (um_nreg_lock): pieces can be without rights, and slack is in no record */
static inline uint32_t
um_ho_gate_of(vm_map_t map)
{
	return (uint32_t)(((uintptr_t)map >> 6) * 0x9e3779b1u >> 26) % UM_HO_GATES;
}
static LCK_GRP_DECLARE(um_ho_grp, "um_hosted");

/*
 * Charging. The footprint ledger of a task holds the whole size of each grant from the start: it is never too low, whatever the
 * host does. um_ho_ac has, per ledger, how much of that is such a bound and how much of it the host did not hold when last asked.
 *  - Readers get the ledger less the untouched bytes (um_w_ledger.c, um_hosted_correct); resident and internal memory, which do
 *    not have these pages, get the touched bytes added. A thread that may sleep asks the host first, so its
 *    figure is fresh; that holds for every reader that decides about a kill (they hold mutexes at most).
 *  - Before the callbacks of a limit run, the task takes all its memory back (um_hosted_ast); from then on it is counted by page.
 *  - Pages taken back count once they are mapped, as in stock XNU. Until um_hosted_ast has mapped them the bound stays ("owed").
 * Changed under um_nreg_lock; a slot is free when bound is 0.
 */
#define UM_HO_AC 1024u
#define UM_HO_FRESH_NS 20000u           /* a count this young is used again: one task_info reads five figures */
/* the warning level of a footprint limit, to the byte as stock has it: PHYS_FOOTPRINT_WARNING_LEVEL (task.c, 80%) of 32768 parts (ledger.c, le_warn_limit) */
#define UM_HO_WARN(lim) ((lim) * (80 * 32768 / 100) / 32768)
static struct um_ho_acct {
	ledger_t  ledger;
	pmap_t    pmap;
	uint64_t  bound, untouched;
	uint64_t  unmax;                        /* most untouched bytes since the peaks were put right */
	uint64_t  gen;                          /* goes up with every change of the ranges; never reset */
	uint64_t  added;                        /* bytes ever charged; never reset */
	uint64_t  t_count;                      /* mach time of the last count, 0 none */
	uint64_t  gone, gone_seen;              /* mapped bytes ever given up (atomic), and what of it went before the last count that worked began: both only go up, never reset */
	ledger_amount_t peak[2];       /* true peak of the footprint: life, interval */
	bool      ending;                       /* counted while its map is being torn down */
	bool      cloned;                       /* made by, or parent of, a fork by clone: pages can be shared with another process */
	uint64_t  lazy;                         /* given up by MADV_FREE and maybe still there: never too low */
	uint64_t  lazyadd, lazyfly;             /* all ever given up; the host call for it is under way */
	bool      hinted;                       /* some of its memory was given up by MADV_FREE and can still be there */
	bool      late;                         /* another task moved some of its pages: a settling is due (um_ho_late_run) */
	bool      denied;                       /* the last callback of a limit was refused: stock's marks for it are to be cleared */
	bool      small;                        /* folded, and still not far below the level: open only the page of the fault */
	bool      foldnow;                      /* the VM is short: fold on the way to user mode */
	uint64_t  notown;                       /* cloned: of the bound, what the last look found shared with other processes (or absent). Never grows but by a look */
	uint64_t  fresh;                        /* opened and maybe never touched, or given up, since the last fold: another fold can free it */
	uint64_t  rest;                         /* what the last fold could not free: the pages of private file maps, and where the host gave no answer. The slack is never more than
	                                           fresh and this */
	uint8_t   again;                        /* the next look at the limit: 1 in a second, 2 now (um_ho_recheck) */
} um_ho_ac[UM_HO_AC];
uint64_t um_ho_moves;            /* pages moved into objects: a count under way starts again */
static struct um_nobj *um_ho_owed;      /* converted, not mapped yet: off the registry, through next */
static void um_ho_peaks(struct um_ho_acct *a);
static uint32_t um_ho_owed_n;
static bool um_ho_mine(pmap_t pmap);
static void um_ho_settle(vm_map_t map);
static void um_ho_open_max(void);
static bool um_ho_exact_over(task_t task, ledger_amount_t level);
static void um_ho_recheck(task_t task);
static bool um_ho_covered(uint64_t size);
static bool um_ho_vm_room(uint64_t size);
static void um_ho_cover_note(void);
static void um_ho_late_note(pmap_t pmap, bool open);
static uint32_t um_ho_pend_n;           /* ranges with mhi or whole set, each counts once per kind (um_nreg_lock) */
static uint64_t um_ho_wholes;           /* ranges with too many pieces */
#define UM_HO_PARTS 64u
static TUNABLE(uint32_t, um_hosted_limit_pct, "um_hosted_limit_pct", 60);       /* no grant that brings the bound above this share of a limit */
/* [0] counts asked of the host, [1] their longest (ns), [2] reads without one (no sleep allowed), [3] count failed, [4] grants
   refused: near a limit, [5] limit checks that took memory back, [6] of these: the limit no longer reached, [7] take back failed,
   [8] pages mapped again, [9] grants refused: no slot, [10] records settled,
   [11] longest hold of the lock by a count (ns), [12] counts started again, [13] counts before a delete, [14] limits set by another
   task that need a check */
static uint64_t um_ho_cs[15];
/* who waited for a count of one task: number, sum and longest (ns) */
enum { UM_HO_C_READ, UM_HO_C_PEAK, UM_HO_C_DELETE, UM_HO_C_GRANT, UM_HO_C_ALL, UM_HO_C_LIMIT, UM_HO_C_FORK, UM_HO_C_LOOK, UM_HO_C_N };
static uint64_t um_ho_cw[UM_HO_C_N][3];
static uint64_t um_ho_skip[2];          /* unmaps without a count because little went since the last one; bytes */
/* The count before an unmap is made once this much, with the unmap itself, went since the last one. A reported peak can be too low by less
   than this. Limits do not use it. 0: before every unmap that can hide a peak */
TUNABLE_WRITEABLE(uint32_t, um_hosted_gone_kb, "um_hosted_gone_kb", 0);
/*
 * 1: what is there of a task's host-owned memory is taken from the host's own count of the process's anonymous pages. It costs a few
 * microseconds and no scan, and is never too low; it is too high by the program's private copies of file pages and the like. What MADV_FREE gave up is in it until
 * Linux takes it, as in stock. Falls back to the scan when the host does not have it.
 */
TUNABLE_WRITEABLE(uint32_t, um_hosted_quick, "um_hosted_quick", 1);
TUNABLE_WRITEABLE(uint32_t, um_hosted_bytes, "um_hosted_bytes", 1);
uint64_t um_hosted_bytes_n[3];
static uint64_t um_ho_qk[2];            /* quick figures; not to be had */
TUNABLE_WRITEABLE(uint32_t, um_hosted_split, "um_hosted_split", 0);
static uint64_t um_ho_sp[3][2];         /* free advice: the count, waiting for um_nreg_lock and the books, the host's madvise: ns, of these on a CPU (1 here: the host gives no CPU time) */
/* free advice: [0] calls, [1] bytes, [2] of these dropped at once (the task has a limit), [3] settled before a conversion or a limit check,
   [4] refused by the host, [5] counts that asked for given up pages, [6] of these failed, [7] longest free (ns), [8] all frees (ns) */
static uint64_t um_ho_av[9];
/*
 * What Linux may keep for the whole VM of memory that programs gave up. Past it the next range goes at once. The sum counts a page that
 * was written again as still given up until somebody asks the host, so it is never too low.
 */
static TUNABLE(uint32_t, um_hosted_lazy_mb, "um_hosted_lazy_mb", 256);
static uint64_t um_ho_lazy, um_ho_lazy_peak, um_ho_lazy_t;
static uint64_t um_ho_lz[3];            /* [0] ranges that went at once because of the bound, [1] host asked, [2] rounds over all programs */
static void um_ho_lazy_set(struct um_ho_acct *a, uint64_t v);
static bool um_ho_lazy_room(ledger_t l, uint64_t size);
TUNABLE_WRITEABLE(uint32_t, um_hosted_advice, "um_hosted_advice", 1);   /* 1: Linux gets the advice, 0: the range is converted */
static void um_ho_settle_free(pmap_t pmap, uint64_t va, uint64_t pa, uint64_t size);
static uint32_t um_ho_gone_max;         /* most misses in a row of a conversion: pieces unmapped just before they were taken */
static uint64_t um_ho_parts;            /* faults that moved their own pages only */
static uint64_t um_ho_paused, um_ho_whole_max;  /* conversions that let the lock go; longest that could not (fault, shared; ns) */
static bool um_ho_mine(pmap_t pmap);

/* um_nreg_lock held, or a reader that can do with an old figure */
static struct um_ho_acct *
um_ho_acct(ledger_t l, bool add)
{
	const uint32_t b = (uint32_t)(((uintptr_t)l >> 6) * 0x9E3779B1u >> 12);
	struct um_ho_acct *fr = NULL;

	for (uint32_t i = 0; i < 16; i++) {
		struct um_ho_acct *a = &um_ho_ac[(b + i) % UM_HO_AC];
		if (a->bound != 0 && a->ledger == l) {
			return a;
		}
		if (a->bound == 0 && fr == NULL) {
			fr = a;
		}
	}
	return add ? fr : NULL;
}

/*
 * The balloon. What is open is what the host can come to hold without anybody asking, so the balloon has at least as many pages, always: um_ho_cover
 * changes, and a charge is made, under um_nreg_lock. A thread that needs more waits before it takes any lock (um_ho_wait).
 */
static uint64_t um_ho_cover;            /* bytes the balloon holds for us */
static uint64_t um_ho_want;             /* most that was asked for and not there since the balloon looked */
static uint64_t um_ho_cover_ev;
static TUNABLE(uint32_t, um_hosted_ahead_mb, "um_hosted_ahead_mb", 32);  /* it holds this much more, so that few threads wait */
/* [0] waits, [1] longest, [2] sum (ns), [3] given up, [4] ended by a kill, [5] folds, [6] bytes that went, [7] bytes not looked at, [8] put off: a fork,
   [9] callbacks refused, [10] single pages filled, [11] short passes, [12] rounds that asked all tasks to fold, [13] zero pieces mapped, [14] longest fold (ns), [15] pages that could not be filled (0), [16] callbacks put off as the count failed, [17] waits left out after one that gave up */
static uint64_t um_ho_ex[18];
/* A first touch waits this long for the balloon, then XNU brings an ordinary page in and the sweep moves it later. A fork: um_ho_wait */
/* 0: a first touch opens its step alone, 1: the rest of its range too (um_ho_opening), 2: a range is open from its creation on (um_ho_by_use) */
static TUNABLE(uint32_t, um_hosted_whole, "um_hosted_whole", 2);
static TUNABLE(uint32_t, um_hosted_wait_ms, "um_hosted_wait_ms", 0);
static TUNABLE(uint32_t, um_hosted_grow_kb, "um_hosted_grow_kb", 0);
/* openings by log2 of the block (12..23, larger in the last); [12] stock faults that met a hole, [13] pages these moved to XNU, [14] holes left to stock:
   the object has a pager, [15] blocks made smaller as something was there, [16] most pieces of a process seen at an opening */
static uint64_t um_ho_gst[17];
uint64_t um_pmap_pieces(pmap_t pmap);     /* um_pmap.c: how many native ranges it has now, a hint */
static void um_ho_grown(struct um_nobj *h, uint8_t g);
static uint64_t um_ho_t_gaveup;        /* when a wait last ended without memory */

static uint64_t
um_ho_open_all(void)
{
	return um_ho_m1[0] + (__improbable(um_hand_on) ? um_hand_bytes() : 0);
}

/*
 * Open from the creation on: Linux alone manages this memory. A range that a program makes can be written at once, and no first touch comes here. There
 * is no balloon and no check for room: MEM is what XNU itself manages, and this comes on top, up to what the host or the container has. The ledger has
 * what is open; whoever reads a figure gets what the host holds (um_ho_count). A task near its limit opens by steps, so its limit is seen in time.
 */
static uint64_t um_ho_us[4];            /* [0] ranges opened when made, [1] their bytes, [2] left to steps: a limit, [3] most open */

static inline bool
um_ho_by_use(void)
{
	return um_hosted_whole == 2 && um_hosted_exact != 0;
}

static bool
um_ho_covered(uint64_t size)
{
	/* 1 MiB to spare, also for pages handed over by threads that asked at the same time (um_hand.c counts them without this lock) */
	return um_hosted_exact == 0 || um_ho_by_use() || um_ho_open_all() + size + (1ull << 20) <= um_ho_cover;
}

bool
um_hosted_room(uint64_t size)
{
	return !um_hosted_on || um_ho_vm_room(size);
}

/* um_nreg_lock held: the balloon thread looks soon, when it holds little ahead or much too much */
static void
um_ho_cover_note(void)
{
	const uint64_t ahead = (uint64_t)um_hosted_ahead_mb << 20;

	if (um_hosted_exact != 0 && !um_ho_by_use() &&
	    (um_ho_open_all() + ahead / 2 > um_ho_cover || um_ho_open_all() + 2 * ahead + os_atomic_load(&um_nb_reserve, relaxed) < um_ho_cover)) {
		um_nb_wake();
	}
}

/* um_nreg_lock held, and h's object, so that no fold looks at h in between: size bytes of it are open, and nobody has touched them */
static void
um_ho_untouched(struct um_nobj *h, struct um_ho_acct *a, uint64_t size)
{
	h->fresh += size;
	if (a != NULL) {
		a->fresh += size;
	}
}

/* um_nreg_lock held. Of size, fresh bytes may never be touched; the caller says the rest later (um_ho_untouched) */
static bool
um_ho_charge(struct um_nobj *h, uint64_t size, uint64_t fresh)
{
	struct um_ho_acct *a = um_ho_acct(h->pmap->ledger, true);

	if (a == NULL || (a->bound != 0 && a->pmap != h->pmap) || !um_ho_covered(size)) {
		return false;
	}
	if (a->bound == 0) {
		a->ledger = h->pmap->ledger;
		a->pmap = h->pmap;
		a->untouched = a->unmax = a->t_count = 0;
		a->gone_seen = os_atomic_load(&a->gone, relaxed);
		a->ending = a->cloned = a->hinted = false;
		a->again = 0;
		a->lazyfly = a->notown = 0;
		a->late = a->denied = a->small = a->foldnow = false;
		a->fresh = a->rest = 0;
		a->peak[0] = um_ledger_max_raw(a->ledger, task_ledgers.phys_footprint, false);
		a->peak[1] = um_ledger_max_raw(a->ledger, task_ledgers.phys_footprint, true);
	}
	h->charge += size;
	um_ho_m1[0] += size;
	um_ho_us[3] = MAX(um_ho_us[3], um_ho_m1[0]);
	um_ho_cover_note();
	um_ho_m1[1] += size;
	a->gen++;
	a->t_count = 0;
	a->untouched += size;
	a->unmax = MAX(a->unmax, a->untouched);
	a->bound += size;
	a->added += size;
	um_ho_untouched(h, a, fresh);
	ledger_credit(a->ledger, task_ledgers.phys_footprint, (ledger_amount_t)size);
	return true;
}

/* um_nreg_lock held; the pmap is still there */
static void
um_ho_uncharge(struct um_nobj *h, pmap_t pmap, uint64_t bytes)
{
	bytes = MIN(bytes, h->charge);
	if (bytes == 0) {
		return;
	}
	struct um_ho_acct *a = um_ho_acct(pmap->ledger, false);
	if (a == NULL || a->bound < bytes) {
		panic("xnu-um hosted: footprint of a range is not in its account");
	}
	if (a->bound == bytes) {
		a->untouched = MIN(a->untouched, bytes - MIN(bytes, h->moved));
		um_ho_peaks(a);                 /* the account closes: from here on the ledger's own maximum is the answer */
		if (a->denied) {                /* and its own check of the limits: a callback that was refused has not been made */
			a->denied = false;
			um_ledger_callback_again(a->ledger);
		}
	}
	a->gen++;
	a->t_count = 0;
	a->bound -= bytes;
	um_ho_m1[0] -= bytes;
	um_ho_cover_note();
	a->untouched = MIN(a->untouched, a->bound);
	a->notown = MIN(a->notown, a->bound);
	um_ho_lazy_set(a, MIN(a->lazy, a->bound));
	ledger_debit(pmap->ledger, task_ledgers.phys_footprint, (ledger_amount_t)bytes);
	h->charge -= bytes;
}

/*
 * The peaks. The ledger's own maximum follows the bound, so it can be too high, but never by more than the largest untouched
 * amount since it was last put right. A count gives a true figure; the peak is the largest of those, or the ledger's maximum less
 * that amount if this is more. A count is made when a figure is read and before memory is given up (um_hosted_before_delete), the
 * moments at which a peak can have been reached. um_nreg_lock held.
 */
static void
um_ho_peaks(struct um_ho_acct *a)
{
	const uint64_t held = a->bound - MIN(a->bound, a->untouched);
	const int fp = task_ledgers.phys_footprint, e[2] = { task_ledgers.phys_mem, task_ledgers.internal };
	ledger_amount_t bal = 0;

	(void)um_ledger_balance_raw(a->ledger, fp, false, &bal);
	bal -= (ledger_amount_t)MIN((uint64_t)MAX(bal, 0), a->untouched);
	for (int k = 0; k < 2; k++) {
		const ledger_amount_t m = um_ledger_max_raw(a->ledger, fp, k == 1) - (ledger_amount_t)a->unmax;
		a->peak[k] = MAX(MAX(a->peak[k], bal), m);
		um_ledger_max_set(a->ledger, fp, k == 1, a->peak[k]);
	}
	a->unmax = a->untouched;
	for (int i = 0; i < 2; i++) {           /* these do not have the private pages at all */
		(void)um_ledger_balance_raw(a->ledger, e[i], false, &bal);
		for (int k = 0; k < 2; k++) {
			if (um_ledger_max_raw(a->ledger, e[i], k == 1) < bal + (ledger_amount_t)held) {
				um_ledger_max_set(a->ledger, e[i], k == 1, bal + (ledger_amount_t)held);
			}
		}
	}
}

static void
um_ho_held(uint64_t t0)
{
	uint64_t ns = 0;

	absolutetime_to_nanoseconds(mach_absolute_time() - t0, &ns);
	os_atomic_max(&um_ho_cs[11], ns, relaxed);
}

/* um_nreg_lock held, but not while the host counts: the next piece of l's account pmap. *a is looked up again, NULL: gone */
static int
um_ho_piece(ledger_t l, struct um_ho_acct **a, uint64_t *at, uint64_t *sum, bool unshared, uint64_t *th)
{
	const pmap_t pmap = (*a)->pmap;

	if (!um_pmap_pin(pmap)) {
		return -1;
	}
	um_ho_held(*th);
	um_nreg_drop();
	const int r = um_pmap_hosted_present(pmap, at, UINT64_MAX, sum, unshared, 0, NULL);
	um_nreg_take();
	um_pmap_unpin(pmap);
	*th = mach_absolute_time();
	*a = um_ho_acct(l, false);
	return r;
}

/*
 * The bytes the host holds of map's host-owned ranges in [start, end), for the queries that count a map's pages. The caller has a
 * reference to map and no lock at all, and preemption is on: the count may sleep. The calling thread itself reads the Linux page map of the
 * map's process, whichever task it belongs to, so it waits for no guest thread and no helper. 0 when it fails (counted). A page that was
 * only read and never written is Linux's shared zero page and does not count; in stock it is a page. bits: as in um_pmap_hosted_present, from start.
 */
static uint64_t um_ho_held_st[2];
uint64_t
um_hosted_held(vm_map_t map, uint64_t start, uint64_t end, uint64_t *bits)
{
	uint64_t at = start, sum = 0;
	int r;

	if (__probable(os_atomic_load(&um_ho_n, relaxed) == 0) || map == VM_MAP_NULL || end <= start) {
		return 0;
	}
	const pmap_t pmap = vm_map_pmap(map);
	if (pmap == PMAP_NULL || pmap == kernel_pmap) {
		return 0;
	}
	um_nreg_take();
	const bool pin = um_pmap_pin(pmap);
	um_nreg_drop();
	if (!pin) {
		return 0;
	}
	do {
		r = um_pmap_hosted_present(pmap, &at, end, &sum, false, start, bits);
	} while (r > 0);
	um_nreg_take();
	um_pmap_unpin(pmap);
	um_nreg_drop();
	os_atomic_inc(&um_ho_held_st[0], relaxed);
	if (r < 0) {
		os_atomic_inc(&um_ho_held_st[1], relaxed);
	}
	return sum;
}

/* an object lock could not be had, no spin lock is held: look again soon, but after 10 times really sleep, the holder may need this CPU */
static void
um_ho_again(uint32_t *fails)
{
	if (++*fails > 10) {
		mutex_pause(MIN(*fails - 10, 8));
		return;
	}
	delay(1);
	(void)thread_block(THREAD_CONTINUE_NULL);
}

/*
 * um_nreg_lock held, may sleep: ask the host how much of l's private memory it holds. Goes by pieces and lets the lock go between
 * them; when the ranges changed meanwhile it starts again, twice. The third count stands as it is and errs upwards only: what was
 * granted since its start counts whole, what moved into objects or went away counts as it was seen. NULL: no such account any more.
 */
static struct um_ho_acct *
um_ho_count(ledger_t l, int who)
{
	const uint64_t t0 = mach_absolute_time();
	uint64_t gone0 = 0;
	uint64_t hb0 = 0, hg0 = 0;              /* um_hand: handed-over bytes charged at the start, pages uncharged until then (all) */
	const struct um_ho_acct *from = NULL;
	uint64_t th = t0, moved = 0, ns = 0, late = 0, added0 = 0, at, sum;
	struct um_ho_acct *a = um_ho_acct(l, false);
	int r;

	if (a == NULL) {
		return NULL;
	}
	absolutetime_to_nanoseconds(t0 - a->t_count, &ns);
	if (a->t_count != 0 && ns < UM_HO_FRESH_NS) {
		return a;
	}
	/* not at a limit: the quick figure has a few pages of the host's own, and a kill must not come for them */
	if (um_hosted_quick != 0 && who != UM_HO_C_LIMIT) {
		int64_t z = -1;

		gone0 = os_atomic_load(&a->gone, relaxed);
		if (__improbable(um_hand_on)) {
			hb0 = um_hand_bytes_locked(a->pmap);
			hg0 = um_hd_ungone;
		}
		from = a;
		if (um_pmap_pin(a->pmap)) {     /* a few us, waits for nothing: the lock stays held, so there is no second try */
			z = um_pmap_hosted_anon(a->pmap);
			um_pmap_unpin(a->pmap);
		}
		um_ho_qk[z < 0]++;
		if (z >= 0) {
			sum = (uint64_t)z;
			goto figure;
		}
	}
	for (int try = 0;; try++) {
		const uint64_t gen = a->gen + os_atomic_load(&um_ho_moves, relaxed);
		const uint64_t added = added0 = a->added;
		gone0 = os_atomic_load(&a->gone, relaxed);      /* what goes from here on counts for the next time */
		if (__improbable(um_hand_on)) {
			hb0 = um_hand_bytes_locked(a->pmap);
			hg0 = um_hd_ungone;
		}
		from = a;
		bool again = false;

		at = sum = 0;
		do {
			r = um_ho_piece(l, &a, &at, &sum, false, &th);
			if (a == NULL) {
				return NULL;
			}
			again = a->gen + os_atomic_load(&um_ho_moves, relaxed) != gen;
		} while (r > 0 && (!again || try == 2));
		late = a->added - added;
		if (!again || try == 2) {
			break;
		}
		um_ho_cs[12]++;
	}
	if (r < 0) {
		um_ho_cs[3]++;
		a->untouched = 0;               /* the bound, then */
		return a;
	}
	if (a->hinted) {                        /* given up by MADV_FREE and not written since. Stock counts these until they are taken (only REUSABLE ones not): documented difference */
		const pmap_t pmap = a->pmap;
		int64_t z = -1;
		if (um_pmap_pin(pmap)) {
			um_ho_held(th);
			um_nreg_drop();
			z = um_pmap_hosted_lazy(pmap);
			um_nreg_take();
			um_pmap_unpin(pmap);
			th = mach_absolute_time();
			a = um_ho_acct(l, false);
			if (a == NULL) {
				return NULL;
			}
			late = MIN(a->bound, a->added - added0);
		}
		um_ho_av[z < 0 ? 6 : 5]++;
		sum -= MIN(sum, (uint64_t)MAX(z, 0));
	}
figure:
	/* um_hand: handed-over pages are charged by page (um_hand.c) and are in sum too (given to the host first, then charged). Only
	   those charged during the whole count come out: what was charged at its start, less every page uncharged meanwhile (of any
	   process: that only makes the figure higher). Left: a page unmapped at the host and not uncharged yet is one page too low, per
	   thread, for that moment; its own charge still covers it */
	if (__improbable(um_hand_on)) {
		const uint64_t went = ptoa_64(um_hd_ungone - hg0);
		sum -= MIN(sum, hb0 - MIN(hb0, went));
	}
	for (struct um_nobj *h = um_nreg_of_pmap(a->pmap); h != NULL; h = h->pnext) {
		if (h->kind == &um_kind_hosted && h->pmap == a->pmap) {
			moved += os_atomic_load(&h->fly, acquire);     /* before moved: what is not in this one any more is in that one */
			moved += os_atomic_load(&h->moved, relaxed);
		}
	}
	for (struct um_nobj *h = um_ho_owed; h != NULL; h = h->next) {
		moved += h->pmap == a->pmap ? h->moved : 0;
	}
	a->untouched = a->bound - MIN(a->bound, sum + moved + late);
	a->t_count = mach_absolute_time();
	if (a == from) {                        /* closed and opened again in another slot: that one has its own sum */
		a->gone_seen = MAX(a->gone_seen, gone0);        /* two counts can run at once */
	}
	um_ho_peaks(a);
	um_ho_held(th);
	absolutetime_to_nanoseconds(a->t_count - t0, &ns);
	um_ho_cs[0]++;
	um_ho_cs[1] = MAX(um_ho_cs[1], ns);
	um_ho_cw[who][0]++;
	um_ho_cw[who][1] += ns;
	um_ho_cw[who][2] = MAX(um_ho_cw[who][2], ns);
	return a;
}

/*
 * Every read of a task's memory figures (um_w_ledger.c): what to add to the ledger's balance of this entry. The footprint has the
 * bound in it, resident and internal memory have nothing of it. A caller that may not sleep gets the last count.
 */
ledger_amount_t
um_hosted_correct(ledger_t l, ledger_entry_id_t entry)
{
	const bool fp = entry == task_ledgers.phys_footprint;
	const struct um_ho_acct *a = um_ho_acct(l, false);
	ledger_amount_t v = 0;

	if (a == NULL) {
		return 0;
	}
	if (get_preemption_level() != 0 || !ml_get_interrupts_enabled()) {
		const uint64_t b = os_atomic_load(&a->bound, relaxed), u = os_atomic_load(&a->untouched, relaxed);
		os_atomic_inc(&um_ho_cs[2], relaxed);
		return fp ? -(ledger_amount_t)MIN(b, u) : (ledger_amount_t)(b - MIN(b, u));
	}
	um_nreg_take();
	if ((a = um_ho_count(l, UM_HO_C_READ)) != NULL) {
		v = fp ? -(ledger_amount_t)a->untouched : (ledger_amount_t)(a->bound - a->untouched);
	}
	um_nreg_drop();
	return v;
}

/* a reader of a peak, before it reads: put the ledger's maximum right. reset: the interval starts again after it */
void
um_hosted_peak(ledger_t l, bool reset)
{
	if (um_ho_acct(l, false) == NULL || get_preemption_level() != 0 || !ml_get_interrupts_enabled()) {
		return;
	}
	um_nreg_take();
	struct um_ho_acct *a = um_ho_count(l, UM_HO_C_PEAK);
	if (a != NULL && reset) {
		a->peak[1] = 0;
	}
	um_nreg_drop();
}

/*
 * vm_map_delete, before size bytes of an entry go (map locked): the last moment at which a peak can be seen. Ordinary memory is in the sum
 * too: it is part of the same peak. ending: the whole map goes, always counted.
 */
void
um_hosted_before_delete(pmap_t pmap, uint64_t size, bool ending)
{
	const ledger_t l = pmap->ledger;
	struct um_ho_acct *a = l != LEDGER_NULL ? um_ho_acct(l, false) : NULL;
	ledger_amount_t bal = 0, rss = 0;

	if (a == NULL || a->pmap != pmap) {
		return;
	}
	const uint64_t gone = os_atomic_add(&a->gone, size, relaxed);   /* this one is in it, counted or not */
	if (get_preemption_level() != 0 || a->ending) {
		return;
	}
	if ((os_atomic_load(&um_ho_owed_n, relaxed) != 0 || os_atomic_load(&um_ho_pend_n, relaxed) != 0) && um_ho_mine(pmap)) {
		act_set_astledger(current_thread());    /* another task's fault may have left something to settle: do not let it wait */
	}
	(void)um_ledger_balance_raw(l, task_ledgers.phys_footprint, false, &bal);
	(void)um_ledger_balance_raw(l, task_ledgers.phys_mem, false, &rss);
	if (bal <= MIN(a->peak[0], a->peak[1]) && rss + (ledger_amount_t)a->bound <= um_ledger_max_raw(l, task_ledgers.phys_mem, false)) {
		return;                         /* no new peak, whatever has been touched */
	}
	const uint64_t seen = os_atomic_load(&a->gone_seen, relaxed);
	if (!ending && gone - MIN(gone, seen) < (uint64_t)um_hosted_gone_kb << 10) {
		os_atomic_inc(&um_ho_skip[0], relaxed);
		os_atomic_add(&um_ho_skip[1], size, relaxed);
		return;
	}
	um_nreg_take();
	struct um_ho_acct *c = um_ho_count(l, UM_HO_C_DELETE);
	if (c != NULL) {
		c->ending = ending;
		um_ho_cs[13]++;
	}
	um_nreg_drop();
}

/*
 * Host-owned memory is charged when it is mapped, and what is there of it is known only by asking. For a limit that kills, that is not good enough: a task
 * can write past it and then sleep. So such a task gets no memory that brings its charge near the level, and at the level all it has becomes
 * ordinary memory (um_hosted_ast): from there on stock charges page by page and kills in time, by itself.
 */
static bool
um_ho_fatal(task_t task)
{
	void *bp = get_bsdtask_info(task);

	return task_get_memlimit_is_fatal(task) || (bp != NULL && um_hosted_fatal_limit(bp));
}

/*
 * task has a new limit (task locked): stock XNU looks at it when the next page is charged, but private memory is charged already. Its
 * threads check on their way to user mode. For a fatal one always, whatever the balance says: a grant made with the old limit may be under
 * way, or its charge not settled. The limits for the active and the inactive state are also stored without a call of the setter
 * (memstat_set_memlimits_locked); the switch to a state with another limit or flag calls it (memstat_update_memlimit_locked), and grants
 * look at both.
 */
bool
um_hosted_limit_set(task_t task)
{
	ledger_amount_t lim = 0, bal = 0;

	if (task->ledger != LEDGER_NULL && um_ho_fatal(task)) {
		os_atomic_inc(&um_ho_cs[14], relaxed);
		return true;
	}
	if (task->ledger == LEDGER_NULL || um_ho_acct(task->ledger, false) == NULL ||
	    ledger_get_limit(task->ledger, task_ledgers.phys_footprint, &lim) != KERN_SUCCESS || lim <= 0 || lim == LEDGER_LIMIT_INFINITY) {
		return false;
	}
	(void)um_ledger_balance_raw(task->ledger, task_ledgers.phys_footprint, false, &bal);
	if (bal <= UM_HO_WARN(lim)) {
		return false;                   /* and no grant can bring it there (um_ho_near_limit) */
	}
	os_atomic_inc(&um_ho_cs[14], relaxed);
	return true;
}

/* the lowest footprint limit of the calling task, 0 none */
static int64_t
um_ho_limit(void)
{
	const task_t task = current_task();
	void *bp = get_bsdtask_info(task);
	ledger_amount_t lim = 0;
	int64_t lo = bp != NULL ? um_hosted_low_limit(bp) : 0;

	if (ledger_get_limit(task->ledger, task_ledgers.phys_footprint, &lim) == KERN_SUCCESS && lim > 0 && lim != LEDGER_LIMIT_INFINITY &&
	    (lo == 0 || lim < lo)) {
		lo = lim;
	}
	return lo;
}

/* the price of the rule for fatal limits: [0] tasks that have one and asked for a grant, [1] of these, refused one for it, [2] such refusals, [3] their
   bytes, [4] times all was taken back at the level. Tasks are told apart by the low bits of their pid */
static uint64_t um_ho_fat[5];
static uint8_t um_ho_fat_seen[2][512];
static void
um_ho_fat_task(int k)
{
	const uint32_t p = (uint32_t)task_pid(current_task()) % (8 * sizeof(um_ho_fat_seen[0]));

	if ((os_atomic_or_orig(&um_ho_fat_seen[k][p / 8], (uint8_t)(1u << p % 8), relaxed) & 1u << p % 8) == 0) {
		os_atomic_inc(&um_ho_fat[k], relaxed);
	}
}

/* the caller (map locked): would size more bytes bring this task near a limit? */
static bool
um_ho_near_limit(uint64_t size)
{
	const int64_t lo = um_ho_limit();
	ledger_amount_t bal = 0;

	if (lo == 0 || um_hosted_exact != 0) {
		return false;                   /* exact: um_ho_quantum */
	}
	const ledger_t l = current_task()->ledger;
	const uint64_t most = (uint64_t)lo / 100 * um_hosted_limit_pct;
	uint64_t un = 0;
	(void)um_ledger_balance_raw(l, task_ledgers.phys_footprint, false, &bal);
	const bool fatal = um_hosted_present_mb != 0 && um_ho_fatal(current_task());
	if (fatal) {
		um_ho_fat_task(0);
	}
	if ((uint64_t)MAX(bal, 0) + size <= most) {
		return false;
	}
	if (fatal) {
		um_ho_fat_task(1);
		os_atomic_inc(&um_ho_fat[2], relaxed);
		os_atomic_add(&um_ho_fat[3], size, relaxed);
	}
	if (um_hosted_present_mb == 0 || fatal) {
		return true;
	}
	um_nreg_take();                         /* the bound says yes: ask the host what is there of it */
	const struct um_ho_acct *a = um_ho_count(l, UM_HO_C_GRANT);
	un = a != NULL ? a->untouched : 0;
	um_nreg_drop();
	(void)um_ledger_balance_raw(l, task_ledgers.phys_footprint, false, &bal);
	return (uint64_t)MAX(bal, 0) - MIN((uint64_t)MAX(bal, 0), un) + size > most;
}

/*
 * What all tasks have present, for the bound on it. um_nreg_lock held, let go in between. An account that cannot be counted is in it whole
 * (um_ho_count), and so is everything granted since the count began. What cannot be seen are first writes, since the count, to ranges
 * granted before: that is why a figure is used for UM_HO_PRES_OLD at most; after that the whole bound counts.
 */
#define UM_HO_PRES_OLD (2 * NSEC_PER_SEC)
#define UM_HO_PRES_IDLE (30 * NSEC_PER_SEC)     /* no grant asked for that long: no more counts */
static struct thread_call um_ho_pres_tc;
static uint64_t um_ho_pres_asked;               /* mach time */
static void
um_ho_pres_count(void)
{
	const uint64_t t0 = mach_absolute_time(), base = um_ho_m1[1];
	uint64_t sum = 0, ns = 0;

	if (um_ho_pres_busy) {
		return;
	}
	um_ho_pres_busy = true;
	for (uint32_t i = 0; i < UM_HO_AC; i++) {
		if (um_ho_ac[i].bound != 0) {
			const struct um_ho_acct *a = um_ho_count(um_ho_ac[i].ledger, UM_HO_C_ALL);
			sum += a != NULL ? a->bound - MIN(a->bound, a->untouched) : 0;
		}
	}
	um_ho_m1[3] = sum;
	um_ho_m1[4] = base;
	um_ho_m1[5] = t0;
	um_ho_m1[6]++;
	um_ho_m1[12] = MAX(um_ho_m1[12], sum);
	absolutetime_to_nanoseconds(mach_absolute_time() - t0, &ns);
	um_ho_m1[7] = MAX(um_ho_m1[7], ns);
	um_ho_pres_busy = false;
}

static void
um_ho_pres_run(__unused thread_call_param_t p0, __unused thread_call_param_t p1)
{
	uint64_t ns = 0, at;

	um_nreg_take();
	um_ho_pres_count();
	absolutetime_to_nanoseconds(mach_absolute_time() - um_ho_pres_asked, &ns);
	um_nreg_drop();
	if (ns < UM_HO_PRES_IDLE) {
		clock_interval_to_deadline(1, NSEC_PER_SEC, &at);
		(void)thread_call_enter_delayed(&um_ho_pres_tc, at);
	}
}

static uint64_t
um_ho_pres_age(void)
{
	uint64_t ns = 0;

	absolutetime_to_nanoseconds(mach_absolute_time() - um_ho_m1[5], &ns);
	return um_ho_m1[5] == 0 ? UINT64_MAX : ns;
}

/* may size more bytes be granted, for all tasks together? No um_nreg_lock */
static bool
um_ho_vm_room(uint64_t size)
{
	if (um_hosted_exact != 0) {
		um_nreg_take();
		const bool ok = um_ho_covered(size);
		if (!ok) {                      /* all of size at once: past the lead it stays with XNU, and the balloon does not grow for it */
			um_ho_want = MAX(um_ho_want, MIN(size, (uint64_t)um_hosted_ahead_mb << 20));
			um_nb_wake();
		}
		um_nreg_drop();
		return ok;
	}
	if (um_hosted_present_mb == 0) {
		return os_atomic_load(&um_ho_live, relaxed) + size <= ((uint64_t)um_hosted_max_mb << 20);
	}
	const uint64_t cap = (uint64_t)um_hosted_present_mb << 20;
	if (__improbable(um_hand_on)) {
		size += um_hand_bytes();
	}
	um_nreg_take();
	bool room = um_ho_m1[0] + size <= cap;
	if (um_ho_m1[0] + size > cap / 2) {
		um_ho_pres_asked = mach_absolute_time();
		if (um_ho_pres_age() > UM_HO_PRES_OLD && !um_ho_pres_busy) {
			(void)thread_call_enter(&um_ho_pres_tc);
		}
	}
	if (!room) {                            /* no count here, under the map lock: with an old figure the range is ordinary memory */
		const bool old = um_ho_pres_age() > UM_HO_PRES_OLD;
		const uint64_t fig = old ? um_ho_m1[0] : MIN(um_ho_m1[0], um_ho_m1[3] + (um_ho_m1[1] - um_ho_m1[4]));
		room = fig + size <= cap;
		um_ho_m1[9] += !room;
		um_ho_m1[10] += !room && old;
	}
	um_nreg_drop();
	return room;
}

/* pmap's entry [start, end) is being deleted: parts of ranges go now, and their bytes leave the charge. A range that goes whole does it with its
   object. A cookie is used once, so a record is found again by it, and one that is gone took its charge along */
void
um_hosted_unmap(pmap_t pmap, uint64_t start, uint64_t end)
{
	uint64_t last = 0;

	for (;;) {
		struct um_nobj *h, *f = NULL;
		uint64_t got = 0;

		um_nreg_take();
		for (h = um_nreg_of_pmap(pmap); h != NULL; h = h->pnext) {
			if (h->kind == &um_kind_hosted && h->pmap == pmap && h->pa > last && h->va < end && start < h->va + h->size &&
			    (h->va < start || h->va + h->size > end) && (f == NULL || h->pa < f->pa)) {
				f = h;
			}
		}
		const uint64_t pa = f != NULL ? f->pa : 0, va = f != NULL ? f->va : 0, size = f != NULL ? f->size : 0;
		um_nreg_drop();
		if (f == NULL) {
			return;
		}
		while (um_pmap_hosted_cut(pmap, MAX(start, va), MIN(end, va + size), pa, size, &got)) {
		}
		if (got != 0) {
			um_nreg_take();
			for (h = um_nreg_of_pmap(pmap); h != NULL && (h->kind != &um_kind_hosted || h->pmap != pmap || h->pa != pa); h = h->pnext) {
			}
			if (h != NULL) {
				um_ho_uncharge(h, pmap, got);
				um_ho_m1[2] += got;
			}
			um_nreg_drop();
		}
		last = pa;
	}
}

/* a malloc tag um_hosted_zones lets in */
bool
um_ho_zone(int alias)
{
	switch (alias) {
	case VM_MEMORY_MALLOC_TINY:
	case VM_MEMORY_MALLOC_SMALL:
		return (um_hosted_zones & 1) != 0;
	case VM_MEMORY_MALLOC:
	case VM_MEMORY_MALLOC_MEDIUM:
	case VM_MEMORY_MALLOC_LARGE:
	case VM_MEMORY_MALLOC_LARGE_REUSABLE:
	case VM_MEMORY_MALLOC_LARGE_REUSED:
		return (um_hosted_zones & 2) != 0;
	default:
		return false;
	}
}

bool
um_hosted_zone_ok(int alias, uint64_t size, vm_prot_t prot, vm_prot_t maxprot)
{
	const vm_prot_t rw = VM_PROT_READ | VM_PROT_WRITE;

	return um_hosted_on && um_ho_zone(alias) && (prot & VM_PROT_ALL) == rw && (maxprot & rw) == rw && size != 0 &&
	       (size & PAGE_MASK) == 0;
}

/* um_nreg_lock held */
struct um_nobj *
um_hosted_pmap_owed(pmap_t pmap)
{
	struct um_nobj *mine = NULL;

	for (struct um_nobj **pp = &um_ho_owed; *pp != NULL;) {
		struct um_nobj *h = *pp;
		if (h->pmap != pmap) {
			pp = &h->next;
			continue;
		}
		*pp = h->next;
		um_ho_uncharge(h, pmap, h->charge);
		os_atomic_dec(&um_ho_owed_n, relaxed);
		h->next = mine;
		mine = h;
	}
	return mine;
}

void
um_hosted_owed_free(struct um_nobj *h)
{
	while (h != NULL) {
		struct um_nobj *n = h->next;
		vm_object_deallocate((vm_object_t)(uintptr_t)h->object);
		kfree_type(struct um_nobj, h);
		h = n;
	}
}

/* um_nreg_lock held: nothing is to be done for h any more */
static void
um_ho_unpend(struct um_nobj *h)
{
	um_ho_pend_n -= (h->mhi != 0) + h->whole;
	h->mlo = h->mhi = h->mnew = 0;
	h->whole = false;
}

/* map what is resident of object at offsets [lo, hi), which belong at va + offset (no locks held); bits: pages there, any object's */
static void
um_ho_map_pages(vm_map_t map, vm_object_t object, uint64_t va, uint64_t lo, uint64_t hi, uint64_t *bits)
{
	const pmap_t pmap = vm_map_pmap(map);
	const uint32_t n = (uint32_t)((hi - lo) >> PAGE_SHIFT);

	if (um_hosted_resident(map, va + lo, n, bits) == 0) {
		return;
	}
	for (uint64_t o = lo, next; o < hi; o = next - va) {
		next = va + o + PAGE_SIZE;
		if ((*bits & (1ull << ((o - lo) >> PAGE_SHIFT))) != 0 && pmap_find_phys(pmap, va + o) == 0) {
			os_atomic_add(&um_ho_cs[8], um_hosted_enter(map, va + o, va + hi, object, o, &next), relaxed);
		}
	}
}

/* the calling task, no locks held: map what faults took back beside their own page, then give that much of the bound up; and take the
   rest of a range back that is in too many pieces */
static void
um_ho_settle_parts(vm_map_t map)
{
	const pmap_t pmap = vm_map_pmap(map);
	uint32_t fails = 0;

	while (os_atomic_load(&um_ho_pend_n, relaxed) != 0) {
		struct um_nobj *h;
		uint64_t bits;

		um_nreg_take();
		for (h = um_nreg_of_pmap(pmap); h != NULL; h = h->pnext) {
			if (h->kind == &um_kind_hosted && h->pmap == pmap && (h->mhi != 0 || h->whole)) {
				break;
			}
		}
		if (h == NULL) {
			um_nreg_drop();
			return;
		}
		const uint64_t va = h->va, pa = h->pa, lo = h->mlo, hi = h->mhi, m = h->mnew, size = h->size;
		if (hi == 0) {
			um_ho_unpend(h);
			h->parts = 0;                   /* when it cannot be done now: again after that many */
			um_nreg_drop();
			os_atomic_inc(&um_ho_wholes, relaxed);
			(void)um_hosted_range(map, va, va + size, UM_HO_FAULT);
			continue;
		}
		const vm_object_t object = (vm_object_t)(uintptr_t)h->object;
		if (!vm_object_lock_try(object)) {      /* the order is object, then list */
			um_nreg_drop();
			um_ho_again(&fails);
			continue;
		}
		h->mlo = h->mhi = h->mnew = 0;
		um_ho_pend_n--;
		um_nreg_drop();
		vm_object_reference_locked(object);
		vm_object_unlock(object);
		for (uint64_t o = lo; o < hi; o += 64 * PAGE_SIZE) {
			um_ho_map_pages(map, object, va, o, MIN(hi, o + 64 * PAGE_SIZE), &bits);
		}
		um_nreg_take();
		for (h = um_nreg_of_pmap(pmap); h != NULL; h = h->pnext) {
			if (h->kind == &um_kind_hosted && h->pmap == pmap && h->pa == pa) {     /* a cookie is used once */
				um_ho_uncharge(h, pmap, m);
				h->moved -= MIN(h->moved, m);
				break;                  /* gone: with the rest of its bound, now or in um_ho_settle */
			}
		}
		um_nreg_drop();
		vm_object_deallocate(object);
	}
}

static struct thread_call um_ho_late_tc;
static bool um_ho_late_ready;
/* [0] noted, [1] settled by the late pass, [2] tried again (owner not to be had just then), [3] most records open at once, [4] foreign calls that
   settled, [5] all of that (ns), [6] longest (ns), [7] passes, [8] owners without an account: must be 0. A grant needs an account (um_ho_charge), and it stays as long as
   any of the owner's records has a charge; with no free one the range is ordinary memory (um_ho_cs[9]) */
uint64_t um_ho_lt[9];
#define um_hosted_late 0        /* 1 would leave the settling of a foreign call to the late pass */

static void
um_ho_open_max(void)
{
	os_atomic_max(&um_ho_lt[3], (uint64_t)os_atomic_load(&um_ho_owed_n, relaxed) + os_atomic_load(&um_ho_pend_n, relaxed), relaxed);
}

/* another task moved pages of pmap (any locks of the map or an object may be held): never forgotten, whatever the caller does next */
static void
um_ho_late_note(pmap_t pmap, bool open)
{
	uint64_t at;

	um_nreg_take();
	struct um_ho_acct *a = pmap != PMAP_NULL && pmap->ledger != LEDGER_NULL ? um_ho_acct(pmap->ledger, false) : NULL;
	const bool set = a != NULL && !a->late;
	if (set) {
		a->late = true;
	}
	um_nreg_drop();
	if (a == NULL && open) {
		os_atomic_inc(&um_ho_lt[8], relaxed);
	}
	if (set) {
		os_atomic_inc(&um_ho_lt[0], relaxed);
		if (um_ho_late_ready) {
			clock_interval_to_deadline(10, NSEC_PER_MSEC, &at);
			(void)thread_call_enter_delayed(&um_ho_late_tc, at);
		}
	}
}

/* the task whose map has this page map now, with a reference (no locks held); TASK_NULL: none any more */
static task_t
um_ho_task_of(pmap_t pmap)
{
	task_t t, found = TASK_NULL;

	lck_mtx_lock(&tasks_threads_lock);
	queue_iterate(&tasks, t, task_t, tasks) {
		task_lock(t);                   /* its map stays while it is looked at */
		if (t->active && t->map != VM_MAP_NULL && vm_map_pmap(t->map) == pmap) {
			task_reference(t);
			found = t;
		}
		task_unlock(t);
		if (found != TASK_NULL) {
			break;
		}
	}
	lck_mtx_unlock(&tasks_threads_lock);
	return found;
}

/* the thread call: no locks held. An owner that is exiting or in exec has no map to be had: its ranges go with the old map, and what is left
   on the list when its page map is freed goes then (um_hosted_pmap_owed). Until then it is tried again */
static void
um_ho_late_run(__unused thread_call_param_t p0, __unused thread_call_param_t p1)
{
	bool more = false;
	uint64_t at;

	os_atomic_inc(&um_ho_lt[7], relaxed);
	for (uint32_t i = 0; i < UM_HO_AC; i++) {
		um_nreg_take();
		struct um_ho_acct *a = &um_ho_ac[i];
		const bool due = a->bound != 0 && a->late;
		const pmap_t pmap = a->pmap;            /* compared only */
		if (due) {
			a->late = false;
		}
		um_nreg_drop();
		if (!due) {
			continue;
		}
		const task_t task = um_ho_task_of(pmap);
		const vm_map_t map = task != TASK_NULL ? get_task_map_reference(task) : VM_MAP_NULL;
		if (map != VM_MAP_NULL && vm_map_pmap(map) == pmap) {
			um_ho_settle(map);
			os_atomic_inc(&um_ho_lt[1], relaxed);
		} else {
			um_nreg_take();
			if (a->bound != 0 && a->pmap == pmap) {
				a->late = true;
				more = true;
				os_atomic_inc(&um_ho_lt[2], relaxed);
			}
			um_nreg_drop();
		}
		if (map != VM_MAP_NULL) {
			vm_map_deallocate(map);
		}
		if (task != TASK_NULL) {
			task_deallocate(task);
		}
	}
	if (more) {
		clock_interval_to_deadline(100, NSEC_PER_MSEC, &at);
		(void)thread_call_enter_delayed(&um_ho_late_tc, at);
	}
}

/* after a map call of another task on map, no locks held */
static void
um_ho_settle_other(vm_map_t map)
{
	const uint64_t t0 = mach_absolute_time();
	uint64_t ns = 0;

	if (os_atomic_load(&um_ho_owed_n, relaxed) == 0 && os_atomic_load(&um_ho_pend_n, relaxed) == 0) {
		return;
	}
	if (um_hosted_late == 1) {
		um_ho_late_note(vm_map_pmap(map), false);
		return;
	}
	um_nreg_take();
	struct um_ho_acct *a = vm_map_pmap(map)->ledger != LEDGER_NULL ? um_ho_acct(vm_map_pmap(map)->ledger, false) : NULL;
	if (a != NULL) {
		a->late = false;                /* before, so that what comes from now on is noted again */
	}
	um_nreg_drop();
	um_ho_settle(map);
	absolutetime_to_nanoseconds(mach_absolute_time() - t0, &ns);
	os_atomic_inc(&um_ho_lt[4], relaxed);
	os_atomic_add(&um_ho_lt[5], ns, relaxed);
	os_atomic_max(&um_ho_lt[6], ns, relaxed);
}

/* map what was taken back from the calling task, then give its bound up (no locks held). On return no bound of it is left, also
   none that another of its threads was at */
static void
um_ho_settle(vm_map_t map)
{
	const pmap_t pmap = vm_map_pmap(map);

	um_ho_settle_parts(map);
	while (os_atomic_load(&um_ho_owed_n, relaxed) != 0) {
		struct um_nobj *h = NULL;
		bool busy = false;

		um_nreg_take();
		for (struct um_nobj **pp = &um_ho_owed; *pp != NULL; pp = &(*pp)->next) {
			busy = busy || ((*pp)->pmap == pmap && (*pp)->tag != 0);
			if ((*pp)->pmap == pmap && (*pp)->tag == 0) {
				h = *pp;
				h->tag = 1;             /* being settled: stays on the list, so its bound is seen; only this thread frees it */
				break;
			}
		}
		um_nreg_drop();
		if (h == NULL && busy) {        /* another thread maps it: its own pages can be all it waits for */
			delay(10);
			(void)thread_block(THREAD_CONTINUE_NULL);
			continue;
		}
		if (h == NULL) {
			return;
		}
		for (uint64_t va = h->va; va < h->va + h->size; va += 64 * PAGE_SIZE) {
			uint64_t bits;
			const uint64_t k = h->sh != 0 ? (va - h->va) >> h->sh : 0;
			if (h->sh != 0 && (h->seen[k / 64] & (1ull << (k & 63))) == 0) {
				va = h->va + ((k + 1) << h->sh) - 64 * PAGE_SIZE;       /* never opened: no page of it moved. A step is 64 pages at least */
				continue;
			}
			const uint32_t n = (uint32_t)MIN((h->va + h->size - va) >> PAGE_SHIFT, 64ull);
			um_ho_map_pages(map, (vm_object_t)(uintptr_t)h->object, h->va, va - h->va, va - h->va + ((uint64_t)n << PAGE_SHIFT), &bits);
			if (bits == 0) {
				continue;
			}
			/* in the ledger by page now: that much of the bound goes at once, so that nobody sees both */
			um_nreg_take();
			const uint64_t b = MIN(MIN(h->moved, h->charge), (uint64_t)__builtin_popcountll(bits) << PAGE_SHIFT);
			if (b < h->charge) {            /* the last of it goes below */
				um_ho_uncharge(h, pmap, b);
				h->moved -= b;
			}
			um_nreg_drop();
		}
		um_nreg_take();
		for (struct um_nobj **pp = &um_ho_owed; *pp != NULL; pp = &(*pp)->next) {
			if (*pp == h) {
				*pp = h->next;
				break;
			}
		}
		h->moved = 0;                   /* all of it is mapped, so in the ledger by page */
		um_ho_uncharge(h, pmap, h->charge);
		os_atomic_dec(&um_ho_owed_n, relaxed);
		um_nreg_drop();
		os_atomic_inc(&um_ho_cs[10], relaxed);
		vm_object_deallocate((vm_object_t)(uintptr_t)h->object);
		kfree_type(struct um_nobj, h);
	}
}

/*
 * Pages shared with another process since a fork. The bound has them in full, but this task may never have written them, and stock
 * XNU does not charge a child for a page before it touches it. So a limit acts only on pages nobody else has. One such count can
 * be off by a few pages while the host moves pages or others write: it takes two that say the same.
 * No locks held. 1: over the limit, 0: not, -1: the two differ or could not be made.
 */
static uint64_t um_ho_ss[5];    /* looks: over, not over, unclear; [3] looks again later, [4] longest look (ns) */
static int
um_ho_over(ledger_t l, ledger_amount_t lim)
{
	const uint64_t t0 = mach_absolute_time();
	uint64_t ns = 0;
	int v[2];

	um_nreg_take();
	const struct um_ho_acct *fa = um_ho_acct(l, false);
	const pmap_t fp = fa != NULL && fa->hinted && um_ho_mine(fa->pmap) ? fa->pmap : PMAP_NULL;
	um_nreg_drop();
	if (fp != PMAP_NULL) {                  /* its own page map */
		os_atomic_inc(&um_ho_av[3], relaxed);
		(void)um_pmap_hosted_advise(fp, 0, 1ull << 47, UM_HOSTED_PA, 1ull << 50, UM_HA_SETTLE);
	}

	for (int k = 0; k < 2; k++) {
		uint64_t at = 0, sum = 0, bound = 0;
		ledger_amount_t bal = 0;
		int r;
		/* the lock goes between pieces: only the task itself takes its ranges away, and what changes is seen by the second count */
		um_nreg_take();
		struct um_ho_acct *a = um_ho_acct(l, false);
		uint64_t th = mach_absolute_time();
		do {
			r = a != NULL ? um_ho_piece(l, &a, &at, &sum, true, &th) : 0;
			bound = a != NULL ? a->bound : 0;
		} while (r > 0 && a != NULL);
		if (a != NULL && r >= 0) {
			const uint64_t no = bound - MIN(bound, sum);
			a->notown = k == 0 ? no : MIN(a->notown, no);
		}
		um_nreg_drop();
		(void)um_ledger_balance_raw(l, task_ledgers.phys_footprint, true, &bal);
		v[k] = r < 0 ? -1 : bal - (ledger_amount_t)MIN(bound, (uint64_t)MAX(bal, 0)) + (ledger_amount_t)sum > lim;
	}
	absolutetime_to_nanoseconds(mach_absolute_time() - t0, &ns);
	os_atomic_max(&um_ho_ss[4], ns, relaxed);
	const int o = v[0] == v[1] ? v[0] : -1;
	os_atomic_inc(&um_ho_ss[o < 0 ? 2 : o ? 0 : 1], relaxed);
	return o;
}

static void
um_ho_recheck_run(thread_call_param_t p0, __unused thread_call_param_t p1)
{
	const task_t task = p0;

	um_nreg_take();
	struct um_ho_acct *a = um_ho_acct(task->ledger, false);
	if (a != NULL) {
		a->again = 2;
	}
	um_nreg_drop();
	um_task_check_ledger(task);
	task_deallocate(task);
}

/* a callback is refused now */
static void
um_ho_deny(ledger_t l)
{
	um_nreg_take();
	struct um_ho_acct *a = um_ho_acct(l, false);
	if (a != NULL) {
		a->denied = true;
	} else {
		um_ledger_callback_again(l);    /* closed since the caller looked. Another thread's check may have come before this: check again */
		act_set_astledger(current_thread());
	}
	um_nreg_drop();
}

/* the calling task writes shared pages without the kernel seeing it: look again in a second, as long as the bound is over the limit */
static void
um_ho_recheck(task_t task)
{
	uint64_t at;

	um_nreg_take();
	struct um_ho_acct *a = um_ho_acct(task->ledger, false);
	const bool set = a != NULL && a->again == 0;
	if (set) {
		a->again = 1;
	}
	um_nreg_drop();
	if (set) {
		task_reference(task);
		os_atomic_inc(&um_ho_ss[3], relaxed);
		clock_interval_to_deadline(1, NSEC_PER_SEC, &at);
		const thread_call_t c = thread_call_allocate_with_options(um_ho_recheck_run, task, THREAD_CALL_PRIORITY_KERNEL, THREAD_CALL_OPTIONS_ONCE);
		(void)thread_call_enter_delayed(c, at);
	}
}

/*
 * Fold: opened memory that was never touched, or was given up, is unmapped, and leaves the charge. Afterwards the charge is what is there. Only the
 * calling task's, no locks held. A fork by clone must not see pieces change: wait for it a little. What could not be looked at is in a->rest.
 */
static uint32_t um_ho_pass;     /* number of the last fold (um_nreg_lock) */
void
um_ho_slim(vm_map_t map)
{
	const pmap_t pmap = vm_map_pmap(map);
	const uint64_t t0 = mach_absolute_time();
	uint64_t all = 0, rest = 0, ns = 0;
	uint32_t fails = 0, pass = 0;

	if (map != current_task()->map || !um_ho_mine(pmap)) {
		return;
	}
	for (int i = 0;; i++) {
		um_nreg_take();
		struct um_ho_acct *a = um_ho_acct(pmap->ledger, false);
		const bool busy = um_ho_gate[um_ho_gate_of(map)] != 0, none = a == NULL || a->fresh == 0, hint = a != NULL && a->hinted;
		if (a != NULL && (none || !busy)) {
			a->foldnow = false;
			a->small = a->small || !none;
			a->fresh = 0;
			a->rest = none ? a->rest : 0;
		}
		if (!none && !busy) {
			um_ho_folding[um_ho_gate_of(map)]++;    /* in the hold that saw the gate down */
			pass = ++um_ho_pass;
		}
		um_nreg_drop();
		if (none) {
			return;
		}
		if (!busy) {
			if (hint) {
				(void)um_pmap_hosted_advise(pmap, 0, 1ull << 47, UM_HOSTED_PA, 1ull << 50, UM_HA_SETTLE);
			}
			break;
		}
		if (i == 50) {
			os_atomic_inc(&um_ho_ex[8], relaxed);
			return;                 /* the next callback asks again */
		}
		mutex_pause(2);
	}
	for (;;) {
		struct um_nobj *h;

		um_nreg_take();
		for (h = um_nreg_of_pmap(pmap); h != NULL && (h->kind != &um_kind_hosted || h->pmap != pmap || h->fresh == 0 || h->fvp != NULL ||
		    (int32_t)(h->fpass - pass) >= 0); h = h->pnext) {   /* a file mapping without its page would come back as zeros. Each record once: what is opened meanwhile is in a->fresh again */
		}
		if (h != NULL && um_ho_gate[um_ho_gate_of(map)] != 0) {
			struct um_ho_acct *a = um_ho_acct(pmap->ledger, false);
			if (a != NULL) {        /* a fork has begun: the rest later. Any figure but 0 says that there is slack */
				a->fresh += h->fresh;
			}
			h = NULL;
			os_atomic_inc(&um_ho_ex[8], relaxed);
		}
		if (h == NULL) {
			um_nreg_drop();
			break;
		}
		const vm_object_t object = (vm_object_t)(uintptr_t)h->object;
		if (!vm_object_lock_try(object)) {
			um_nreg_drop();
			um_ho_again(&fails);
			continue;
		}
		h->fresh = 0;
		h->fpass = pass;
		um_nreg_drop();
		vm_object_reference_locked(object);
		uint64_t at = h->va, gone = 0, left = 0;
		while (um_pmap_hosted_fold(pmap, &at, h->va + h->size, h->pa, h->size, &gone, &left)) {
		}
		um_nreg_take();
		um_ho_uncharge(h, pmap, gone);
		um_nreg_drop();
		if (gone != 0) {
			h->grow = 0;            /* what it opened was not used: small blocks again */
		}
		vm_object_unlock(object);
		vm_object_deallocate(object);
		all += gone;
		rest += left;
	}
	um_nreg_take();
	for (const struct um_nobj *h = um_nreg_of_pmap(pmap); h != NULL; h = h->pnext) {
		rest += h->kind == &um_kind_hosted && h->pmap == pmap && h->fvp != NULL ? h->charge : 0;
	}
	if (rest != 0) {
		struct um_ho_acct *a = um_ho_acct(pmap->ledger, false);
		if (a != NULL) {
			a->rest = rest;         /* no record has it: a fault does not try it again, but it is subtracted (um_ho_exact_over) */
		}
	}
	um_ho_folding[um_ho_gate_of(map)]--;
	um_nreg_drop();
	absolutetime_to_nanoseconds(mach_absolute_time() - t0, &ns);
	os_atomic_max(&um_ho_ex[14], ns, relaxed);
	os_atomic_inc(&um_ho_ex[5], relaxed);
	os_atomic_add(&um_ho_ex[6], all, relaxed);
	os_atomic_add(&um_ho_ex[7], rest, relaxed);
}

/*
 * A callback of a limit or of its warning level: is it true without what was never touched? Stock's own memory may have brought the ledger over it.
 * Else the callback counts as not made, and stock's next look at the ledger makes it.
 */
static bool
um_ho_exact_over(task_t task, ledger_amount_t level)
{
	const ledger_t l = task->ledger;

	for (int k = 0; k < 2; k++) {
		ledger_amount_t bal = 0;
		bool slack = false;

		um_ho_slim(task->map);
		um_nreg_take();
		struct um_ho_acct *a = um_ho_acct(l, false);
		if (a != NULL && (a->fresh != 0 || a->rest != 0 || um_ho_folding[um_ho_gate_of(task->map)] != 0)) {
			a->t_count = 0;         /* an older count can be short of what was opened since */
			a = um_ho_count(l, UM_HO_C_LOOK);       /* never too low: what is not over by this one is not over */
			(void)um_ledger_balance_raw(l, task_ledgers.phys_footprint, true, &bal);
			if (a != NULL && bal - (ledger_amount_t)a->untouched > level) {
				a->t_count = 0;
				a = um_ho_count(l, UM_HO_C_LIMIT);
			}
			slack = a != NULL && a->untouched != 0;
			if (a != NULL && a->t_count == 0) {     /* the host did not answer: again in a second */
				um_nreg_drop();
				os_atomic_inc(&um_ho_ex[16], relaxed);
				um_ledger_callback_again(l);
				um_ho_recheck(task);
				return false;
			}
		}
		(void)um_ledger_balance_raw(l, task_ledgers.phys_footprint, true, &bal);
		bal -= slack ? (ledger_amount_t)a->untouched : 0;
		um_nreg_drop();
		if (bal > level) {
			return true;
		}
		um_ledger_callback_again(l);    /* then look once more: what came between the two looks may not be called back again */
		if (slack && k == 1) {
			um_ho_recheck(task);
		}
	}
	os_atomic_inc(&um_ho_ex[9], relaxed);
	return false;
}

/*
 * The VM limit of the calling task and its level: how much of want may be opened now: want, a page, or 0 and need says what first. At a level a task folds once.
 * From then on, till it is well below, it opens only the page of each fault, and that page is there when the fault ends (near), so it is never untouched
 * memory: the next fold has a reason only when something was given up. near also: what is opened passes the warning level.
 */
static uint64_t
um_ho_quantum(uint64_t want, struct um_ho_need *need, bool *near)
{
	const ledger_t l = current_task()->ledger;
	ledger_amount_t lim = 0, bal = 0;

	*near = false;
	if (um_hosted_exact == 0 || ledger_get_limit(l, task_ledgers.phys_footprint, &lim) != KERN_SUCCESS || lim <= 0 || lim == LEDGER_LIMIT_INFINITY) {
		return want;
	}
	um_nreg_take();
	struct um_ho_acct *a = um_ho_acct(l, false);
	const ledger_amount_t warn = UM_HO_WARN(lim);
	(void)um_ledger_balance_raw(l, task_ledgers.phys_footprint, false, &bal);
	if (a != NULL && a->cloned) {
		bal -= (ledger_amount_t)MIN(a->notown, (uint64_t)MAX(bal, 0));
	}
	const ledger_amount_t level = bal < warn ? warn : lim;
	if (a != NULL && a->small && bal < level / 100 * 60) {
		a->small = false;
	}
	const bool small = a != NULL && a->small, fresh = a != NULL && a->fresh != 0;
	um_nreg_drop();
	*near = bal + (ledger_amount_t)want > warn;
	if (bal > lim) {
		return want;                    /* over the limit already, and it does not kill. Just at the limit is not over: the next page is what passes it */
	}
	if (!small && bal + (ledger_amount_t)want <= level) {
		return want;
	}
	if (!small && fresh && !need->last) {
		need->why = UM_HO_NEED_FOLD;
		return 0;
	}
	*near = true;
	return PAGE_SIZE;                       /* the ledger passes the level with such a page, as in stock */
}

uint64_t
um_ho_ask(uint64_t want, struct um_ho_need *need, bool *near)
{
	return um_ho_quantum(want, need, near);
}

/* h's object locked, the page of a fault at va is open and can be written: make it be there. True when it is */
static bool
um_ho_fill(const struct um_nobj *h, pmap_t pmap, uint64_t va)
{
	const bool in = um_pmap_hosted_advise(pmap, va, va + PAGE_SIZE, h->pa, h->size, UM_HA_FILL) == 0;

	os_atomic_inc(&um_ho_ex[10], relaxed);
	os_atomic_add(&um_ho_ex[15], !in, relaxed);
	return in;
}

/* the end of a fault that opened memory near a limit. h's object locked; bytes were charged and not said to be untouched yet. fill: the page at va is not there */
void
um_ho_opened(struct um_nobj *h, pmap_t pmap, uint64_t va, uint64_t bytes, bool fill)
{
	if (fill && um_ho_fill(h, pmap, va)) {
		bytes -= MIN(bytes, PAGE_SIZE);
	}
	if (bytes != 0) {
		um_nreg_take();
		um_ho_untouched(h, um_ho_acct(pmap->ledger, false), bytes);
		um_nreg_drop();
	}
}

/* waits for the balloon by cause: number, sum and longest (ns), most bytes asked for; the longest ones */
extern uint64_t um_nb_st[18];           /* um_native.c: [3] pages grabbed, [5] passes that got too few, [6] passes */
struct um_ho_wlong {
	uint64_t ns, size, at_ms, free, cover, open, grabbed, passes, few;
	int      pid;
	uint32_t cause;
	char     name[17];
};
static uint64_t um_ho_wst[UM_HO_W_N][4];
static struct um_ho_wlong um_ho_wl[8];

static const char *
um_ho_myname(void)
{
	const void *bp = get_bsdtask_info(current_task());
	return bp != NULL ? proc_best_name((struct proc *)(uintptr_t)bp) : "-";
}

static void
um_ho_wait_note(const struct um_ho_wlong *w)
{
	uint64_t *const st = um_ho_wst[w->cause];
	uint32_t least = 0;

	um_nreg_take();
	st[0]++;
	st[1] += w->ns;
	st[2] = MAX(st[2], w->ns);
	st[3] = MAX(st[3], w->size);
	for (uint32_t i = 1; i < 8; i++) {
		if (um_ho_wl[i].ns < um_ho_wl[least].ns) {
			least = i;
		}
	}
	if (w->ns > um_ho_wl[least].ns) {
		um_ho_wl[least] = *w;
	}
	um_nreg_drop();
}

#if XNU_UM_TESTS
int um_hosted_waits_report(char *buf, size_t len);
int
um_hosted_waits_report(char *buf, size_t len)
{
	static const char *const cn[UM_HO_W_N] = { "fork", "step", "new", "other" };
	int n = scnprintf(buf, len, "cause n/sum_us/max_us/maxkb");

	um_nreg_take();
	for (uint32_t i = 0; i < UM_HO_W_N; i++) {
		n += scnprintf(buf + n, len - (size_t)n, " %s:%llu/%llu/%llu/%llu", cn[i], um_ho_wst[i][0], um_ho_wst[i][1] / 1000, um_ho_wst[i][2] / 1000, um_ho_wst[i][3] >> 10);
	}
	n += scnprintf(buf + n, len - (size_t)n, " grow:%u blocks", um_hosted_grow_kb);
	for (uint32_t i = 0; i < 12; i++) {
		n += scnprintf(buf + n, len - (size_t)n, "%c%llu", i == 0 ? ':' : '/', um_ho_gst[i]);
	}
	n += scnprintf(buf + n, len - (size_t)n, " holefault:%llu holemoved:%llu holepager:%llu halved:%llu piecesmax:%llu", um_ho_gst[12], um_ho_gst[13], um_ho_gst[14],
	    um_ho_gst[15], um_ho_gst[16]);
	n += scnprintf(buf + n, len - (size_t)n, " long us/kb/at_ms free/cover/open_mb grabbed/passes/few");
	for (uint32_t i = 0; i < 8 && um_ho_wl[i].ns != 0; i++) {
		const struct um_ho_wlong *w = &um_ho_wl[i];
		n += scnprintf(buf + n, len - (size_t)n, " %s:%d(%s):%llu/%llu/%llu:%llu/%llu/%llu:%llu/%llu/%llu", cn[w->cause], w->pid, w->name, w->ns / 1000, w->size >> 10,
		    w->at_ms, w->free >> 20, w->cover >> 20, w->open >> 20, w->grabbed, w->passes, w->few);
	}
	um_nreg_drop();
	return n;
}
#endif

int
um_ho_wait(uint64_t size, uint32_t cause)
{
	struct um_ho_wlong w = { .size = size, .cause = MIN(cause, UM_HO_W_OTHER) };
	const thread_t th = current_thread();
	const uint64_t t0 = mach_absolute_time();
	uint64_t ns = 0;
	int r = 0;

	if (um_hosted_exact == 0 || um_ho_by_use() || (th->options & TH_OPT_VMPRIV) != 0 || size > MAX(64ull << 20, ptoa_64(vm_page_free_count) + os_atomic_load(&um_nb_reserve, relaxed))) {
		return 0;                       /* a thread that makes memory free never waits here; and a large old range stays with XNU until there is room */
	}
	const bool touch = cause != UM_HO_W_FORK;
	if (touch && um_hosted_wait_ms == 0) {
		um_nreg_take();
		const bool ok = um_ho_covered(size);
		if (!ok) {
			um_ho_want = MAX(um_ho_want, size);
			um_nb_wake();
			um_ho_ex[17]++;
		}
		um_nreg_drop();
		return ok;
	}
	const uint64_t t1 = os_atomic_load(&um_ho_t_gaveup, relaxed);
	absolutetime_to_nanoseconds(t0 - MIN(t0, t1), &ns);
	if (!touch && t1 != 0 && ns < NSEC_PER_SEC) {     /* one has just waited its time out: stock's page for this one */
		um_nreg_take();
		const bool ok = um_ho_covered(size);
		um_nreg_drop();
		os_atomic_inc(&um_ho_ex[17], relaxed);
		return ok;
	}
	/* 5 s, however often it is woken: the balloon wakes all after each slice, and a large request takes many */
	uint64_t most;
	nanoseconds_to_absolutetime(touch ? um_hosted_wait_ms * NSEC_PER_MSEC : 5 * NSEC_PER_SEC, &most);
	for (int folds = 0; r == 0 && mach_absolute_time() - t0 < most;) {
		um_nreg_take();
		const struct um_ho_acct *a = um_ho_acct(current_task()->ledger, false);
		const bool ok = um_ho_covered(size), own = !ok && a != NULL && a->foldnow && folds < 50;
		if (own) {
			folds++;
			um_nreg_drop();
			um_ho_slim(current_task()->map);
			continue;
		}
		if (!ok) {
			um_ho_want = MAX(um_ho_want, size);
			if (w.at_ms == 0) {     /* as it was when the wait began */
				uint64_t at = 0;
				absolutetime_to_nanoseconds(t0, &at);
				w.at_ms = MAX(at / NSEC_PER_MSEC, 1);
				w.free = ptoa_64(vm_page_free_count);
				w.cover = um_ho_cover;
				w.open = um_ho_open_all();
				w.grabbed = um_nb_st[3];
				w.passes = um_nb_st[6];
				w.few = um_nb_st[5];
			}
			assert_wait_timeout((event_t)&um_ho_cover_ev, THREAD_INTERRUPTIBLE, touch ? MIN(um_hosted_wait_ms, 100) : 100, NSEC_PER_MSEC);
			um_nb_wake();
		}
		um_nreg_drop();
		if (ok) {
			r = 1;
		} else if (thread_block(THREAD_CONTINUE_NULL) == THREAD_INTERRUPTED) {
			os_atomic_inc(&um_ho_ex[4], relaxed);
			r = -1;
		}
	}
	absolutetime_to_nanoseconds(mach_absolute_time() - t0, &ns);
	os_atomic_inc(&um_ho_ex[0], relaxed);
	os_atomic_max(&um_ho_ex[1], ns, relaxed);
	os_atomic_add(&um_ho_ex[2], ns, relaxed);
	w.ns = ns;
	if (w.at_ms != 0) {
		w.pid = task_pid(current_task());
		w.grabbed = um_nb_st[3] - w.grabbed;
		w.passes = um_nb_st[6] - w.passes;
		w.few = um_nb_st[5] - w.few;
		strlcpy(w.name, um_ho_myname(), sizeof(w.name));
	}
	um_ho_wait_note(&w);
	if (r == 0 && touch) {
		os_atomic_inc(&um_ho_ex[17], relaxed);
	} else if (r == 0) {
		os_atomic_inc(&um_ho_ex[3], relaxed);
		os_atomic_store(&um_ho_t_gaveup, mach_absolute_time(), relaxed);
	}
	return r;
}

/* ---- the balloon thread ---- */
uint64_t
um_hosted_nb_want(void)
{
	static uint64_t keep, t_keep;
	uint64_t ns = 0;

	if (um_hosted_exact == 0 || !um_hosted_on || um_ho_by_use()) {
		return 0;
	}
	um_nreg_take();
	const uint64_t w = um_ho_want, open = um_ho_open_all();
	um_ho_want = 0;
	um_nreg_drop();
	absolutetime_to_nanoseconds(mach_absolute_time() - t_keep, &ns);
	if (w != 0) {
		keep = MAX(keep, w);
		t_keep = mach_absolute_time();
	} else if (ns > NSEC_PER_SEC) {
		keep = 0;
	}
	return atop_64(open + keep + ((uint64_t)um_hosted_ahead_mb << 20));
}

bool
um_hosted_nb_cover(uint64_t pages)
{
	if (um_hosted_exact == 0 || um_ho_by_use()) {
		return true;                    /* the balloon is for the window alone */
	}
	um_nreg_take();
	const uint64_t n = ptoa_64(pages);
	const uint64_t open = um_ho_open_all();
	const bool more = n > um_ho_cover, ok = n >= open;
	um_ho_cover = MAX(n, open);             /* never more than is there, so nothing new is opened till it grows */
	um_nreg_drop();
	if (more) {
		thread_wakeup((event_t)&um_ho_cover_ev);
	}
	return ok;
}

/* what is open and untouched, and what was given up, helps: every task folds when it next goes to user mode. Once a second at most */
void
um_hosted_nb_short(uint64_t missing)
{
	static uint64_t t;
	uint64_t ns = 0;
	task_t k;

	os_atomic_inc(&um_ho_ex[11], relaxed);
	absolutetime_to_nanoseconds(mach_absolute_time() - t, &ns);
	if (missing == 0 || um_hosted_exact == 0 || (t != 0 && ns < NSEC_PER_SEC)) {
		return;
	}
	t = mach_absolute_time();
	os_atomic_inc(&um_ho_ex[12], relaxed);
	thread_wakeup((event_t)&vm_page_free_wanted);   /* pageout, which stops at a target above what the balloon leaves */
	lck_mtx_lock(&tasks_threads_lock);
	queue_iterate(&tasks, k, task_t, tasks) {
		if (k == kernel_task || k->ledger == LEDGER_NULL) {
			continue;
		}
		um_nreg_take();
		struct um_ho_acct *a = um_ho_acct(k->ledger, false);
		const bool due = a != NULL && a->fresh != 0 && !a->foldnow;
		if (due) {
			a->foldnow = true;
		}
		um_nreg_drop();
		if (due) {
			um_task_check_ledger(k);
		}
	}
	lck_mtx_unlock(&tasks_threads_lock);
}

/*
 * The callback of a footprint limit, in ledger_ast (own thread, no locks): is it due? For a task with shared pages it is when two
 * counts of its own pages say so; then its memory is taken back, and the ledger is exact. Else the question comes again in a
 * second: stock calls back once each time a limit is passed. The warning below the limit is not given to such a task.
 */
bool
um_hosted_exceeded(bool critical)
{
	const task_t task = current_task();
	const struct um_ho_acct *a = task->ledger != LEDGER_NULL ? um_ho_acct(task->ledger, false) : NULL;
	ledger_amount_t lim = 0;

	if (a == NULL || (!a->cloned && um_hosted_present_mb == 0 && um_hosted_exact == 0) || current_map() != task->map || !um_ho_mine(vm_map_pmap(task->map)) ||
	    ledger_get_limit(task->ledger, task_ledgers.phys_footprint, &lim) != KERN_SUCCESS || lim <= 0) {
		return true;
	}
	if (a->cloned && um_hosted_exact != 0) {
		um_ho_slim(task->map);
		if (um_ho_over(task->ledger, critical ? lim : UM_HO_WARN(lim)) == 1) {
			return true;
		}
		os_atomic_inc(&um_ho_ex[9], relaxed);
		um_ledger_callback_again(task->ledger); /* the next charge asks again, and the timer: a write to a shared page makes no charge */
		um_ho_recheck(task);
		return false;
	}
	if (um_hosted_exact != 0) {
		return um_ho_exact_over(task, critical ? lim : UM_HO_WARN(lim));
	}
	if (!a->cloned) {                       /* um_hosted_ast just found the present bytes below the warning level; it looks again */
		um_ho_deny(task->ledger);
		if (um_ho_fatal(task)) {        /* the limit became one, or memory was granted, since: the bound is still in the ledger. At once */
			act_set_astledger(current_thread());
		} else {
			um_ho_recheck(task);
		}
		return false;
	}
	if (um_ho_over(task->ledger, lim) == 1) {
		um_nreg_take();
		struct um_ho_acct *d = um_ho_acct(task->ledger, false);
		if (d != NULL) {
			d->denied = false;      /* this one is made: the account closes below, and that must not ask for another */
		}
		um_nreg_drop();
		if (um_hosted_range(task->map, 0, ~0ull, UM_HO_LIMIT)) {
			um_ho_settle(task->map);
			return true;
		}
	}
	um_ho_deny(task->ledger);
	um_ho_recheck(task);
	return false;
}

/*
 * ledger_ast, before the callbacks of the limits (own thread, no locks, may sleep). When the balance is over the limit or its
 * warning level, take all of this task's memory back: check and switch are one step, a page touched meanwhile is taken with the
 * rest. true: the ledger is exact, or below all of them. false: could not be done; no callback now, the AST comes again.
 */
bool
um_hosted_ast(void)
{
	const task_t task = current_task();
	const vm_map_t map = task->map;
	const ledger_t l = task->ledger;
	ledger_amount_t lim = 0, bal = 0;

	if (um_hosted_all != 0 && l != LEDGER_NULL && map != VM_MAP_NULL && current_map() == map && um_ho_mine(vm_map_pmap(map))) {
		if (um_ho_acct(l, false) != NULL) {
			um_ho_settle(map);
		}
		um_hosted_sweep(map);
	} else if (um_hosted_all != 0 && map != VM_MAP_NULL && vm_map_pmap(map) != PMAP_NULL && um_pmap_ho_due(vm_map_pmap(map), true) != 0) {
		um_ho_due_again(vm_map_pmap(map));      /* not now, its map is another one just now: be told again */
	}
	if (l == LEDGER_NULL || map == VM_MAP_NULL || um_ho_acct(l, false) == NULL || current_map() != map || !um_ho_mine(vm_map_pmap(map))) {
		return true;
	}
	um_ho_settle(map);
	if (um_hosted_exact != 0) {
		const struct um_ho_acct *x = um_ho_acct(l, false);
		if (x != NULL && x->foldnow) {
			um_ho_slim(map);
		}
		um_nreg_take();
		struct um_ho_acct *const y = um_ho_acct(l, false);
		const bool look = y != NULL && y->again == 2;
		if (look) {                     /* the second is over: stock's callback once more, and the timer can be set again */
			y->again = 0;
			um_ledger_callback_again(l);
		}
		um_nreg_drop();
		return true;                    /* stock looks at the ledger now; when it calls back, um_hosted_exceeded folds and looks again */
	}
	if (ledger_get_limit(l, task_ledgers.phys_footprint, &lim) != KERN_SUCCESS || lim <= 0 || lim == LEDGER_LIMIT_INFINITY) {
		return true;
	}
	const ledger_amount_t warn = UM_HO_WARN(lim);
	(void)um_ledger_balance_raw(l, task_ledgers.phys_footprint, true, &bal);
	if (bal <= warn || um_ho_acct(l, false) == NULL) {
		return true;
	}
	um_nreg_take();
	struct um_ho_acct *a = um_ho_acct(l, false);
	const bool shares = a != NULL && a->cloned, look = shares && a->again == 2;
	if (look) {
		a->again = 0;
	}
	bool below = false;
	if (a != NULL && !shares && um_hosted_present_mb != 0) {
		/* the bound passed the level. Are the pages that are there below it? Then nothing is due; look again in a second */
		a->again = a->again == 2 ? 0 : a->again;
		if (a->denied) {                /* ask anew: stock's check follows and calls when the ledger, exact by then, is over */
			a->denied = false;
			um_ledger_callback_again(l);
		}
		a = um_ho_count(l, UM_HO_C_LIMIT);
		(void)um_ledger_balance_raw(l, task_ledgers.phys_footprint, true, &bal);
		below = a != NULL && bal - (ledger_amount_t)a->untouched <= warn;
		below = below && !um_ho_fatal(task);    /* a fatal limit: take it all back now, whatever is there of it */
		um_ho_fat[4] += um_ho_fatal(task);
		um_ho_m1[11] += below;
		um_ho_last[0] = (uint64_t)bal;
		um_ho_last[1] = (uint64_t)bal - (a != NULL ? a->untouched : 0);
		if (um_ho_first[0] != (uint64_t)task_pid(task)) {
			um_ho_first[0] = (uint64_t)task_pid(task);
			um_ho_first[1] = (uint64_t)bal;
			um_ho_first[2] = (uint64_t)bal - (a != NULL ? a->untouched : 0);
		}
	}
	um_nreg_drop();
	if (below) {
		um_ho_recheck(task);            /* the callback that stock may make now is refused */
		return true;
	}
	if (shares) {                           /* um_hosted_exceeded decides, when the callback comes */
		if (look && um_hosted_exceeded(true)) {
			um_ledger_callback_again(l);    /* the ledger is exact now: stock's check follows and calls, once */
		}
		return true;
	}
	os_atomic_inc(&um_ho_cs[5], relaxed);
	if (!um_hosted_range(map, 0, ~0ull, UM_HO_LIMIT)) {
		os_atomic_inc(&um_ho_cs[7], relaxed);
		act_set_astledger(current_thread());
		return false;
	}
	um_ho_settle(map);
	(void)um_ledger_balance_raw(l, task_ledgers.phys_footprint, true, &bal);
	if (bal <= warn) {
		os_atomic_inc(&um_ho_cs[6], relaxed);
	}
	return true;
}

static void
um_hosted_start(void)
{
	uint32_t ip = 0;

	if (!um_hosted_arg) {
		um_hosted_all = um_hosted_exact = 0;    /* parts of um_hosted=1 */
		return;
	}
	if (!PE_parse_boot_argn("um_inproc", &ip, sizeof(ip)) || ip == 0) {
		printf("xnu-um hosted: off (um_hosted=1 needs um_inproc=1)\n");
		return;
	}
	thread_call_setup_with_options(&um_ho_late_tc, um_ho_late_run, NULL, THREAD_CALL_PRIORITY_KERNEL, 0);
	um_ho_late_ready = true;
	thread_call_setup_with_options(&um_ho_pres_tc, um_ho_pres_run, NULL, THREAD_CALL_PRIORITY_KERNEL, THREAD_CALL_OPTIONS_ONCE);
	thread_call_setup_with_options(&um_ho_due_tc, um_ho_due_look, NULL, THREAD_CALL_PRIORITY_KERNEL, THREAD_CALL_OPTIONS_ONCE);
	os_atomic_store(&um_ho_due_ready, 1, release);
}
STARTUP(EARLY_BOOT, STARTUP_RANK_LAST, um_hosted_start);

/*
 * um_kb_enable, after its in-process part: the host calls of this mode, all from here. Host-owned memory needs the in-process mode
 * (um_ip_on), hosted_take and ip_self; without one of them it stays off, with one line in the log.
 */
void
um_hosted_enable(const struct um_slot_ops_b1 *ops)
{
	if (!um_hosted_arg) {
		return;
	}
	if (um_ip_on == 0 || ops == NULL || !UM_SLOT_OPS_HAS(ops, hosted_take) || !UM_SLOT_OPS_HAS(ops, ip_self)) {
		printf("xnu-um hosted: off, %s\n", um_ip_on == 0 ? "the in-process mode is off (um_inproc=1)" :
		    "the host has no hosted_take / ip_self");
		return;
	}
	um_hosted_take_op = ops->hosted_take;
	um_ip_self = ops->ip_self;
	um_hosted_lazy_op = UM_SLOT_OPS_HAS(ops, hosted_lazy) ? ops->hosted_lazy : NULL;
	um_hosted_advise_op = um_hosted_lazy_op != NULL ? ops->hosted_advise : NULL;
	um_hosted_present_op = UM_SLOT_OPS_HAS(ops, hosted_present) ? ops->hosted_present : NULL;
	um_hosted_fold_op = UM_SLOT_OPS_HAS(ops, hosted_fold) ? ops->hosted_fold : NULL;
	um_hosted_pages_op = UM_SLOT_OPS_HAS(ops, hosted_pages) ? ops->hosted_pages : NULL;
	um_hosted_anon_op = UM_SLOT_OPS_HAS(ops, hosted_anon) ? ops->hosted_anon : NULL;
	um_hosted_unshared_op = UM_SLOT_OPS_HAS(ops, hosted_unshared) ? ops->hosted_unshared : NULL;
	um_hosted_give_op = UM_SLOT_OPS_HAS(ops, hosted_give) ? ops->hosted_give : NULL;
	/* a clone shares pages, and the charging needs to know which */
	um_ip_clone_op = um_hosted_unshared_op != NULL ? ops->ip_as_clone : NULL;
	um_hosted_on = true;
	um_hosted_fork = um_hosted_fork_arg;
	printf("xnu-um hosted: on for \"%s\", the balloon is %u MiB ahead\n", um_hosted_name, um_hosted_ahead_mb);
}

static bool
um_ho_name_in(const char *l)
{
	void *bp = get_bsdtask_info(current_task());

	if (bp == NULL) {
		return false;
	}
	if (l[0] == '*') {
		return true;                    /* any program */
	}
	const char *n = proc_best_name((struct proc *)bp);
	const size_t nl = strnlen(n, 64);
	while (*l != 0) {
		const char *c = l;
		while (*c != 0 && *c != ',') {
			c++;
		}
		if ((size_t)(c - l) == nl && strncmp(l, n, nl) == 0) {
			return true;
		}
		l = *c != 0 ? c + 1 : c;
	}
	return false;
}

/* um_native_grant: may the current program get native memory (um_native.c)? */
bool
um_hosted_p1_ok(void)
{
#if XNU_UM_TESTS
	return um_p1_name[0] == 0 || um_ho_name_in(um_p1_name);
#else
	return true;
#endif
}

/* um_native_grant (map locked exclusive): a host-owned object for the new entry [va, va + size), or VM_OBJECT_NULL */
static vm_object_t um_ho_grant(pmap_t pmap, vm_map_serial_t serial, uint64_t va, uint64_t size, vm_prot_t prot, vm_prot_t maxprot, int alias);
vm_object_t
um_hosted_grant(pmap_t pmap, vm_map_serial_t serial, uint64_t va, uint64_t size, vm_prot_t prot, vm_prot_t maxprot, int alias)
{
	const vm_object_t o = um_ho_grant(pmap, serial, va, size, prot, maxprot, alias);

	if (um_ho_zone(alias)) {
		os_atomic_inc(&um_ho_m1[o != VM_OBJECT_NULL ? 13 : 14], relaxed);
	}
	return o;
}

static vm_object_t
um_ho_grant(pmap_t pmap, vm_map_serial_t serial, uint64_t va, uint64_t size, vm_prot_t prot, vm_prot_t maxprot, int alias)
{
	const vm_prot_t rw = VM_PROT_READ | VM_PROT_WRITE;
	const vm_map_t map = current_task()->map;
	struct um_nobj *h;

	if (!um_hosted_on || pmap == PMAP_NULL || map == VM_MAP_NULL || current_map() != map || vm_map_pmap(map) != pmap || pmap == kernel_pmap ||
	    size == 0 || (size & PAGE_MASK) != 0 || (prot & VM_PROT_ALL) != rw || (maxprot & rw) != rw ||
	    map->mapped_in_other_pmaps ||
	    (alias != 0 && !um_ho_by_use() && !um_hosted_zone_ok(alias, size, prot, maxprot)) ||
	    !um_ho_name_in(um_hosted_name)) {
		return VM_OBJECT_NULL;
	}
	const bool made = um_ho_by_use() && um_hosted_all != 0;
	if (made) {                         /* near a limit first touches open it (um_hosted_touch) */
		struct um_ho_need n = { .last = true };
		bool near = false;
		if (!um_ho_can_adopt(map)) {
			return VM_OBJECT_NULL;
		}
		if (um_ho_quantum(size, &n, &near) != size || near) {
			os_atomic_inc(&um_ho_us[2], relaxed);
			return VM_OBJECT_NULL;
		}
	} else if (um_hosted_exact != 0 && um_hosted_all != 0) {
		return VM_OBJECT_NULL;      /* nothing is open before the first touch (um_hosted_touch) */
	} else if (!um_ho_vm_room(size)) {
		os_atomic_inc(&um_ho_st[1], relaxed);
		return VM_OBJECT_NULL;
	}
	if (um_ho_near_limit(size)) {
		os_atomic_inc(&um_ho_cs[4], relaxed);
		return VM_OBJECT_NULL;
	}
	h = kalloc_type(struct um_nobj, Z_WAITOK | Z_ZERO | Z_NOFAIL);
	h->pmap = pmap;
	h->kind = &um_kind_hosted;
	h->va = va;
	h->size = size;
	h->pa = os_atomic_add_orig(&um_ho_next, size, relaxed);
	const vm_object_t object = vm_object_allocate(size, serial);
	h->object = object;
	/*
	 * The object stays locked until its memory is mapped, so a conversion that finds it on the list waits for that. And no grant
	 * while a caller that converts first is at work (um_hosted_begin): what it converted cannot come back behind its back.
	 */
	vm_object_lock(object);
	if (um_ho_zone(alias) && um_hosted_nocow(alias)) {      /* not the LARGE ones: stock leaves those copy-on-write */
		/* the marks vm_map_enter gives such an object, from the start: whatever happens to its pages, for the VM it is the stock object */
		object->copy_strategy = malloc_no_cow_except_fork ? MEMORY_OBJECT_COPY_DELAY_FORK : MEMORY_OBJECT_COPY_NONE;
		VM_OBJECT_SET_TRUE_SHARE(object, malloc_no_cow_except_fork != 0);
	}
	um_nreg_take();
	const bool gated = um_ho_gate[um_ho_gate_of(map)] != 0;
	if (gated || !um_ho_charge(h, h->size, h->size)) {
		um_nreg_drop();
		os_atomic_inc(gated ? &um_ho_st[10] : &um_ho_cs[9], relaxed);
		vm_object_unlock(object);
		vm_object_deallocate(object);
		kfree_type(struct um_nobj, h);
		return VM_OBJECT_NULL;
	}
	um_nreg_add_locked(h, alias);
	os_atomic_inc(&um_ho_n, relaxed);
	um_nreg_drop();
	object->um_native = TRUE;
	const uint64_t live = os_atomic_add(&um_ho_live, size, relaxed);
	os_atomic_max(&um_ho_peak, live, relaxed);
	const kern_return_t mkr = um_pmap_hosted_map(pmap, va, size, h->pa, prot, false);
	if (mkr != KERN_SUCCESS) {
		os_atomic_inc(&um_ho_st[2], relaxed);
		um_ho_forget(h, object, false);         /* a stock object again */
		vm_object_unlock(object);
		vm_object_deallocate(object);
		return VM_OBJECT_NULL;
	}
	vm_object_unlock(object);
	os_atomic_inc(&um_ho_st[0], relaxed);
	os_atomic_add(&um_ho_us[0], made, relaxed);
	os_atomic_add(&um_ho_us[1], made ? size : 0, relaxed);
	return object;
}

extern uint32_t um_ho_marks;

/* the object is a stock one from here on, or gone (object locked exclusive). owed: its pages are not mapped yet, the bound stays */
static void
um_ho_forget(struct um_nobj *h, vm_object_t object, bool owed)
{
	const uint64_t size = h->size;

	um_nreg_take();
	const pmap_t pmap = h->pmap;
	um_ho_unpend(h);
	um_nreg_del_locked(h);
	os_atomic_sub(&um_ho_marks, h->loose, relaxed);
	h->loose = 0;
	os_atomic_dec(&um_ho_n, relaxed);
	owed = owed && h->charge != 0;
	if (owed) {
		h->pmap = pmap;
		h->object = object;             /* referenced until um_ho_settle has mapped its pages */
		vm_object_reference_locked(object);
		h->tag = 0;
		h->next = um_ho_owed;
		um_ho_owed = h;
		os_atomic_inc(&um_ho_owed_n, relaxed);
		um_ho_open_max();
	} else if (pmap != PMAP_NULL) {
		um_ho_uncharge(h, pmap, h->charge);
	}
	um_nreg_drop();
	object->um_native = FALSE;
	os_atomic_sub(&um_ho_live, size, relaxed);
	if (owed) {
		if (um_ho_mine(pmap)) {
			act_set_astledger(current_thread());    /* the owner's own thread, on its way back to user mode */
		} else {
			um_ho_late_note(pmap, true);            /* another's: its call settles at its end; if it does not, the late pass does */
		}
	} else {
		kfree_type(struct um_nobj, h);
	}
}

/*
 * Only the owning task converts. Its task map, not current_map(): vm_map_switch changes that one. Its thread may run
 * on a CPU of another host process just now; the owner's helper then does the copy.
 */
static bool
um_ho_mine(pmap_t pmap)
{
	const vm_map_t map = current_task()->map;

	return pmap != PMAP_NULL && map != VM_MAP_NULL && vm_map_pmap(map) == pmap;
}

/*
 * object locked exclusive, and it stays locked. 1: every page of h's object is in the object now and h is gone. 0: no free pages;
 * what was moved so far is moved, the rest is still at its place, and the call can be repeated. -1: another task's and not allowed, or
 * the host refused: same state as 0, but repeating does not help; the caller reports a memory error. 2, only when pause is set: the
 * lock has been held for UM_HO_HOLD_US; same state as 0, the caller lets go of it and comes again. A range that is partly moved is
 * consistent: each page is in the object or at its place, and a fault on one that is still there moves the rest.
 */
#define UM_HO_HOLD_US 200
static int um_ho_move(struct um_nobj *h, vm_object_t object, uint64_t off0, uint64_t size0, int why, bool pause);
static uint64_t um_ho_prep_max;         /* longest time to settle the advice and get the pages of one step, ns */
extern uint64_t um_hosted_take_wait;
static int
um_ho_convert(struct um_nobj *h, vm_object_t object, int why, bool pause)
{
	return um_ho_move(h, object, 0, h->size, why, pause);
}

/*
 * um_ho_convert for the pages of [off, off + size) only, by a fault. When not all of h: h stays until its last piece goes; the pages
 * that were touched stay in its bound until the thread has mapped them on its way to user mode (um_ho_settle_parts). off and size in whole pages
 */
static int
um_ho_move(struct um_nobj *h, vm_object_t object, uint64_t off0, uint64_t size0, int why, bool pause)
{
	const bool all = size0 == h->size;
	uint64_t va, rpa, len, pa[UM_HOSTED_TAKE];
	vm_page_t m[UM_HOSTED_TAKE];
	const uint64_t t0 = mach_absolute_time();
	uint64_t ns = 0;
	uint32_t gone = 0;
	bool moved = false, zero;

	vm_object_lock_assert_exclusive(object);
	while (um_pmap_hosted_next_z(h->pmap, h->va + off0, h->va + off0 + size0, h->pa, h->size, &va, &rpa, &len, &zero)) {
		if (zero) {                     /* nothing in it, and no charge: stock fills with zeros */
			if (!um_pmap_hosted_zdrop(h->pmap, va, len)) {
				os_atomic_inc(&um_ho_st[5], relaxed);
				return 0;
			}
			continue;
		}
		const uint32_t n = (uint32_t)MIN(len >> PAGE_SHIFT, (uint64_t)UM_HOSTED_TAKE);
		uint32_t got = 0, present = 0;

		absolutetime_to_nanoseconds(mach_absolute_time() - t0, &ns);
		if (pause && moved && ns > UM_HO_HOLD_US * NSEC_PER_USEC) {
			os_atomic_max(&um_ho_st[14], ns, relaxed);
			os_atomic_inc(&um_ho_paused, relaxed);
			return 2;
		}
		const uint64_t tp = mach_absolute_time();
		um_ho_settle_free(h->pmap, va, rpa, (uint64_t)n << PAGE_SHIFT);
		while (got < n && (m[got] = vm_page_grab_options(VM_PAGE_GRAB_NOPAGEWAIT)) != VM_PAGE_NULL) {
			pa[got] = ptoa_64(VM_PAGE_GET_PHYS_PAGE(m[got]));
			got++;
		}
		if (got < n) {
			while (got > 0) {
				vm_page_free_unlocked(m[--got]);
			}
			os_atomic_inc(&um_ho_st[5], relaxed);
			return 0;
		}
		absolutetime_to_nanoseconds(mach_absolute_time() - tp, &ns);
		os_atomic_max(&um_ho_prep_max, ns, relaxed);
		os_atomic_store(&h->fly, (uint64_t)n << PAGE_SHIFT, release);
		kern_return_t kr = um_pmap_hosted_take(h->pmap, va, rpa, (uint64_t)n << PAGE_SHIFT, pa, &present);
		if (kr != KERN_SUCCESS) {
			os_atomic_store(&h->fly, 0, release);
		}
		if (kr == KERN_RESOURCE_SHORTAGE || kr == KERN_FAILURE) {
			/* no room to split its record / not allowed, or a failed host call; nothing has changed */
			while (got > 0) {
				vm_page_free_unlocked(m[--got]);
			}
			os_atomic_inc(&um_ho_st[kr == KERN_FAILURE ? 15 : 5], relaxed);
			return kr == KERN_FAILURE ? -1 : 0;
		}
		if (kr == KERN_INVALID_ADDRESS) {
			/* another thread unmapped it since um_pmap_hosted_next (vm_map_delete does not take the object lock): look again. This
			   ends: each time at least one page of the range is gone for good, and no page of it ever comes back */
			os_atomic_max(&um_ho_gone_max, ++gone, relaxed);
			while (got > 0) {
				vm_page_free_unlocked(m[--got]);
			}
			continue;
		}
		if (kr != KERN_SUCCESS) {
			panic("xnu-um hosted: taking %u pages back failed: %d", n, kr);
		}
		gone = 0;
		moved = true;
		if (!all) {
			/* pages that were never touched are not charged any more; the others are until um_ho_settle_parts has mapped them */
			const uint64_t b = (uint64_t)__builtin_popcount(present) << PAGE_SHIFT, o = rpa - h->pa;
			um_nreg_take();
			um_ho_uncharge(h, h->pmap, ((uint64_t)n << PAGE_SHIFT) - b);
			if (b != 0) {
				um_ho_pend_n += h->mhi == 0;
				um_ho_open_max();
				h->mlo = h->mhi == 0 ? o : MIN(h->mlo, o);
				h->mhi = MAX(h->mhi, o + ((uint64_t)n << PAGE_SHIFT));
				h->mnew += b;
				h->moved += b;
				if (um_ho_mine(h->pmap)) {
					act_set_astledger(current_thread());
				}
			}
			um_nreg_drop();
			if (b != 0 && !um_ho_mine(h->pmap)) {
				um_ho_late_note(h->pmap, true);
			}
		}
		for (uint32_t i = 0; i < n; i++) {
			const vm_object_offset_t off = rpa - h->pa + ((uint64_t)i << PAGE_SHIFT);
			if (!(present & (1u << i))) {
				vm_page_free_unlocked(m[i]);
				os_atomic_inc(&um_ho_st[4], relaxed);
				continue;
			}
			if (vm_page_lookup(object, off) != VM_PAGE_NULL) {
				panic("xnu-um hosted: page %#llx of an object has two homes", off);
			}
			vm_page_insert(m[i], object, off);
			m[i]->vmp_dirty = TRUE;
			vm_page_wakeup_done(object, m[i]);
			vm_page_lockspin_queues();
			vm_page_activate(m[i]);
			vm_page_unlock_queues();
			os_atomic_inc(&um_ho_st[3], relaxed);
			os_atomic_inc(&um_ho_whyp[why][0], relaxed);
			os_atomic_add(&um_ho_whyp[why][1], (uint64_t)um_ho_zone(h->tag & 0xff), relaxed);
			h->moved += all ? PAGE_SIZE : 0;
			os_atomic_inc(&um_ho_moves, relaxed);
		}
		os_atomic_store(&h->fly, 0, release);
	}
	absolutetime_to_nanoseconds(mach_absolute_time() - t0, &ns);
	os_atomic_max(pause ? &um_ho_st[14] : &um_ho_whole_max, ns, relaxed);
	os_atomic_inc(&um_ho_why[why], relaxed);
	if (um_hosted_all != 0) {
		um_ho_due_again(h->pmap);
	}
	if (!all && um_pmap_hosted_next(h->pmap, h->va, h->va + h->size, h->pa, h->size, &va, &rpa, &len)) {
		if (moved) {
			os_atomic_inc(&um_ho_parts, relaxed);
			if (++h->parts >= UM_HO_PARTS && !h->whole) {
				um_nreg_take();
				h->whole = true;
				um_ho_pend_n++;
				um_nreg_drop();
				if (um_ho_mine(h->pmap)) {
					act_set_astledger(current_thread());
				}
			}
		}
		return 1;
	}
	um_ho_forget(h, object, h->moved != 0);
	return 1;
}

/*
 * Around a map call that may make a second reference to memory of [start, end), no VM locks held: begin converts what is there and
 * keeps new grants away until end. 0: nothing to do, > 0: call end with it afterwards, -1: host-owned memory in the range could not be converted;
 * the caller fails the map call with a memory error, so no second reference comes to exist.
 */
extern int proc_selfpid(void);
static uint64_t um_ho_ci[6][2];         /* copyin calls by size (<= 4, 16, 32, 128 KiB, 1 MiB, more): all, those that converted something */
#if XNU_UM_TESTS
/* accesses to host-owned memory that were answered with an error: who, whose, why, call chain */
#define UM_HO_RFN 40
static struct um_ho_rf { char name[33]; char kind; int8_t why; int32_t pid, own; uint32_t n; uint64_t first, last, len; uintptr_t bt[8]; } um_ho_rf[UM_HO_RFN];
static uint32_t um_ho_rfn, um_ho_rflost;
static LCK_SPIN_DECLARE(um_ho_rf_lock, &um_ho_grp);
static void __attribute__((noinline))
um_ho_rf_note(char kind, int why, int32_t own, uint64_t len)
{
	uintptr_t bt[10] = { };
	void *bp = get_bsdtask_info(current_task());
	const char *nm = bp != NULL ? proc_best_name((struct proc *)bp) : "kernel";
	const int32_t pid = bp != NULL ? proc_selfpid() : 0;
	const uint64_t now = mach_absolute_time();
	uint32_t i;

	if (kind == 'l' || kind == 'c' || kind == 'f') {
		/* never expected: a boot with this line is void */
		static uint32_t said;
		if (os_atomic_inc_orig(&said, relaxed) < 20) {
			printf("xnu-um hosted: OWN MEMORY ERROR (%c, reason %d) in %s pid %d\n", kind, why, nm, pid);
		}
	}
	(void)backtrace(bt, 10, NULL, NULL);
	lck_spin_lock(&um_ho_rf_lock);
	for (i = 0; i < um_ho_rfn; i++) {
		if (um_ho_rf[i].kind == kind && um_ho_rf[i].why == why && um_ho_rf[i].pid == pid && um_ho_rf[i].own == own &&
		    memcmp(um_ho_rf[i].bt, &bt[2], sizeof(um_ho_rf[i].bt)) == 0) {
			break;
		}
	}
	if (i < UM_HO_RFN) {
		struct um_ho_rf *r = &um_ho_rf[i];
		if (i == um_ho_rfn) {
			um_ho_rfn++;
			strlcpy(r->name, nm, sizeof(r->name));
			r->kind = kind;
			r->why = (int8_t)why;
			r->pid = pid;
			r->own = own;
			r->first = now;
			memcpy(r->bt, &bt[2], sizeof(r->bt));
		}
		r->n++;
		r->last = now;
		r->len = len;
	} else {
		um_ho_rflost++;
	}
	lck_spin_unlock(&um_ho_rf_lock);
}
#else
/* an access to host-owned memory answered with an error: the log has the ones that are never expected */
static void
um_ho_rf_note(char kind, int why, int32_t own, uint64_t len)
{
	static uint32_t said;

	(void)own;
	(void)len;
	if ((kind == 'l' || kind == 'c' || kind == 'f') && os_atomic_inc_orig(&said, relaxed) < 20) {
		void *bp = get_bsdtask_info(current_task());
		printf("xnu-um hosted: OWN MEMORY ERROR (%c, reason %d) in %s pid %d\n", kind, why,
		    bp != NULL ? proc_best_name((struct proc *)bp) : "kernel", bp != NULL ? proc_selfpid() : 0);
	}
}
#endif

uint32_t um_ho_marks;                  /* marks in force: 0 when no call is under way */
static uint64_t um_ho_loose[3];        /* [0] marks set, [1] objects converted by a deletion, [2] could not be converted: must be 0 */

/* mark (+1) or unmark (-1) the host-owned objects of pmap with an address in [start, end). None is added meanwhile: the gate is up */
static void
um_ho_mark(pmap_t pmap, uint64_t start, uint64_t end, int by)
{
	um_nreg_take();
	for (struct um_nobj *h = um_nreg_of_pmap(pmap); h != NULL; h = h->pnext) {
		if (h->kind == &um_kind_hosted && h->pmap == pmap && h->va < end && start < h->va + h->size && (by > 0 || h->loose != 0)) {
			h->loose += (uint32_t)by;
			os_atomic_add(&um_ho_marks, (uint32_t)by, relaxed);
			if (by > 0) {
				os_atomic_inc(&um_ho_loose[0], relaxed);
			}
		}
	}
	um_nreg_drop();
}

#if XNU_UM_TESTS
int um_hosted_look = 1; /* 2: every look says no, so stock always meets memory that is not converted; 3, 4: with delays */
#else
#define um_hosted_look 1
#endif
/* [0] calls that moved nothing after the look, [1] stock did them all the same (the entry changed; the pages came through the fault or
   sharing hooks), [2] they ended with a memory error, which is not an answer about protection: must be 0, [3] as [0], shared remaps, [4] writes stock may do up to the entry that is not writable */
uint64_t um_ho_flt[5];

int
um_hosted_begin(vm_map_t map, uint64_t start, uint64_t end, int why, uint32_t need)
{
	bool other = false, any = false;
	int32_t own = 0;

	if (__probable(!um_hosted_on) || map == VM_MAP_NULL || map == kernel_map) {
		return 0;
	}
	const pmap_t pmap = vm_map_pmap(map);
	if (why == UM_HO_FORK && um_ho_by_use()) {
		um_ho_slim(map);                /* what was never touched is not looked at page by page */
	}
	um_nreg_take();
	for (struct um_nobj *h = um_nreg_of_pmap(pmap); h != NULL && !any; h = h->pnext) {
		any = h->kind == &um_kind_hosted && h->pmap == pmap && h->va < end && start < h->va + h->size;
		own = any ? h->pid : own;
	}
	other = any && !um_ho_mine(pmap);
	if (!other || um_hosted_other) {
		um_ho_gate[um_ho_gate_of(map)]++;
	}
	um_nreg_drop();
	const bool asked = any && need != 0 && um_hosted_look && (!other || um_hosted_other);
	const int lk = !asked ? 1 : um_ho_look(map, start, end, need);
	if (asked && (um_hosted_look == 2 || um_hosted_look == 4 || lk <= 0)) {
		/*
		 * Stock may still do it (the entry changes) or a part of it, and then its copy refers to the object while the pages are in the
		 * process. Until the call has ended a deletion moves them first (um_hosted_keep). Marked before stock looks an entry up: a
		 * deletion that did not see the mark has the entry locked for good, so stock does not find it any more.
		 */
		um_ho_mark(pmap, start, end, 1);
		os_atomic_inc(&um_ho_flt[(need & UM_HN_SHARE) ? 3 : lk < 0 && (need & UM_HN_PART) ? 4 : 0], relaxed);
		if (um_hosted_look >= 3) {
			delay(300);     /* test 3, 4: time for the owner to change something */
		}
		return (1 + (int)um_ho_gate_of(map)) | UM_HB_ASIS;      /* no new grants until the end, as for the others */
	}
	if (any && need != 0 && um_hosted_look == 3) {
		delay(300);
	}
	if (other && um_hosted_other) {
		/*
		 * Another task's. Only its place changes, from the process to the object of the same entry; whether the caller may have it is
		 * asked by the stock call that follows. Its pages are mapped and charged to it again here: it may never run.
		 */
		const uint64_t t0 = mach_absolute_time();
		uint64_t ns = 0;
		os_atomic_inc(&um_ho_oth[3], relaxed);
		if (um_hosted_range(map, start, end, why)) {
			um_ho_settle_other(map);
			absolutetime_to_nanoseconds(mach_absolute_time() - t0, &ns);
			os_atomic_inc(&um_ho_oth[0], relaxed);
			os_atomic_max(&um_ho_oth[2], ns, relaxed);
			return 1 + (int)um_ho_gate_of(map);
		}
		um_hosted_end(1 + (int)um_ho_gate_of(map));
	}
	if (other) {
		os_atomic_inc(&um_ho_st[11], relaxed);
		um_ho_rf_note('r', why, own, end - start);      /* refused: another task's */
		return -1;
	}
	const uint64_t cl = end - start;
	const int cb = cl <= 4096 ? 0 : cl <= 16384 ? 1 : cl <= 32768 ? 2 : cl <= 131072 ? 3 : cl <= 1048576 ? 4 : 5;
	const uint64_t c0 = os_atomic_load(&um_ho_moves, relaxed);
	const bool cok = um_hosted_range(map, start, end, why);
	if (why == UM_HO_COPYIN) {
		os_atomic_inc(&um_ho_ci[cb][0], relaxed);
		if (os_atomic_load(&um_ho_moves, relaxed) != c0) {
			os_atomic_inc(&um_ho_ci[cb][1], relaxed);
		}
	}
	if (!cok) {
		um_ho_rf_note('c', why, proc_selfpid(), cl);    /* own, could not be converted */
		um_hosted_end(1 + (int)um_ho_gate_of(map));
		return -1;
	}
	return 1 + (int)um_ho_gate_of(map);
}

int
um_hosted_gate(vm_map_t map)
{
	um_nreg_take();
	um_ho_gate[um_ho_gate_of(map)]++;
	um_nreg_drop();
	return 1 + (int)um_ho_gate_of(map);
}

/* um_nreg_lock held: is a gate of map up? Then nothing of it may be handed over to the host */
bool
um_hosted_gated_locked(vm_map_t map)
{
	return um_ho_gate[um_ho_gate_of(map)] != 0;
}

void
um_hosted_end_kr(int begun, int why, kern_return_t kr, vm_map_t map, uint64_t start, uint64_t end)
{
	if (begun > 0 && (begun & UM_HB_ASIS)) {
		begun &= ~UM_HB_ASIS;
		if (um_hosted_look == 4) {
			delay(300);
		}
		/* it was done: what a copy may refer to becomes stock memory now, and the mark goes with the record. Else no reference is left */
		if (kr != KERN_SUCCESS) {
			um_ho_mark(vm_map_pmap(map), start, end, -1);
			if (!um_ho_mine(vm_map_pmap(map))) {
				um_ho_settle_other(map); /* a part was done first: its pages are the owner's by page now, not twice */
			}
		} else if (um_hosted_range(map, start, end, why)) {
			if (!um_ho_mine(vm_map_pmap(map))) {
				um_ho_settle_other(map);
			}
		} else {
			os_atomic_inc(&um_ho_loose[2], relaxed);        /* the mark stays: a deletion tries again */
			um_ho_rf_note('c', why, 0, end - start);
		}
		if (kr == KERN_SUCCESS) {
			os_atomic_inc(&um_ho_flt[1], relaxed);
		} else if (kr == KERN_MEMORY_FAILURE || kr == KERN_MEMORY_ERROR) {
			os_atomic_inc(&um_ho_flt[2], relaxed);
			um_ho_rf_note('f', why, 0, 0);
		}
	}
	um_hosted_end(begun);
}

void
um_hosted_end(int begun)
{
	if (begun > 0) {
		um_nreg_take();
		um_ho_gate[begun - 1]--;
		um_nreg_drop();
	}
}

static bool um_ho_range(vm_map_t map, uint64_t start, uint64_t end, int why);
extern uint64_t um_hosted_far;
#if XNU_UM_TESTS
/* by program: conversions asked for by its calls or faults, by reason, with the time its thread spent in them */
static const char *const um_ho_wn[UM_HO_NWHY + 1] = { "fork", "copyin", "remap", "extract", "wire", "protect", "inherit", "purge", "advice",
	                                              "overwrite", "move", "upl", "fault", "shared", "limit", "piece" };
struct um_ho_whos { char name[33]; uint32_t n[UM_HO_NWHY + 1]; uint64_t ns[UM_HO_NWHY + 1], max[UM_HO_NWHY + 1]; };
static struct um_ho_whos um_ho_who[64];
static LCK_SPIN_DECLARE(um_ho_who_lock, &um_ho_grp);

static void
um_ho_who_add(int why, uint64_t ns)
{
	void *bp = get_bsdtask_info(current_task());
	const char *n = bp != NULL ? proc_best_name((struct proc *)bp) : "kernel";

	if (why < 0 || why > UM_HO_NWHY) {
		return;
	}
	lck_spin_lock(&um_ho_who_lock);
	for (int i = 0; i < 64; i++) {
		struct um_ho_whos *w = &um_ho_who[i];
		if (w->name[0] == 0) {
			strlcpy(w->name, n, sizeof(w->name));
		}
		if (strncmp(w->name, n, sizeof(w->name) - 1) == 0) {
			w->n[why]++;
			w->ns[why] += ns;
			w->max[why] = MAX(w->max[why], ns);
			break;
		}
	}
	lck_spin_unlock(&um_ho_who_lock);
}

int um_ho_rf_str(char *buf, size_t sz);
int um_hosted_tvcpu;
uint32_t um_hosted_tvcpu_n;
int
um_ho_rf_str(char *buf, size_t sz)
{
	uint64_t ns = 0;
	int n = scnprintf(buf, sz, "copyin KiB all/converted 4:%llu/%llu 16:%llu/%llu 32:%llu/%llu 128:%llu/%llu 1024:%llu/%llu more:%llu/%llu lost %u far %llu tvcpu %u other %llu/%llu faults %llu longest_us %llu look: as is %llu, done %llu, memory error %llu, shared remaps %llu, partly allowed writes %llu, marks set %llu kept %llu lost %llu now %u; foreign settling: calls %llu avg_ns %llu longest_us %llu, late: noted %llu done %llu again %llu passes %llu, open now %u most %llu, no account %llu, grants without a free account %llu", um_ho_ci[0][0], um_ho_ci[0][1],
	    um_ho_ci[1][0], um_ho_ci[1][1], um_ho_ci[2][0], um_ho_ci[2][1], um_ho_ci[3][0], um_ho_ci[3][1], um_ho_ci[4][0], um_ho_ci[4][1], um_ho_ci[5][0],
	    um_ho_ci[5][1], um_ho_rflost, um_hosted_far, um_hosted_tvcpu_n, um_ho_oth[0], um_ho_oth[3], um_ho_oth[1], um_ho_oth[2] / 1000, um_ho_flt[0], um_ho_flt[1], um_ho_flt[2], um_ho_flt[3], um_ho_flt[4], um_ho_loose[0], um_ho_loose[1], um_ho_loose[2], um_ho_marks,
	    um_ho_lt[4], um_ho_lt[5] / MAX(um_ho_lt[4], 1ull), um_ho_lt[6] / 1000, um_ho_lt[0], um_ho_lt[1], um_ho_lt[2], um_ho_lt[7], um_ho_owed_n + um_ho_pend_n, um_ho_lt[3], um_ho_lt[8], um_ho_cs[9]);
	for (uint32_t i = 0; i < um_ho_rfn && n < (int)sz - 400; i++) {
		const struct um_ho_rf *r = &um_ho_rf[i];
		uint64_t f = 0;
		absolutetime_to_nanoseconds(r->first, &f);
		absolutetime_to_nanoseconds(r->last, &ns);
		n += scnprintf(buf + n, sz - (size_t)n, "\n@@RF %c %s by %s pid %d of pid %d n %u at %llu..%llu ms len %llu :%lx,%lx,%lx,%lx,%lx,%lx,%lx,%lx", r->kind,
		    r->why >= 0 && r->why <= UM_HO_NWHY ? um_ho_wn[r->why] : "?", r->name, r->pid, r->own, r->n, f / 1000000, ns / 1000000, r->len, r->bt[0], r->bt[1],
		    r->bt[2], r->bt[3], r->bt[4], r->bt[5], r->bt[6], r->bt[7]);
	}
	return n;
}

int
um_hosted_who_str(char *buf, size_t sz)
{
	int n = scnprintf(buf, sz, "reason=n/total_us/longest_us");

	for (int i = 0; i < 64 && um_ho_who[i].name[0] != 0 && n < (int)sz - 400; i++) {
		n += scnprintf(buf + n, sz - (size_t)n, "\n@@HW %s", um_ho_who[i].name);
		for (int k = 0; k <= UM_HO_NWHY; k++) {
			if (um_ho_who[i].n[k] != 0) {
				n += scnprintf(buf + n, sz - (size_t)n, " %s=%u/%llu/%llu", um_ho_wn[k], um_ho_who[i].n[k], um_ho_who[i].ns[k] / 1000, um_ho_who[i].max[k] / 1000);
			}
		}
	}
	return n;
}

/* who takes ranges back. Pages: what the object has when the range is XNU's (whole ranges), or what one fault moved */
#define UM_HO_CVN 160
static struct um_ho_cv { int8_t why; uint8_t cb; uint32_t n; uint64_t pages, zpages; uintptr_t bt[8]; } um_ho_cv[UM_HO_CVN];
static uint32_t um_ho_cvn;
static uint64_t um_ho_cvlost[2];
static LCK_SPIN_DECLARE(um_ho_cv_lock, &um_ho_grp);
static void __attribute__((noinline))
um_ho_cv_note(int why, uint64_t len, uint64_t pages, bool zone)
{
	const uint8_t cb = len <= 16384 ? 0 : len <= 32768 ? 1 : len <= 131072 ? 2 : len <= 262144 ? 3 : len <= 1048576 ? 4 : 5;
	uintptr_t bt[10] = { };
	uint32_t i;

	(void)backtrace(bt, 10, NULL, NULL);
	lck_spin_lock(&um_ho_cv_lock);
	for (i = 0; i < um_ho_cvn; i++) {
		if (um_ho_cv[i].why == why && um_ho_cv[i].cb == cb && memcmp(um_ho_cv[i].bt, &bt[2], sizeof(um_ho_cv[i].bt)) == 0) {
			break;
		}
	}
	if (i < UM_HO_CVN) {
		struct um_ho_cv *r = &um_ho_cv[i];
		if (i == um_ho_cvn) {
			um_ho_cvn++;
			r->why = (int8_t)why;
			r->cb = cb;
			memcpy(r->bt, &bt[2], sizeof(r->bt));
		}
		r->n++;
		r->pages += pages;
		r->zpages += zone ? pages : 0;
	} else {
		um_ho_cvlost[0]++;
		um_ho_cvlost[1] += pages;
	}
	lck_spin_unlock(&um_ho_cv_lock);
}

int um_ho_cv_str(char *buf, size_t sz);
int
um_ho_cv_str(char *buf, size_t sz)
{
	static const char *const cn[6] = { "16K", "32K", "128K", "256K", "1M", "more" };
	int n = scnprintf(buf, sz, "chains %u lost %llu/%llu", um_ho_cvn, um_ho_cvlost[0], um_ho_cvlost[1]);

	for (uint32_t i = 0; i < um_ho_cvn && n < (int)sz - 300; i++) {
		const struct um_ho_cv *r = &um_ho_cv[i];
		n += scnprintf(buf + n, sz - (size_t)n, "\n@@CV %s %s n %u pages %llu zone %llu :%lx,%lx,%lx,%lx,%lx,%lx,%lx,%lx", um_ho_wn[r->why], cn[r->cb], r->n,
		    r->pages, r->zpages, r->bt[0], r->bt[1], r->bt[2], r->bt[3], r->bt[4], r->bt[5], r->bt[6], r->bt[7]);
	}
	return n;
}
#else
static inline void
um_ho_who_add(int why, uint64_t ns)
{
	(void)why;
	(void)ns;
}
static inline void
um_ho_cv_note(int why, uint64_t len, uint64_t pages, bool zone)
{
	(void)why;
	(void)len;
	(void)pages;
	(void)zone;
}
#endif /* XNU_UM_TESTS */

/* no VM locks held: convert every host-owned object of map with an address in [start, end). false: one could not be converted */
static bool
um_hosted_range(vm_map_t map, uint64_t start, uint64_t end, int why)
{
	if (__probable(os_atomic_load(&um_ho_n, relaxed) == 0) || map == VM_MAP_NULL || end <= start) {
		return true;
	}
	const uint64_t t0 = mach_absolute_time(), b0 = os_atomic_load(&um_ho_moves, relaxed);
	const bool r = um_ho_range(map, start, end, why);
	if (os_atomic_load(&um_ho_moves, relaxed) != b0) {
		uint64_t ns = 0;
		absolutetime_to_nanoseconds(mach_absolute_time() - t0, &ns);
		um_ho_who_add(why, ns);
	}
	return r;
}

static bool
um_ho_range(vm_map_t map, uint64_t start, uint64_t end, int why)
{
	if (__probable(os_atomic_load(&um_ho_n, relaxed) == 0) || map == VM_MAP_NULL || end <= start) {
		return true;
	}
	uint32_t tries = 0, fails = 0;
	for (;;) {
		struct um_nobj *h;
		vm_object_t object;
		const pmap_t pmap = vm_map_pmap(map);
		int done;

		um_nreg_take();
		for (h = um_nreg_of_pmap(pmap); h != NULL; h = h->pnext) {
			if (h->kind == &um_kind_hosted && h->pmap == pmap && h->va < end && start < h->va + h->size) {
				break;
			}
		}
		if (h == NULL) {
			um_nreg_drop();
			return true;
		}
		object = (vm_object_t)(uintptr_t)h->object;
		if (!vm_object_lock_try(object)) {      /* the order is object, then list */
			um_nreg_drop();
			os_atomic_inc(&um_ho_st[8], relaxed);
			um_ho_again(&fails);
			continue;
		}
		um_nreg_drop();
		/* on the list and locked: not torn down yet, and nobody else can take it off */
		vm_object_reference_locked(object);
		const bool zn = um_ho_zone(h->tag & 0xff);
		done = um_ho_convert(h, object, why, true);
		const uint64_t got = object->resident_page_count;
		vm_object_unlock(object);
		if (done == 1) {
			um_ho_cv_note(why, end - start, got, zn);
		}
		vm_object_deallocate(object);
		if (done < 0) {
			return false;
		}
		if (done == 0) {
			if (++tries > UM_HO_TRIES) {    /* each one is counted in um_ho_st[5] */
				return false;
			}
			(void)vm_page_wait(THREAD_UNINT);       /* returns at once when pages are not what was missing */
			delay(10);
		}
	}
}

/*
 * [start, end) of pmap is about to be deleted or to get another object (its entry locked exclusively): marked objects are converted first,
 * others may still refer to them. The order entry, object is stock's.
 */
void
um_hosted_keep(pmap_t pmap, uint64_t start, uint64_t end)
{
	if (__probable(os_atomic_load(&um_ho_marks, relaxed) == 0)) {
		return;
	}
	for (uint32_t tries = 0, fails = 0;;) {
		struct um_nobj *h;
		int done;

		um_nreg_take();
		for (h = um_nreg_of_pmap(pmap); h != NULL; h = h->pnext) {
			if (h->kind == &um_kind_hosted && h->pmap == pmap && h->loose != 0 && !h->lost && h->va < end && start < h->va + h->size) {
				break;
			}
		}
		if (h == NULL) {
			um_nreg_drop();
			return;
		}
		const vm_object_t object = (vm_object_t)(uintptr_t)h->object;
		if (!vm_object_lock_try(object)) {
			um_nreg_drop();
			um_ho_again(&fails);
			continue;
		}
		um_nreg_drop();
		vm_object_reference_locked(object);
		pmap_t pin;
		done = um_ho_reach(h, &pin) != 0 ? um_ho_convert(h, object, UM_HO_SHARED, false) : -1;
		um_ho_unreach(pin);
		if (done > 0) {
			os_atomic_inc(&um_ho_loose[1], relaxed);
		} else if (done < 0 || ++tries > UM_HO_TRIES) {
			h->lost = true;         /* whoever still refers to it gets an error, not zeros */
			os_atomic_inc(&um_ho_loose[2], relaxed);
			um_ho_rf_note('c', UM_HO_SHARED, h->pid, end - start);
		}
		vm_object_unlock(object);
		vm_object_deallocate(object);
		if (done == 0) {
			(void)vm_page_wait(THREAD_UNINT);
			delay(10);
		}
	}
}

/* object locked: is the page at offset still at its place in the process, or lost with its page map? */
static bool
um_ho_still_there(struct um_nobj *h, uint64_t offset)
{
	uint64_t va, rpa, len;
	bool there = true;

	um_nreg_take();
	const pmap_t pmap = h->pmap;
	const bool pinned = pmap != PMAP_NULL && um_pmap_pin(pmap);
	um_nreg_drop();
	if (pinned) {
		there = um_pmap_hosted_next(pmap, h->va + offset, h->va + offset + PAGE_SIZE, h->pa, h->size, &va, &rpa, &len);
		um_nreg_take();
		um_pmap_unpin(pmap);
		um_nreg_drop();
	}
	return there;
}

/*
 * vm_fault_page (object locked exclusive, no page at offset): rights were lowered and given back, or an access came past the entry
 * points. 1: the page is in the object now, 0: it was never touched (zero fill), -1: no free page, the fault is tried again.
 * Another task, or data lost with its page map: 1 with a page marked in error, which vm_fault_page looks up under the same hold of
 * the object lock, frees, and answers with a memory error. Never 0: that would be a zero page in place of data.
 */
static int
um_ho_take(struct um_nobj *h, vm_object_t object, vm_object_offset_t offset)
{
	if (h->sh != 0) {
		const uint64_t k = offset >> h->sh, b = 1ull << (k & 63);
		if (k >= UM_HO_STEPS || (h->seen[k / 64] & b) == 0) {
			if (k < UM_HO_STEPS) {
				h->seen[k / 64] |= b;   /* stock's from here on: its page is zero filled */
			}
			return 0;
		}
	}
	const bool lost = h->lost;
	const uint64_t off = offset & ~(uint64_t)(UM_HOSTED_TAKE * PAGE_SIZE - 1);
	const uint64_t wt0 = mach_absolute_time();
	pmap_t pin;
	const int reach = um_ho_reach(h, &pin);
	const bool zn = um_ho_zone(h->tag & 0xff);
	const uint64_t had = object->resident_page_count;
	int done = reach != 0 ? um_ho_move(h, object, off, MIN(UM_HOSTED_TAKE * PAGE_SIZE, h->size - off), UM_HO_FAULT, false) : -1;
	um_ho_cv_note(UM_HO_NWHY, 0, object->resident_page_count - MIN(object->resident_page_count, had), zn);
	um_ho_unreach(pin);
	if (reach == 2) {
		os_atomic_inc(&um_ho_oth[1], relaxed);
	}
	um_ho_who_add(UM_HO_NWHY, mach_absolute_time() - wt0);
	if (vm_page_lookup(object, offset) != VM_PAGE_NULL) {
		return 1;                       /* also when the rest could not be moved */
	}
	os_atomic_inc(&um_ho_gst[12], relaxed);
	os_atomic_add(&um_ho_gst[13], object->resident_page_count - MIN(object->resident_page_count, had), relaxed);
	if (lost) {                             /* h is gone when that was its last piece */
		done = -1;
	} else if (done < 0 && !um_ho_still_there(h, offset)) {
		return 0;                       /* moved before, and paged out since: stock looks there next */
	}
	if (done < 0) {
		const vm_page_t m = vm_page_grab_options(VM_PAGE_GRAB_NOPAGEWAIT);
		if (m == VM_PAGE_NULL) {
			return -1;
		}
		vm_page_insert(m, object, offset);
		m->vmp_unusual = TRUE;
		m->vmp_error = TRUE;
		vm_page_wakeup_done(object, m);
		os_atomic_inc(&um_ho_st[12], relaxed);
		um_ho_rf_note(um_ho_mine(h->pmap) ? 'l' : 'e', UM_HO_NWHY, h->pid, offset);     /* page in error: l: own, data not there; e: another task's */
		return 1;
	}
	return done == 0 ? -1 : 0;
}

/* mark_shared, TRUE_SHARE, zero (object locked exclusive): cannot wait for pages */
static void
um_ho_demote(struct um_nobj *h, vm_object_t object)
{
	/* not allowed, or lost: stays as it is, and faults on it get a memory error */
	pmap_t pin;
	if (um_ho_reach(h, &pin) == 0 || um_ho_convert(h, object, UM_HO_SHARED, false) <= 0) {
		os_atomic_inc(&um_ho_st[9], relaxed);
	}
	um_ho_unreach(pin);
}

/* vm_object_terminate (object locked exclusive, last reference) */
static void
um_ho_drop(struct um_nobj *h, vm_object_t object)
{
	uint64_t va, rpa, len;

	os_atomic_inc(&um_ho_st[6], relaxed);
	/* normally nothing is mapped any more. Whole pieces: no split, so no wait. No pin: the pmap is being destroyed, its ranges are gone */
	um_nreg_take();
	const pmap_t pmap = h->pmap;
	if (pmap != PMAP_NULL && um_pmap_pin(pmap)) {
		um_nreg_drop();
		while (um_pmap_hosted_next(pmap, h->va, h->va + h->size, h->pa, h->size, &va, &rpa, &len)) {
			os_atomic_inc(&um_ho_st[7], relaxed);
			pmap_remove_options(pmap, va, va + len, PMAP_OPTIONS_REMOVE | PMAP_OPTIONS_UM_DELETE);
		}
		um_nreg_take();
		um_pmap_unpin(pmap);
	}
	um_nreg_drop();
	um_ho_forget(h, object, false);
}

/* the page map is about to be freed (um_nreg_lock held): what still names it has lost its data */
static void
um_ho_pmap_gone(struct um_nobj *h)
{
	um_ho_unpend(h);
	um_ho_uncharge(h, h->pmap, h->charge);
	os_atomic_inc(&um_ho_st[13], relaxed);
}

/* um_nreg_lock held */
static void
um_ho_lazy_set(struct um_ho_acct *a, uint64_t v)
{
	um_ho_lazy = um_ho_lazy - a->lazy + v;
	a->lazy = v;
	um_ho_lazy_peak = MAX(um_ho_lazy_peak, um_ho_lazy);
}

/* um_nreg_lock held, let go while the host looks: put l's figure right. What is given up meanwhile, or just now, counts whole */
static void
um_ho_lazy_look(ledger_t l)
{
	struct um_ho_acct *a = um_ho_acct(l, false);

	if (a == NULL || !um_pmap_pin(a->pmap)) {
		return;
	}
	const pmap_t pmap = a->pmap;
	const uint64_t added = a->lazyadd, fly = a->lazyfly;
	um_nreg_drop();
	const int64_t z = um_pmap_hosted_lazy(pmap);
	um_nreg_take();
	um_pmap_unpin(pmap);
	a = um_ho_acct(l, false);
	um_ho_lz[1]++;
	if (a != NULL && a->pmap == pmap && z >= 0) {
		um_ho_lazy_set(a, MIN(a->bound, (uint64_t)z + fly + (a->lazyadd - added)));
	}
}

/* um_nreg_lock held, may be let go: may l's program leave size more bytes with the host? */
static bool
um_ho_lazy_room(ledger_t l, uint64_t size)
{
	const uint64_t cap = (uint64_t)um_hosted_lazy_mb << 20;
	uint64_t ns = 0;

	if (um_ho_lazy + size <= cap) {
		return true;
	}
	if (size > cap) {
		return false;
	}
	um_ho_lazy_look(l);
	absolutetime_to_nanoseconds(mach_absolute_time() - um_ho_lazy_t, &ns);
	if (um_ho_lazy + size > cap && (um_ho_lazy_t == 0 || ns > NSEC_PER_SEC)) {
		um_ho_lazy_t = mach_absolute_time();
		um_ho_lz[2]++;
		for (uint32_t i = 0; i < UM_HO_AC && um_ho_lazy + size > cap; i++) {
			if (um_ho_ac[i].bound != 0 && um_ho_ac[i].lazy != 0 && um_ho_ac[i].ledger != l) {
				um_ho_lazy_look(um_ho_ac[i].ledger);
			}
		}
	}
	return um_ho_lazy + size <= cap;
}

/*
 * MADV_FREE and MADV_FREE_REUSABLE (um_w_vm_map.c). Stock checks have passed; entry locked, object locked exclusive. A task without a
 * limit keeps the pages until the host is short: malloc often writes them again, and that is several times cheaper than new ones. For a task
 * with a limit they go at once, so that no check of a limit ever sees memory that was given up.
 */
bool
um_hosted_advice_ok(vm_map_t map)
{
	return um_hosted_advice != 0 && um_hosted_advise_op != NULL && map == current_map() && um_ho_mine(vm_map_pmap(map));
}

/* now, and the CPU time of this host thread so far */
static void
um_ho_stamp(bool on, uint64_t v[2])
{
	const uint64_t c[1] = { 1 };    /* no CPU time from the host here */

	v[0] = on ? mach_absolute_time() : 0;
	v[1] = c[0];
}

void
um_hosted_free(vm_object_t object, uint64_t start, uint64_t size, bool reusable)
{
	struct um_nobj *h = um_nreg_find(object);
	const uint64_t t0 = mach_absolute_time();
	uint64_t ns = 0, sp[4][2];
	const bool split = um_hosted_split != 0;

	if (h == NULL || h->kind != &um_kind_hosted || start >= h->size || !um_ho_mine(h->pmap)) {
		return;
	}
	size = MIN(size, h->size - start);
	um_ho_stamp(split, sp[0]);
	um_hosted_before_delete(h->pmap, size, false);        /* a peak would be out of sight after this */
	const ledger_t l = h->pmap->ledger;
	/* stock takes reusable memory out of the footprint at once; the quick figure can only do that when it goes at once */
	bool drop = um_ho_limit() != 0 || (reusable && um_hosted_quick != 0);
	um_ho_stamp(split, sp[1]);
	um_nreg_take();
	if (!drop && !um_ho_lazy_room(l, size)) {
		um_ho_lz[0]++;
		drop = true;
	}
	/* the entry is locked, so its range keeps this account open until the end */
	struct um_ho_acct *a = um_ho_acct(l, false);
	if (a == NULL) {
		um_nreg_drop();
		return;                         /* advice only */
	}
	a->t_count = 0;
	if (!drop) {
		a->hinted = true;
		a->lazyadd += size;
		a->lazyfly += size;
		um_ho_lazy_set(a, MIN(a->bound, a->lazy + size));
	}
	um_nreg_drop();
	um_ho_stamp(split, sp[2]);
	if (um_pmap_hosted_advise(h->pmap, h->va + start, h->va + start + size, h->pa, h->size, drop ? UM_HA_DROP : UM_HA_FREE) < 0) {
		os_atomic_inc(&um_ho_av[4], relaxed);
	}
	um_ho_stamp(split, sp[3]);
	for (int i = 0; split && i < 3; i++) {
		absolutetime_to_nanoseconds(sp[i + 1][0] - sp[i][0], &ns);
		os_atomic_add(&um_ho_sp[i][0], ns, relaxed);
		os_atomic_add(&um_ho_sp[i][1], sp[i + 1][1] - sp[i][1], relaxed);
	}
	um_nreg_take();
	a = um_ho_acct(l, false);               /* a fold beside can have closed it */
	if (a != NULL) {
		a->lazyfly -= drop ? 0 : MIN(a->lazyfly, size);
		a->fresh += size;               /* open, and not there any more, or not for long */
	}
	h->fresh += size;
	um_nreg_drop();
	absolutetime_to_nanoseconds(mach_absolute_time() - t0, &ns);
	os_atomic_inc(&um_ho_av[0], relaxed);
	os_atomic_add(&um_ho_av[1], size, relaxed);
	os_atomic_add(&um_ho_av[2], drop ? size : 0, relaxed);
	os_atomic_max(&um_ho_av[7], ns, relaxed);
	os_atomic_add(&um_ho_av[8], ns, relaxed);
}

/* this piece is about to become pages of its object, which are charged: what was given up and not written since must not come along */
static void
um_ho_settle_free(pmap_t pmap, uint64_t va, uint64_t pa, uint64_t size)
{
	if (pmap == PMAP_NULL || !um_ho_mine(pmap)) {
		return;
	}
	const struct um_ho_acct *a = um_ho_acct(pmap->ledger, false);
	if (a != NULL && a->hinted) {
		os_atomic_inc(&um_ho_av[3], relaxed);
		(void)um_pmap_hosted_advise(pmap, va, va + size, pa, size, UM_HA_SETTLE);
	}
}

/* ---- every plain private entry, the record side (um_ho_adopt.h) ---- */
TUNABLE(uint32_t, um_hosted_all, "um_hosted_all", 1);
uint64_t um_ha_n[UM_HA_N_N];

bool
um_ho_can_adopt(vm_map_t map)
{
	return um_hosted_on && um_hosted_give_op != NULL && (um_hosted_present_mb != 0 || um_hosted_exact != 0) && !map->mapped_in_other_pmaps && um_ho_mine(vm_map_pmap(map)) &&
	       um_pmap_ip(vm_map_pmap(map)) != 0 && um_ho_name_in(um_hosted_name);
}

/* is object, compared only, one of ours? */
bool
um_ho_is(const void *object)
{
	return um_nreg_kind(object) == &um_kind_hosted;
}

bool
um_ho_is_anon(const void *object)
{
	return um_nreg_is_plain(object, &um_kind_hosted);
}

uint64_t
um_ho_cookie(const struct um_nobj *h)
{
	return h->pa;
}

/*
 * Smaller first steps. A record's first touches open blocks, not steps: the first of um_hosted_grow_kb, each next one twice the last, up to the step.
 * What a step has beyond its block is a hole, as a fold leaves one.
 */
uint8_t
um_ho_grow0(void)
{
	const uint32_t kb = um_hosted_exact != 0 ? um_hosted_grow_kb : 0;

	return kb == 0 ? 0 : (uint8_t)(10 + 31 - __builtin_clz(MIN(MAX(kb, (uint32_t)(PAGE_SIZE >> 10)), 256)));   /* 256 KiB: no step is smaller */
}

/* no block over 2 MiB: a fault looks at each page of it with the object locked */
static uint8_t
um_ho_grow_most(const struct um_nobj *h)
{
	return h->sh != 0 ? MIN(h->sh, 21) : 18;
}

static void
um_ho_grown(struct um_nobj *h, uint8_t g)
{
	os_atomic_inc(&um_ho_gst[MIN(MAX(g, 12), 23) - 12], relaxed);
	h->grow = MIN(MAX(h->grow, um_ho_grow0()) + 1, um_ho_grow_most(h));
}

/*
 * The block to open for a fault at va: aligned in the record, inside [lo, hi), with no page of it in the process or in the object, and not more than the
 * limit allows. 0: not even the page of the fault is empty, or the limit says no (need).
 */
static uint8_t
um_ho_block(struct um_nobj *h, vm_object_t object, pmap_t pmap, uint64_t va, uint64_t lo, uint64_t hi, struct um_ho_need *need, bool *near, uint64_t *bs, uint64_t *be)
{
	uint64_t q = 0;

	for (uint8_t g = MIN(MAX(h->grow, um_ho_grow0()), um_ho_grow_most(h)); g >= PAGE_SHIFT; g--) {
		const uint64_t a = h->va + ((va - h->va) >> g << g), s = MAX(a, lo), e = MIN(a + (1ull << g), hi);
		uint64_t nva, npa, nlen;
		if (q != 0 && e - s > q) {
			continue;
		}
		bool there = um_pmap_hosted_next(pmap, s, e, h->pa, h->size, &nva, &npa, &nlen);
		for (uint64_t p = s; p < e && !there && object->resident_page_count != 0; p += PAGE_SIZE) {
			there = vm_page_lookup(object, p - h->va) != VM_PAGE_NULL;
		}
		if (there) {
			os_atomic_inc(&um_ho_gst[15], relaxed);
			continue;
		}
		if (q == 0) {
			q = um_ho_quantum(e - s, need, near);
			if (q == 0) {
				return 0;
			}
			if (e - s > q) {
				continue;       /* the next one that fits lies in this one */
			}
		}
		*bs = s;
		*be = e;
		return g;
	}
	return 0;
}

struct um_nobj *
um_ho_make(vm_map_t map, uint64_t va, uint64_t size, int alias, const uint64_t open[UM_HO_STEPS / 64], uint8_t sh, uint64_t less, vm_object_t like, vm_object_t *out, struct um_ho_need *need)
{
	const pmap_t pmap = vm_map_pmap(map);
	uint64_t bytes = 0;

	for (uint64_t s = 0; s < size; s += 1ull << sh) {
		if ((open[(s >> sh) / 64] & (1ull << ((s >> sh) & 63))) != 0) {
			bytes += MIN(1ull << sh, size - s);
		}
	}
	bytes -= less;                          /* the room, the limit, the charge and what is on its way: all by this figure */
	if (bytes != 0 && !um_ho_vm_room(bytes)) {
		UM_HA_INC(UM_HA_N_ROOM);
		need->why = UM_HO_NEED_ROOM;
		need->cause = UM_HO_W_NEW;
		need->size = bytes;
		return NULL;
	}
	if (um_ho_near_limit(bytes)) {
		UM_HA_INC(UM_HA_N_LIMIT);
		return NULL;
	}
	struct um_nobj *h = kalloc_type(struct um_nobj, Z_WAITOK | Z_ZERO | Z_NOFAIL);
	h->pmap = pmap;
	h->kind = &um_kind_hosted;
	h->va = va;
	h->size = size;
	h->sh = sh;
	h->grow = um_ho_grow0();
	_Static_assert(sizeof(h->seen) == UM_HO_STEPS / 8, "one bit for each step");
	memcpy(h->seen, open, sizeof(h->seen));
	h->pa = os_atomic_add_orig(&um_ho_next, size, relaxed);
	const vm_object_t object = vm_object_allocate(size, map->serial_id);
	h->object = object;
	vm_object_lock(object);
	if (like != VM_OBJECT_NULL) {
		object->copy_strategy = like->copy_strategy;
		VM_OBJECT_SET_TRUE_SHARE(object, like->true_share);
	}
	um_nreg_take();
	const bool gated = um_ho_gate[um_ho_gate_of(map)] != 0;
	if (gated || (bytes != 0 && !um_ho_charge(h, bytes, 0))) {     /* um_ho_opened says what of it is untouched */
		um_nreg_drop();
		UM_HA_INC(gated ? UM_HA_N_GATE : UM_HA_N_SLOT);
		if (!gated && um_hosted_exact != 0) {   /* another thread was faster: the page, not a slot */
			need->why = UM_HO_NEED_ROOM;
			need->cause = UM_HO_W_NEW;
			need->size = bytes;
		}
		vm_object_unlock(object);
		vm_object_deallocate(object);
		kfree_type(struct um_nobj, h);
		return NULL;
	}
	um_nreg_add_locked(h, alias);
	os_atomic_inc(&um_ho_n, relaxed);
	/* a count that runs while the pages are given does not see them in the process yet: they are under way until the record is there */
	os_atomic_store(&h->fly, bytes, release);
	um_nreg_drop();
	object->um_native = TRUE;
	const uint64_t live = os_atomic_add(&um_ho_live, size, relaxed);
	os_atomic_max(&um_ho_peak, live, relaxed);
	os_atomic_inc(&um_ho_m1[13], relaxed);
	*out = object;
	return h;
}

void
um_ho_given(struct um_nobj *h, uint8_t block)
{
	if (block != 0) {
		um_ho_grown(h, block);
	}
	os_atomic_inc(&um_ho_moves, relaxed);   /* a count under way starts again */
	os_atomic_store(&h->fly, 0, release);
}

void
um_ho_unmake(struct um_nobj *h, vm_object_t object)
{
	os_atomic_store(&h->fly, 0, release);
	um_ho_forget(h, object, false);
	vm_object_unlock(object);
	vm_object_deallocate(object);
}

/*
 * A first touch opens the untouched rest of its range, not only its step, so that the threads that fill a new buffer do not queue for the entry once per
 * step. At most a quarter of the balloon's lead: a large range of which little is used must not take what the next ones need.
 */
uint64_t
um_ho_opening(void)
{
	const uint64_t most = ((uint64_t)um_hosted_ahead_mb << 20) / 4;

	return most == 0 || um_hosted_exact == 0 || um_hosted_whole == 0 ? 0 : 1ull << (63 - __builtin_clzll(most));
}

bool
um_ho_opening_ok(uint64_t bytes)
{
	struct um_ho_need n = { .last = true };
	bool near = false;

	return um_ho_quantum(bytes, &n, &near) == bytes && !near && um_ho_vm_room(bytes);
}

/*
 * vm_map_protect gave the entry [start, end) of object, at offset off, the rights prot, with more than before: Linux gets them at once. It is only a
 * step ahead of the fault, on the same conditions, so whatever is left out here is given there: a clone fork is under way, or a delayed copy
 * wants the old page before a write; or another task's map is changed. The entry is held.
 */
void
um_ho_rights(vm_object_t object, pmap_t pmap, uint64_t start, uint64_t end, uint64_t off, vm_prot_t prot)
{
	if (vm_map_pmap(current_map()) != pmap) {
		return;
	}
	vm_object_lock(object);
	struct um_nobj *const h = object->um_native ? um_nreg_find(object) : NULL;
	if (h != NULL && h->kind == &um_kind_hosted && h->pmap == pmap && !h->lost && h->va + off == start && object->vo_copy == VM_OBJECT_NULL) {
		um_nreg_take();
		const bool busy = um_ho_gate[um_ho_gate_of(current_task()->map)] != 0;
		um_nreg_drop();
		if (!busy) {
			um_pmap_hosted_up(pmap, start, end, h->pa, h->size, prot);
		}
	}
	vm_object_unlock(object);
}

bool
um_ho_open(vm_object_t object, pmap_t pmap, uint64_t va, uint64_t start, uint64_t end, uint64_t off, vm_prot_t prot, struct um_ho_need *need)
{
	bool done = false, near = false;

	vm_object_lock(object);
	struct um_nobj *const h = um_nreg_find(object);
	if (!object->um_native || h == NULL || h->kind != &um_kind_hosted || h->pmap != pmap || h->lost || h->va + off != start) {
		goto out;                       /* a stock object by now, or moved: stock's fault */
	}
	/* a clone fork is under way, which must not see rights come back between its two looks (um_pmap_hosted_same); or a delayed copy exists, which
	   needs stock's fault to get the old page before a write */
	um_nreg_take();
	const bool busy = um_ho_gate[um_ho_gate_of(current_task()->map)] != 0;
	um_nreg_drop();
	if (busy || object->vo_copy != VM_OBJECT_NULL) {
		UM_HA_INC(UM_HA_N_GATE);
		goto out;
	}
	const uint64_t k = h->sh != 0 ? (va - h->va) >> h->sh : 0;
	const bool ro = um_hosted_exact != 0 && h->fvp == NULL && (prot & VM_PROT_WRITE) == 0;
	const bool grow = um_ho_grow0() != 0 && h->fvp == NULL && !ro;
	uint8_t g = 0;
	uint64_t hs = 0, he = 0;
	if (h->sh == 0 || (h->seen[k / 64] & (1ull << (k & 63))) != 0) {
		done = um_pmap_hosted_raise(pmap, va, start, end, prot);
		os_atomic_add(&um_ha_n[UM_HA_N_RAISE], done, relaxed);
		if (done || um_hosted_exact == 0 || h->fvp != NULL) {
			goto out;
		}
		/* a hole: a fold unmapped the page, or it was given up. Its place is empty, in the process and in the object */
		uint64_t nva, npa, nlen;
		if (um_pmap_hosted_next(pmap, va, va + PAGE_SIZE, h->pa, h->size, &nva, &npa, &nlen) || object->pager_created || object->shadow != VM_OBJECT_NULL ||
		    vm_page_lookup(object, va - h->va) != VM_PAGE_NULL) {
			os_atomic_add(&um_ho_gst[14], object->pager_created, relaxed);
			goto out;
		}
		uint64_t lim = MIN(MIN(end, h->va + h->size), va + (256ull << 10));
		if (h->sh != 0) {               /* not into the next step: seen may say that nothing of it was ever opened */
			lim = MIN(lim, h->va + ((k + 1) << h->sh));
		}
		if (um_pmap_hosted_next(pmap, va, lim, h->pa, h->size, &nva, &npa, &nlen)) {
			lim = nva;
		}
		for (uint64_t q = va + PAGE_SIZE; q < lim && object->resident_page_count != 0; q += PAGE_SIZE) {
			if (vm_page_lookup(object, q - h->va) != VM_PAGE_NULL) {
				lim = q;
			}
		}
		hs = va;
		he = lim;
	}
	/* never touched: no page of it is anywhere. The part of the step in this entry; a neighbour with the rest has other rights and takes stock's way */
	uint64_t s = he != 0 ? hs : MAX(h->va + (k << h->sh), start), e = he != 0 ? he : MIN(MIN(h->va + ((k + 1) << h->sh), h->va + h->size), end);
	if (grow) {
		const uint64_t lo = MAX(h->va + (k << h->sh), start), hi = MIN(MIN(h->sh != 0 ? h->va + ((k + 1) << h->sh) : end, h->va + h->size), end);
		g = um_ho_block(h, object, pmap, va, h->sh != 0 ? lo : MAX(h->va, start), hi, need, &near, &s, &e);
		if (g == 0) {
			goto out;
		}
	}
	if (ro) {
		/* nothing is there and the program cannot write: Linux's zero page, not charged. The first write after the rights change opens it as a hole */
		um_nreg_take();
		const bool shut = um_ho_gate[um_ho_gate_of(current_task()->map)] != 0;
		um_nreg_drop();
		if (shut || um_pmap_pieces(pmap) >= UM_HO_PIECES) {
			UM_HA_INC(shut ? UM_HA_N_GATE : UM_HA_N_MANY);
			goto out;
		}
		done = um_pmap_hosted_map(pmap, s, e - s, h->pa + (s - h->va), prot, true) == KERN_SUCCESS;
		if (done && h->sh != 0) {
			h->seen[k / 64] |= 1ull << (k & 63);
		}
		os_atomic_add(&um_ho_ex[13], done, relaxed);
		os_atomic_add(&um_ha_n[UM_HA_N_ZKIB], done ? (e - s) >> 10 : 0, relaxed);
		goto out;
	}
	const uint64_t most = um_ho_opening();
	if (he == 0 && !grow && h->fvp == NULL && h->sh != 0 && most > 1ull << h->sh) {
		const uint64_t w = h->va + (va - h->va) / most * most, lo = MAX(w, start), hi = MIN(MIN(w + most, h->va + h->size), end);
		uint64_t a = k, b = k + 1;      /* steps [a, b): whole ones, inside the entry, and nothing of them was ever opened */
		while (a > 0 && h->va + ((a - 1) << h->sh) >= lo && (h->seen[(a - 1) / 64] & (1ull << ((a - 1) & 63))) == 0) {
			a--;
		}
		while (h->va + (b << h->sh) < hi && MIN(h->va + ((b + 1) << h->sh), h->va + h->size) <= hi && (h->seen[b / 64] & (1ull << (b & 63))) == 0) {
			b++;
		}
		const uint64_t s1 = MIN(s, h->va + (a << h->sh)), e1 = MAX(e, MIN(h->va + (b << h->sh), h->va + h->size));
		if (b - a > 1 && h->va + (k << h->sh) >= start && um_ho_opening_ok(MIN(e1, end) - s1)) {
			s = s1;
			e = MIN(e1, end);
		}
	}
	const uint64_t q = g != 0 ? e - s : um_ho_quantum(e - s, need, &near);
	if (q == 0) {
		goto out;
	}
	if (q < e - s) {                        /* the page of the fault and what follows it. The rest of the step is a hole */
		s = va;
		e = MIN(e, va + q);
	}
	if (!um_ho_vm_room(e - s)) {
		UM_HA_INC(UM_HA_N_ROOM);
		need->why = UM_HO_NEED_ROOM;
		need->cause = UM_HO_W_STEP;
		need->size = e - s;
		goto out;
	}
	if (um_ho_near_limit(e - s)) {
		UM_HA_INC(UM_HA_N_LIMIT);
		goto out;
	}
	um_nreg_take();
	const bool gated = um_ho_gate[um_ho_gate_of(current_task()->map)] != 0, ok = !gated && um_ho_charge(h, e - s, near ? 0 : e - s);
	um_nreg_drop();
	if (!ok) {
		UM_HA_INC(gated ? UM_HA_N_GATE : UM_HA_N_SLOT);
		if (!gated && um_hosted_exact != 0) {
			need->why = UM_HO_NEED_ROOM;
			need->cause = UM_HO_W_STEP;
			need->size = e - s;
		}
		goto out;
	}
	if (um_pmap_hosted_map(pmap, s, e - s, h->pa + (s - h->va), prot, false) != KERN_SUCCESS) {
		um_nreg_take();
		um_ho_uncharge(h, pmap, e - s);
		um_nreg_drop();
		goto out;
	}
	for (uint64_t i = (s - h->va) >> h->sh; h->sh != 0 && i <= (e - 1 - h->va) >> h->sh; i++) {
		h->seen[i / 64] |= 1ull << (i & 63);
	}
	UM_HA_INC(UM_HA_N_STEP);
	if (g != 0) {
		um_ho_grown(h, g);
		os_atomic_max(&um_ho_gst[16], um_pmap_pieces(pmap), relaxed);
	}
	done = true;
	if (near) {
		um_ho_opened(h, pmap, va, e - s, true);
	}
out:
	vm_object_unlock(object);
	return done;
}

void
um_ho_back(vm_map_t map, uint64_t start, uint64_t end)
{
	(void)um_hosted_range(map, start, end, UM_HO_MOVE);
	um_ho_settle(map);
}

/*
 * Memory that went back to XNU, or came from a fork, returns to the host: a thread of the task sweeps its map on its way to user mode, at most
 * once a second. A task that sleeps is swept when it runs again.
 */
static struct thread_call um_ho_due_tc;
static uint32_t um_ho_due_run;

static void
um_ho_due_arm(void)
{
	uint64_t at;

	if (os_atomic_load(&um_ho_due_ready, relaxed) != 0 && os_atomic_cmpxchg(&um_ho_due_run, 0, 1, acq_rel)) {
		clock_interval_to_deadline(1, NSEC_PER_SEC, &at);
		(void)thread_call_enter_delayed(&um_ho_due_tc, at);
	}
}

static void
um_ho_due_look(__unused thread_call_param_t p0, __unused thread_call_param_t p1)
{
	bool any = false;
	task_t t;

	os_atomic_store(&um_ho_due_run, 0, release);
	lck_mtx_lock(&tasks_threads_lock);
	queue_iterate(&tasks, t, task_t, tasks) {
		if (t == kernel_task) {
			continue;
		}
		task_lock(t);
		const bool due = t->active && t->map != VM_MAP_NULL && um_pmap_ho_due(vm_map_pmap(t->map), false) != 0;
		task_unlock(t);
		if (due) {                      /* not told yet */
			um_task_check_ledger(t);
			any = true;
		}
	}
	lck_mtx_unlock(&tasks_threads_lock);
	if (any) {
		um_ho_due_arm();
	}
}

void
um_ho_due_again(pmap_t pmap)
{
	if (um_hosted_all != 0 && pmap != PMAP_NULL && pmap != kernel_pmap) {
		um_pmap_ho_due_set(pmap);
		um_ho_due_arm();
	}
}

bool
um_ho_due(vm_map_t map)
{
	const pmap_t pmap = vm_map_pmap(map);

	const int d = um_pmap_ho_due(pmap, true);

	if (d < 0) {
		um_ho_due_arm();                /* too early: be told again */
	}
	return d > 0;
}

/* advice and MADV_ZERO: the pages come into the object, where the caller treats them as any other */
static void
um_ho_discard(struct um_nobj *h, vm_object_t object, __unused vm_object_offset_t start, __unused vm_object_offset_t end, __unused bool zero)
{
	um_ho_demote(h, object);
}

const struct um_nkind um_kind_hosted = {
	.name = "hosted", .take = um_ho_take, .discard = um_ho_discard, .demote = um_ho_demote, .drop = um_ho_drop, .pmap_gone = um_ho_pmap_gone,
	/* .present: not needed, um_pmap_hosted_present counts a whole pmap */
};

/*
 * Fork by clone: Linux makes the child's copy of the host-owned ranges, on write. Off by default (boot-arg um_hosted_fork=1,
 * machdep.um.hosted_fork); whatever does not work out ends in the fork that converts everything, and is counted.
 *  begin:  what XNU still has of the plain memory goes to the host, so that this fork does not copy it. Then the gate goes up (no
 *          grants, steps or raised rights in this map), ranges that are not plain are converted; entries, records and pieces are listed.
 *  loop:   the stock vm_map_fork, one entry after the other; it passes over the listed ones (um_w_vm_map.c um_hofk_skip). In two passes, and
 *          the second leaves the entries it copied locked until the clone is made (um_hofk_next): the child is a picture of one moment.
 *  finish: look, clone, look again: pieces and records are as listed. Only this thread waits, with no lock but those. The child gets a record
 *          for each of the parent's, with the same steps, and the same entries.
 * So a range that another thread converts, unmaps or protects meanwhile makes the clone useless, not wrong. Forks of one process
 * at the same time are independent of each other for the same reason: one that converts a range spoils the other's clone.
 */
uint32_t um_hosted_fork;
/* a clone starts with no kernel pages mapped and is not used again: with little to copy the old way is faster. Speed only: 0,
   always by clone, until that is looked at */
TUNABLE_WRITEABLE(uint32_t, um_hosted_fork_min_kb, "um_hosted_fork_min_kb", 0);
/* [0] forks by clone, [1] not tried: thread not in its process, [2] nothing left to clone, [3] a range that cannot be
   made plain, [4] ranges converted because they were not plain, [5] entries changed during the loop, [6] the host made no clone,
   [7] ranges changed before or during the clone, [8] child not set up, [9] ranges cloned, [10] bytes, [11] clone calls (ns),
   [12] longest, [13] no slot, [14] stock fork failed, [15] too many ranges, [16] room in the VM, [17] near a limit, [18] fatal limit,
   [19] no spare process, [20..22] of [4]: some pages were XNU's, the entry, its references */
/* [23] written during the fork what the first pass had copied, [24] forks that kept entries locked, [25] how many, [26] ns, [27] longest, [28] no memory for the lists */
#define UM_HOFK_ST 29
static uint64_t um_hofk_st[UM_HOFK_ST];
void
um_hofk_held(uint64_t ns, uint32_t n)
{
	os_atomic_inc(&um_hofk_st[24], relaxed);
	os_atomic_add(&um_hofk_st[25], n, relaxed);
	os_atomic_add(&um_hofk_st[26], ns, relaxed);
	os_atomic_max(&um_hofk_st[27], ns, relaxed);
}
static uint64_t um_hofk_small;            /* not tried: below um_hosted_fork_min_kb */
#define UM_HOFK_SLOTS 32u
static struct {
	thread_t      th;
	struct um_hofk *f;
} um_hofk_act[UM_HOFK_SLOTS];

/* a slot with this thread in it is written by this thread only */
struct um_hofk *
um_hofk_cur(void)
{
	const thread_t th = current_thread();

	for (uint32_t i = 0; i < UM_HOFK_SLOTS; i++) {
		if (os_atomic_load(&um_hofk_act[i].th, relaxed) == th) {
			return um_hofk_act[i].f;
		}
	}
	return NULL;
}

int
um_hofk_prepare(pmap_t pmap)
{
	return um_hosted_fork != 0 && um_hofk_cur() != NULL ? KERN_SUCCESS : um_pmap_prepare(pmap);
}

static void
um_hofk_clear(struct um_hofk *f)
{
	if (f->e != NULL) {
		kfree_type(struct um_hofk_e, f->ea, f->e);
	}
	if (f->o != NULL) {
		kfree_type(struct um_hofk_o, f->no, f->o);
	}
	if (f->p != NULL) {
		kfree_data(f->p, f->np * sizeof(*f->p));
	}
	if (f->c != NULL) {
		kfree_data(f->c, (f->np + f->ea) * sizeof(*f->c));
	}
	if (f->co != NULL) {
		kfree_data(f->co, (f->np + f->ea) * sizeof(*f->co));
	}
	f->e = NULL;
	f->o = NULL;
	f->p = f->c = NULL;
	f->co = NULL;
	f->ne = f->ea = f->no = f->np = f->nc = 0;
	if (f->d != NULL) {
		kfree_type(struct um_hofk_d, f->room, f->d);
	}
	if (f->h != NULL) {
		kfree_type(struct vm_map_entry *, f->room, f->h);
	}
	f->d = NULL;
	f->h = NULL;
	f->room = f->nd = f->nh = 0;
}

static struct um_hofk_o *
um_hofk_find(const struct um_hofk *f, const void *object)
{
	uint32_t lo = 0, hi = f->no;

	while (lo < hi) {
		const uint32_t m = (lo + hi) / 2;
		if ((uintptr_t)f->o[m].object < (uintptr_t)object) {
			lo = m + 1;
		} else {
			hi = m;
		}
	}
	return lo < f->no && f->o[lo].object == object ? &f->o[lo] : NULL;
}

/* um_nreg_lock held, so the object is there: is all of h's data at its place in the process? */
static bool
um_hofk_whole(const struct um_nobj *h)
{
	const vm_object_t object = (vm_object_t)(uintptr_t)h->object;

	return h->moved == 0 && h->fly == 0 && h->mhi == 0 && !h->whole && !h->lost && object->resident_page_count == 0 && !object->pager_created;
}

/* list entries, records and pieces of the map. The gate is up, so none is added; false: they changed in between, or cannot be had. A program can
   have any number of them, and kalloc panics on a large Z_NOFAIL: no list (nomem), no clone */
static bool
um_hofk_list(struct um_hofk *f, vm_map_t map)
{
	uint32_t n, k = 0;

	n = um_hofk_entries(map, NULL, 0);
	if (n != 0) {
		f->e = kalloc_type(struct um_hofk_e, n, Z_WAITOK | Z_ZERO);
		if (f->e == NULL) {
			f->nomem = true;
			return false;
		}
		f->ne = f->ea = n;
		if (um_hofk_entries(map, f->e, n) != n) {
			return false;
		}
	}
	n = um_pmap_hosted_list(f->pmap, NULL, 0);
	if (n != 0) {
		f->p = kalloc_data(n * sizeof(*f->p), Z_WAITOK | Z_ZERO);
		if (f->p == NULL) {
			f->nomem = true;
			return false;
		}
		f->np = n;
		if (um_pmap_hosted_list(f->pmap, f->p, n) != n) {
			return false;
		}
	}
	if (f->ne == 0 || f->np == 0) {
		return true;
	}
	n = 0;
	um_nreg_take();
	for (struct um_nobj *h = um_nreg_of_pmap(f->pmap); h != NULL; h = h->pnext) {
		n += h->kind == &um_kind_hosted && h->pmap == f->pmap;
	}
	um_nreg_drop();
	if (n == 0) {
		return false;
	}
	f->o = kalloc_type(struct um_hofk_o, n, Z_WAITOK | Z_ZERO);
	if (f->o == NULL) {
		f->nomem = true;
		return false;
	}
	f->no = n;
	um_nreg_take();
	for (struct um_nobj *h = um_nreg_of_pmap(f->pmap); h != NULL && k <= n; h = h->pnext) {
		if (h->kind != &um_kind_hosted || h->pmap != f->pmap) {
			continue;
		}
		if (k++ == n) {
			break;
		}
		struct um_hofk_o *const o = &f->o[k - 1];
		*o = (struct um_hofk_o){ .object = h->object, .va = h->va, .size = h->size, .pa = h->pa, .sh = h->sh, .grow = h->grow, .alias = (uint16_t)(h->tag & 0xff),
			.why = um_hofk_whole(h) ? UM_HOFK_ODD_NONE : UM_HOFK_ODD_PAGES };
		memcpy(o->seen, h->seen, sizeof(o->seen));
	}
	um_nreg_drop();
	if (k != n) {
		return false;
	}
	/* by object: a heap sort, there can be thousands */
	for (uint32_t end = n, root = n / 2; end > 1;) {
		struct um_hofk_o t;
		if (root > 0) {
			root--;
		} else {
			end--;
			t = f->o[0];
			f->o[0] = f->o[end];
			f->o[end] = t;
		}
		for (uint32_t i = root, j; (j = 2 * i + 1) < end; i = j) {
			j += j + 1 < end && (uintptr_t)f->o[j].object < (uintptr_t)f->o[j + 1].object;
			if ((uintptr_t)f->o[i].object >= (uintptr_t)f->o[j].object) {
				break;
			}
			t = f->o[i];
			f->o[i] = f->o[j];
			f->o[j] = t;
		}
	}
	n = 0;
	for (uint32_t i = 0; i < f->ne; i++) {
		struct um_hofk_o *const o = um_hofk_find(f, f->e[i].object);
		if (o == NULL) {
			continue;               /* memory of another kind, or gone already */
		}
		f->e[n] = f->e[i];
		struct um_hofk_e *const e = &f->e[n++];
		if (e->start - e->off != o->va || e->end - o->va > o->size) {
			return false;
		}
		e->o = (uint32_t)(o - f->o);
		o->n++;
		o->why = o->why != UM_HOFK_ODD_NONE ? o->why : e->why;
	}
	f->ne = n;
	for (uint32_t i = 0; i < f->ne; i++) {          /* each entry has one reference, and nobody else any */
		struct um_hofk_o *const o = &f->o[f->e[i].o];
		o->why = o->why == UM_HOFK_ODD_NONE && o->n != f->e[i].refs ? UM_HOFK_ODD_REFS : o->why;
	}
	/* what of each piece shows through an entry that the child gets. A piece without an entry is being unmapped */
	f->c = kalloc_data((f->np + f->ea) * sizeof(*f->c), Z_WAITOK | Z_ZERO);
	f->co = kalloc_data((f->np + f->ea) * sizeof(*f->co), Z_WAITOK | Z_ZERO);
	if (f->c == NULL || f->co == NULL) {
		f->nomem = true;
		return false;
	}
	for (uint32_t i = 0, j = 0; i < f->ne && j < f->np;) {
		const struct um_hofk_e *const e = &f->e[i];
		struct um_hofk_o *const o = &f->o[e->o];
		const uint64_t s = MAX(e->start, f->p[j][0]), t = MIN(e->end, f->p[j][1]);
		if (s < t) {
			if (f->p[j][2] != o->pa + (f->p[j][0] - o->va)) {
				return false;
			}
			if (e->copy && (f->p[j][3] & UM_HP_ZERO) == 0) {        /* a zero piece: a hole for the child, not cloned */
				f->c[f->nc][0] = s;
				f->c[f->nc][1] = t;
				f->c[f->nc][2] = o->pa + (s - o->va);
				f->c[f->nc][3] = f->p[j][3];
				f->co[f->nc++] = e->o;
				o->bytes += t - s;
			}
		}
		if (e->end <= f->p[j][1]) {
			i++;
		} else {
			j++;
		}
	}
	return true;
}

/* nothing happened to the pieces, and to the records: no step was given to stock, no page went to an object */
static bool
um_hofk_same(const struct um_hofk *f)
{
	bool ok = um_pmap_hosted_same(f->pmap, f->p, f->np);
	uint32_t n = 0;

	um_nreg_take();
	for (struct um_nobj *h = um_nreg_of_pmap(f->pmap); h != NULL && ok; h = h->pnext) {
		if (h->kind != &um_kind_hosted || h->pmap != f->pmap) {
			continue;
		}
		const struct um_hofk_o *const o = um_hofk_find(f, h->object);
		if (o == NULL || o->n == 0) {
			continue;               /* no entry when it was listed: the loop would have met one that came later */
		}
		ok = o->pa == h->pa && memcmp(o->seen, h->seen, sizeof(o->seen)) == 0 && um_hofk_whole(h);
		n++;
	}
	um_nreg_drop();
	for (uint32_t i = 0; i < f->no && ok; i++) {
		n -= f->o[i].n != 0;
	}
	return ok && n == 0;
}

static bool
um_hofk_can(pmap_t pmap)
{
	const uint64_t as = um_pmap_ip(pmap);

	return as != 0 && um_ip_self != NULL && um_ip_self(as) == 1;
}

struct um_hofk *
um_hofk_begin(vm_map_t map)
{
	const pmap_t pmap = vm_map_pmap(map);
	uint64_t bytes = 0;
	uint32_t ranges = 0;
	int why = -1;

	if (!um_hosted_on || um_ip_clone_op == NULL || os_atomic_load(&um_ho_n, relaxed) == 0 || !um_ho_mine(pmap) || current_map() != map ||
	    um_pmap_hosted_bytes(pmap) == 0) {
		return NULL;
	}
	if (!um_hofk_can(pmap)) {
		os_atomic_inc(&um_hofk_st[1], relaxed);
		return NULL;
	}
	if (um_hosted_fork_min_kb != 0) {
		um_nreg_take();
		const struct um_ho_acct *a = um_ho_count(pmap->ledger, UM_HO_C_FORK);
		const uint64_t held = a != NULL ? a->bound - MIN(a->bound, a->untouched) : 0;
		um_nreg_drop();
		if (held < (uint64_t)um_hosted_fork_min_kb << 10) {
			os_atomic_inc(&um_hofk_small, relaxed);
			return NULL;
		}
	}
	if (um_ho_fatal(current_task())) {
		os_atomic_inc(&um_hofk_st[18], relaxed);
		return NULL;
	}
	um_hosted_sweep_now(map);
	if (um_hosted_exact != 0) {             /* the child is charged all of it at once */
		um_nreg_take();
		const struct um_ho_acct *a = um_ho_acct(pmap->ledger, false);
		const uint64_t need = a != NULL ? a->bound : 0;
		um_nreg_drop();
		(void)um_ho_wait(need, UM_HO_W_FORK);
	}
	struct um_hofk *f = kalloc_type(struct um_hofk, Z_WAITOK | Z_ZERO | Z_NOFAIL);
	f->pmap = pmap;
	f->gate = 1 + (int)um_ho_gate_of(map);
	um_nreg_take();
	um_ho_gate[f->gate - 1]++;
	while (um_ho_folding[f->gate - 1] != 0) {       /* one that began before: it sees the gate at its next record, and waits for nobody who waits here */
		um_nreg_drop();
		mutex_pause(1);
		um_nreg_take();
	}
	um_nreg_drop();
	if (__improbable(um_hand_on) && !um_hand_back_map(map, 0, ~0ull)) {     /* handed-over pages back under the gate, so none comes meanwhile */
		um_hosted_end(f->gate);
		kfree_type(struct um_hofk, f);
		return NULL;                    /* the old way tries again and fails the fork if pages are left */
	}
	for (int try = 0;; try++) {
		uint32_t odd = 0;
		const bool listed = um_hofk_list(f, map);
		for (uint32_t i = 0; i < f->ne && listed && f->o != NULL; i++) {
			const uint8_t w = f->o[f->e[i].o].why;
			if (w != UM_HOFK_ODD_NONE) {
				odd++;
				if (try == 0) {
					os_atomic_inc(&um_hofk_st[19 + w], relaxed);
					(void)um_hosted_range(map, f->e[i].start, f->e[i].end, UM_HO_FORK);
				}
			}
		}
		if (listed && odd == 0) {
			break;
		}
		os_atomic_add(&um_hofk_st[4], odd, relaxed);
		if (try != 0 || f->nomem) {
			why = f->nomem ? 28 : 3;
			break;
		}
		um_hofk_clear(f);
	}
	for (uint32_t i = 0; i < f->nc && why < 0; i++) {
		bytes += f->c[i][1] - f->c[i][0];
		ranges += i == 0 || f->c[i][0] != f->c[i - 1][1];
	}
	if (why < 0) {
		why = f->nc == 0 ? 2 : ranges > UM_IP_CLONE_MAX ? 15 : !um_ho_vm_room(bytes) ? 16 : um_ho_near_limit(0) ? 17 : um_ho_fatal(current_task()) ? 18 :
		    !um_kb_ip_spare() ? 19 : -1;
	}
	if (why < 0) {
		/* before any entry is locked; entries that come later than this many spoil the clone */
		f->map = map;
		f->room = map->hdr.nentries + 256;
		f->d = kalloc_type(struct um_hofk_d, f->room, Z_WAITOK | Z_ZERO);
		f->h = kalloc_type(struct vm_map_entry *, f->room, Z_WAITOK | Z_ZERO);
		why = f->d == NULL || f->h == NULL ? 28 : 13;
		for (uint32_t i = 0; i < UM_HOFK_SLOTS && why == 13; i++) {
			if (os_atomic_cmpxchg(&um_hofk_act[i].th, THREAD_NULL, current_thread(), acq_rel)) {
				um_hofk_act[i].f = f;
				return f;
			}
		}
	}
	os_atomic_inc(&um_hofk_st[why], relaxed);
	um_hosted_end(f->gate);
	um_hofk_clear(f);
	kfree_type(struct um_hofk, f);
	return NULL;
}

void
um_hofk_end(struct um_hofk *f)
{
	for (uint32_t i = 0; i < UM_HOFK_SLOTS; i++) {
		if (os_atomic_load(&um_hofk_act[i].th, relaxed) == current_thread()) {
			um_hofk_act[i].f = NULL;
			os_atomic_store(&um_hofk_act[i].th, THREAD_NULL, release);
		}
	}
	um_hosted_end(f->gate);
	um_hofk_clear(f);
	kfree_type(struct um_hofk, f);
}

/* the child's own record and object for one of the parent's; its memory comes with the address space. false: no room in the accounts */
static bool
um_hofk_object(pmap_t pmap, vm_map_serial_t serial, struct um_hofk_o *o)
{
	struct um_nobj *h = kalloc_type(struct um_nobj, Z_WAITOK | Z_ZERO | Z_NOFAIL);
	const vm_object_t object = vm_object_allocate(o->size, serial);

	h->pmap = pmap;
	h->kind = &um_kind_hosted;
	h->va = o->va;
	h->size = o->size;
	h->sh = o->sh;
	h->grow = o->grow;
	memcpy(h->seen, o->seen, sizeof(h->seen));
	h->pa = o->cpa = os_atomic_add_orig(&um_ho_next, o->size, relaxed);
	h->object = object;
	/* no marks for a malloc zone: in stock too the child gets the copy that the delayed copy made, a plain object (vm_object_copy_delayed) */
	vm_object_lock(object);
	um_nreg_take();
	const bool ok = um_ho_charge(h, o->bytes, o->bytes);
	if (ok) {
		um_nreg_add_locked(h, o->alias);
		os_atomic_inc(&um_ho_n, relaxed);
	}
	um_nreg_drop();
	object->um_native = ok;
	vm_object_unlock(object);
	if (!ok) {
		vm_object_deallocate(object);
		kfree_type(struct um_nobj, h);
		return false;
	}
	const uint64_t live = os_atomic_add(&um_ho_live, o->size, relaxed);
	os_atomic_max(&um_ho_peak, live, relaxed);
	o->own = object;
	return true;
}

/* child: the map vm_map_fork made, without the listed ranges. false: the caller throws it away and forks the old way */
bool
um_hofk_finish(struct um_hofk *f, vm_map_t child)
{
	const pmap_t pmap = vm_map_pmap(child);
	uint64_t as = 0, ns = 0, bytes = 0;
	int why = 5;

	if (f->bad || f->seen != f->ne) {
		goto out;
	}
	why = 7;
	if (!um_hofk_same(f)) {
		goto out;                       /* changed already: spare us the clone */
	}
	uint32_t nr = 0;
	uint64_t (*rr)[2] = kalloc_data(f->nc * sizeof(*rr), Z_WAITOK | Z_ZERO);
	if (rr == NULL) {
		why = 28;
		goto out;
	}
	for (uint32_t i = 0; i < f->nc; i++) {
		if (nr != 0 && rr[nr - 1][1] == f->c[i][0]) {
			rr[nr - 1][1] = f->c[i][1];
		} else {
			rr[nr][0] = f->c[i][0];
			rr[nr++][1] = f->c[i][1];
		}
		bytes += f->c[i][1] - f->c[i][0];
	}
	const uint64_t t0 = mach_absolute_time();
	const int64_t rc = um_ip_clone_op(&as, um_pmap_ip(f->pmap), rr, nr);
	absolutetime_to_nanoseconds(mach_absolute_time() - t0, &ns);
	kfree_data(rr, f->nc * sizeof(*rr));
	why = 6;
	if (rc < 0) {
		goto out;
	}
	/* as listed now: then it was so all the time, and the clone has all of it as it was at one moment. The rest is of that moment too: nobody
	   could write to it since the second pass came by (um_hofk_next), and what the first pass copied has not been written */
	why = 7;
	if (!um_hofk_same(f)) {
		goto out;
	}
	why = 23;
	if (!um_hofk_calm(f, child)) {
		goto out;
	}
	um_hofk_unhold(f);
	why = 8;
	bool ok = true;
	for (uint32_t i = 0; i < f->no && ok; i++) {
		ok = f->o[i].bytes == 0 || um_hofk_object(pmap, child->serial_id, &f->o[i]);
	}
	for (uint32_t i = 0; i < f->nc && ok; i++) {
		const struct um_hofk_o *const o = &f->o[f->co[i]];
		f->c[i][2] = o->cpa + (f->c[i][2] - o->pa);
	}
	if (ok && um_pmap_hosted_adopt(pmap, as, f->c, f->nc)) {
		as = 0;                         /* the child's now */
		for (uint32_t i = 0; i < f->ne && ok; i++) {
			if (!f->e[i].copy) {
				continue;
			}
			/* a record of which nothing is there yet: new memory for the child, no record */
			const vm_object_t o = (vm_object_t)f->o[f->e[i].o].own;
			if (o != VM_OBJECT_NULL) {
				vm_object_reference(o);
			}
			if (um_hofk_enter(child, &f->e[i], o) != KERN_SUCCESS) {
				vm_object_deallocate(o);
				ok = false;
			}
		}
		why = ok ? 0 : 8;
		um_nreg_take();
		struct um_ho_acct *a[2] = { um_ho_acct(pmap->ledger, false), um_ho_acct(f->pmap->ledger, false) };
		for (int i = 0; i < 2; i++) {
			if (a[i] != NULL) {
				a[i]->cloned = true;
				a[i]->notown = a[i]->bound;
				a[i]->hinted = a[i]->hinted || (a[1] != NULL && a[1]->hinted);
				if (i == 0 && a[1] != NULL) {   /* the pages are shared; whoever lives longer has them */
					um_ho_lazy_set(a[0], MIN(a[1]->lazy, a[0]->bound));
				}
			}
		}
		um_nreg_drop();
	}
	for (uint32_t i = 0; i < f->no; i++) {
		vm_object_deallocate((vm_object_t)f->o[i].own);         /* the entries have theirs */
	}
out:
	um_hofk_unhold(f);
	if (as != 0 && um_ops->as_destroy(as) == -22 /* EINVAL */) {
		panic("xnu-um hosted: as_destroy of a clone: stale handle");
	}
	os_atomic_inc(&um_hofk_st[why], relaxed);
	if (why == 0) {
		os_atomic_add(&um_hofk_st[9], f->nc, relaxed);
		os_atomic_add(&um_hofk_st[10], bytes, relaxed);
		os_atomic_add(&um_hofk_st[11], ns, relaxed);
		os_atomic_max(&um_hofk_st[12], ns, relaxed);
	}
	return why == 0;
}

#if XNU_UM_TESTS
/* machdep.um.hosted */
int um_hosted_m1_report(char *buf, size_t len);
int
um_hosted_m1_report(char *buf, size_t len)
{
	static const char *const wn[UM_HO_NWHY] = { "fork", "copyin", "remap", "extract", "wire", "protect", "inherit", "purge", "advice",
		                                    "overwrite", "move", "upl", "fault", "shared", "limit" };

	int n = scnprintf(buf, len, "@@M1 bound:%llu ever:%llu cut:%llu present:%llu counts:%llu maxns:%llu critical:%llu warned:%llu critpid:%llu warnpid:%llu lookpid:%llu lookall:%llu lookthere:%llu lastall:%llu lastthere:%llu over:%llu old:%llu "
	    "boundonly:%llu presentpeak:%llu zones:%llu zonesno:%llu fatal:%llu fatalref:%llu fatalno:%llu fatalbytes:%llu fatalback:%llu held:%llu heldno:%llu prepmax:%llu lockmax:%llu takemax:%llu @@TB", um_ho_m1[0], um_ho_m1[1], um_ho_m1[2], um_ho_m1[3], um_ho_m1[6], um_ho_m1[7],
	    um_fp_cb[0], um_fp_cb[1], um_fp_cb[2], um_fp_cb[3], um_ho_first[0], um_ho_first[1], um_ho_first[2],
	    um_ho_last[0], um_ho_last[1], um_ho_m1[9], um_ho_m1[10], um_ho_m1[11], um_ho_m1[12], um_ho_m1[13], um_ho_m1[14],
	    um_ho_fat[0], um_ho_fat[1], um_ho_fat[2], um_ho_fat[3], um_ho_fat[4], um_ho_held_st[0], um_ho_held_st[1], um_ho_prep_max, um_hosted_take_wait, um_nr_st[10]);
	for (uint32_t i = 0; i < UM_HO_NWHY; i++) {     /* pages taken back: all / of malloc zones */
		if (um_ho_whyp[i][0] != 0) {
			n += scnprintf(buf + n, len - (size_t)n, " %s:%llu/%llu", wn[i], um_ho_whyp[i][0], um_ho_whyp[i][1]);
		}
	}
	n += scnprintf(buf + n, len - (size_t)n, " @@SP quick:%llu noquick:%llu count:%llu/%llu lock:%llu/%llu advise:%llu/%llu", um_ho_qk[0], um_ho_qk[1],
	    um_ho_sp[0][0], um_ho_sp[0][1], um_ho_sp[1][0], um_ho_sp[1][1], um_ho_sp[2][0], um_ho_sp[2][1]);
	static const char *const cn[UM_HO_C_N] = { "read", "peak", "delete", "grant", "all", "limit", "fork", "look" };
	n += scnprintf(buf + n, len - (size_t)n, " @@NB copyin:%llu overwrite:%llu purge:%llu", um_hosted_bytes_n[0], um_hosted_bytes_n[1], um_hosted_bytes_n[2]);
	n += scnprintf(buf + n, len - (size_t)n, " @@WC skipped:%llu skipbytes:%llu", um_ho_skip[0], um_ho_skip[1]);
	for (uint32_t i = 0; i < UM_HO_C_N; i++) {      /* counts/sum/longest, ns */
		n += scnprintf(buf + n, len - (size_t)n, " %s:%llu/%llu/%llu", cn[i], um_ho_cw[i][0], um_ho_cw[i][1], um_ho_cw[i][2]);
	}
	static const char *const hn[UM_HA_N_N] = { "adopted", "steps", "raised", "pages", "kib", "gated", "limit", "room", "shared", "chain", "paged", "page", "mixed",
		                                    "refused", "sweeps", "noslot", "again", "givens", "file", "purge", "signed", "deep", "many", "zero_kib" };
	n += scnprintf(buf + n, len - (size_t)n, " @@HA");
	for (uint32_t i = 0; i < UM_HA_N_N; i++) {
		n += scnprintf(buf + n, len - (size_t)n, " %s:%llu", hn[i], um_ha_n[i]);
	}
	return n;
}

/* every task counted both ways, the quick figure before and after the scan. short: the scan found more than both quick ones (must be 0) */
/* zero pieces of the calling task, and of all tasks with an account: present must be 0 */
int um_hosted_zero_report(char *buf, size_t len);
int
um_hosted_zero_report(char *buf, size_t len)
{
	uint64_t me[4] = { 0 }, all[4] = { 0 };

	um_pmap_hosted_zero(vm_map_pmap(current_task()->map), me);
	um_nreg_take();
	for (uint32_t i = 0; i < UM_HO_AC; i++) {
		const pmap_t pmap = um_ho_ac[i].bound != 0 ? um_ho_ac[i].pmap : PMAP_NULL;

		if (pmap == PMAP_NULL || !um_pmap_pin(pmap)) {
			continue;
		}
		um_nreg_drop();
		um_pmap_hosted_zero(pmap, all);
		um_nreg_take();
		um_pmap_unpin(pmap);
	}
	um_nreg_drop();
	return scnprintf(buf, len, "me pieces:%llu kib:%llu present:%llu of:%llu all pieces:%llu kib:%llu present:%llu of:%llu again:%llu/%llu/%llu", me[0], me[1] >> 10, me[2], me[3], all[0],
	           all[1] >> 10, all[2], all[3], os_atomic_load(&um_hz_again[0], relaxed), os_atomic_load(&um_hz_again[1], relaxed), os_atomic_load(&um_hz_again[2], relaxed));
}

int um_hosted_qdiff_report(char *buf, size_t len);
int
um_hosted_qdiff_report(char *buf, size_t len)
{
	uint64_t n = 0, bad = 0, shrt = 0, over = 0, scan = 0, quick = 0;

	um_nreg_take();
	for (uint32_t i = 0; i < UM_HO_AC; i++) {
		const pmap_t pmap = um_ho_ac[i].bound != 0 ? um_ho_ac[i].pmap : PMAP_NULL;
		uint64_t at = 0, e = 0;
		int r;

		if (pmap == PMAP_NULL || !um_pmap_pin(pmap)) {
			continue;
		}
		um_nreg_drop();
		const int64_t q1 = um_pmap_hosted_anon(pmap);
		do {
			r = um_pmap_hosted_present(pmap, &at, UINT64_MAX, &e, false, 0, NULL);
		} while (r > 0);
		const int64_t q2 = um_pmap_hosted_anon(pmap);
		um_nreg_take();
		um_pmap_unpin(pmap);
		if (q1 < 0 || q2 < 0 || r < 0) {
			bad++;
			continue;
		}
		const uint64_t lo = (uint64_t)MIN(q1, q2), hi = (uint64_t)MAX(q1, q2);
		n++;
		scan += e;
		quick += lo;
		shrt = MAX(shrt, e - MIN(e, hi));
		over = MAX(over, lo - MIN(lo, e));
	}
	um_nreg_drop();
	return scnprintf(buf, len, "@@QD tasks:%llu failed:%llu scan:%llu quick:%llu short:%llu mostover:%llu", n, bad, scan, quick, shrt, over);
}

int um_hosted_cb_report(char *buf, size_t len);
int
um_hosted_cb_report(char *buf, size_t len)
{
	const uint32_t n = os_atomic_load(&um_fp_ev_n, relaxed);
	int k = scnprintf(buf, len, "@@CB %u", n);

	for (uint32_t i = n > 32 ? n - 32 : 0; i < n; i++) {
		const struct um_fp_ev *e = &um_fp_ev[i % UM_FP_EV];
		k += scnprintf(buf + k, len - (size_t)k, " %u:%d:%c:%lld:%lld:%llu", i, e->pid, e->what, e->bytes >> 10, e->limit >> 10, e->ns / NSEC_PER_MSEC);
	}
	return k;
}

int
um_hosted_report(char *buf, size_t len)
{
	static const char *const wn[UM_HO_NWHY] = { "fork", "copyin", "remap", "extract", "wire", "protect", "inherit", "purge", "advice",
		                                    "overwrite", "move", "upl", "fault", "shared", "limit" };
	int n = scnprintf(buf, len, "%s objs:%u charged:%llu peak:%llu grant:%llu budget:%llu nomap:%llu copied:%llu empty:%llu "
	    "short:%llu term:%llu termleft:%llu retry:%llu unfinished:%llu gated:%llu refused:%llu error:%llu lost:%llu holdmax_ns:%llu takefail:%llu conv", um_hosted_on ? "on" : "off", um_ho_n, um_ho_live,
	    um_ho_peak, um_ho_st[0], um_ho_st[1], um_ho_st[2], um_ho_st[3], um_ho_st[4], um_ho_st[5], um_ho_st[6], um_ho_st[7],
	    um_ho_st[8], um_ho_st[9], um_ho_st[10], um_ho_st[11], um_ho_st[12], um_ho_st[13], um_ho_st[14], um_ho_st[15]);

	for (uint32_t i = 0; i < UM_HO_NWHY; i++) {
		n += scnprintf(buf + n, len - (size_t)n, " %s:%llu", wn[i], um_ho_why[i]);
	}
	n += scnprintf(buf + n, len - (size_t)n, " deleted:%llu kept:%llu lowall:%llu delcalls:%llu takes:%llu takefail:%llu takemax_ns:%llu "
	    "direct:%llu", um_nr_st[4], um_nr_st[5], um_nr_st[6], um_nr_st[7], um_nr_st[8], um_nr_st[9], um_nr_st[10], um_nr_st[11]);
	n += scnprintf(buf + n, len - (size_t)n, " @@CH count:%llu countmax_ns:%llu old:%llu countfail:%llu nearlimit:%llu check:%llu below:%llu "
	    "checkfail:%llu mapped:%llu noslot:%llu settled:%llu owed:%u "
	    "counthold_ns:%llu again:%llu predelete:%llu foreign:%llu nocover:%llu/%llu", um_ho_cs[0], um_ho_cs[1], um_ho_cs[2], um_ho_cs[3], um_ho_cs[4],
	    um_ho_cs[5], um_ho_cs[6], um_ho_cs[7], um_ho_cs[8], um_ho_cs[9], um_ho_cs[10], um_ho_owed_n,
	    um_ho_cs[11], um_ho_cs[12], um_ho_cs[13], um_ho_cs[14], um_ho_nocover[0], um_ho_nocover[1]);
	n += scnprintf(buf + n, len - (size_t)n, " @@CS over:%llu notover:%llu unclear:%llu later:%llu maxns:%llu", um_ho_ss[0], um_ho_ss[1],
	    um_ho_ss[2], um_ho_ss[3], um_ho_ss[4]);
	static const char *const fn[UM_HOFK_ST] = { "clone", "away", "limits", "stuck", "converted", "entries", "nohost", "ranges", "setup", "n", "bytes",
		                            "ns", "maxns", "noslot", "stock", "toomany", "room", "nearlimit", "fatal", "nospare", "oddpages", "oddentry", "oddrefs", "written",
		                            "held", "heldn", "held_ns", "heldmax_ns", "nomem" };
	n += scnprintf(buf + n, len - (size_t)n, " @@LH n:%llu sum_ns:%llu off1ms:%llu offmax_ns:%llu on1ms:%llu onmax_ns:%llu onat:%llu offat:%llu",
	    um_nreg_st[0], um_nreg_st[1], um_nreg_st[2], um_nreg_st[3], um_nreg_st[4], um_nreg_st[5], um_nreg_st[6], um_nreg_st[7]);
	for (int i = 0; i < 8 && um_nreg_at[i][0] != 0; i++) {
		n += scnprintf(buf + n, len - (size_t)n, " L%llu:%llu/%llu", um_nreg_at[i][0], um_nreg_at[i][1], um_nreg_at[i][2]);
	}
	n += scnprintf(buf + n, len - (size_t)n, " parts:%llu wholes:%llu gonemax:%u @@LZ now:%llu peak:%llu capped:%llu looks:%llu rounds:%llu @@HP paused:%llu wholemax_ns:%llu @@AV free:%llu bytes:%llu dropped:%llu settle:%llu refused:%llu lazy:%llu lazyfail:%llu maxns:%llu ns:%llu",
	    um_ho_parts, um_ho_wholes, um_ho_gone_max, um_ho_lazy, um_ho_lazy_peak, um_ho_lz[0], um_ho_lz[1], um_ho_lz[2], um_ho_paused, um_ho_whole_max, um_ho_av[0], um_ho_av[1], um_ho_av[2], um_ho_av[3], um_ho_av[4], um_ho_av[5], um_ho_av[6], um_ho_av[7], um_ho_av[8]);
	static const char *const en[18] = { "waits", "waitmax_ns", "wait_ns", "gaveup", "killed", "folds", "foldbytes", "unfolded", "putoff", "refused", "filled", "short", "rounds",
		                            "stock", "foldmax_ns", "fillfail", "nocount", "nowait" };
	n += scnprintf(buf + n, len - (size_t)n, " @@BL exact:%u open:%llu cover:%llu", um_hosted_exact, um_ho_open_all(), um_ho_cover);
	for (uint32_t i = 0; i < 18; i++) {
		n += scnprintf(buf + n, len - (size_t)n, " %s:%llu", en[i], um_ho_ex[i]);
	}
	uint64_t used = 0;
	um_nreg_take();
	for (uint32_t i = 0; i < UM_HO_AC; i++) {
		const struct um_ho_acct *a = um_ho_ac[i].bound != 0 ? um_ho_count(um_ho_ac[i].ledger, UM_HO_C_ALL) : NULL;
		used += a != NULL ? a->bound - MIN(a->bound, a->untouched) : 0;
	}
	um_nreg_drop();
	n += scnprintf(buf + n, len - (size_t)n, " @@US used:%llu made:%llu madebytes:%llu bylimit:%llu openmax:%llu", used, um_ho_us[0], um_ho_us[1],
	    um_ho_us[2], um_ho_us[3]);
	n += scnprintf(buf + n, len - (size_t)n, " @@CF small:%llu", um_hofk_small);
	for (uint32_t i = 0; i < UM_HOFK_ST; i++) {
		n += scnprintf(buf + n, len - (size_t)n, " %s:%llu", fn[i], um_hofk_st[i]);
	}
	return n;
}
#endif /* XNU_UM_TESTS */

#include "um_fs_hosted.h"       /* private file mappings (um_fs.h) */
