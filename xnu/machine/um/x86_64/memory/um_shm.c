/*
 * um_shm.c - shared anonymous memory, memory entries and purgeable memory whose pages Linux owns (boot-arg um_shm=1, off by default, in-process
 * mode only).
 *
 * One range ("slot") of the native window per VM object. A page has one home: while its bit in r->bits is clear it is the window page and is
 * never resident in the object; once the bit is set it is XNU's for good, and the window page is empty. So:
 *  - the bit is set, and the page taken out of every page map, before XNU can put a page at that offset (um_shm_take, called by every
 *    path that finds the offset absent);
 *  - a page map gets a range only over clear bits, with the rights of the entry it was asked through.
 * Locks: map entry (shared) > object (exclusive) > the record's own lock > um_shm_lock, and the record's own > pmap lock.
 * Nobody has the locks of two records. The bits change under the object lock and the record's, so either is enough to read
 * them. The charges are under the record's lock alone: pmap_destroy and the settling thread have no object.
 * um_shm_lock is the only one all programs share. It is for the lists: all records, and the records of each page map. It is
 * held for a few instructions, and never while a page is copied or the host is asked. A list of page maps (r->maps)
 * changes under the record's lock and um_shm_lock, so either is enough to read it.
 * Who comes to a record through a list counts as its user (um_shm_step, um_shm_put). One whose object and page maps are
 * gone is freed by its last user.
 * A range is open from its mapping on: the call that maps shared, named or purgeable memory gives the slot and all of
 * the entry to the task (um_shm_open),
 * and no first touch comes here. This memory comes on top of MEM, as that of um_hosted.c: no balloon follows it. Memory
 * that a fork, a remap or a change
 * of rights made this kind's comes at its first touch (um_shm_fault), an entry at a time.
 * Code-signing state (validated, tainted, nx, mapped executable) belongs to a vm_page, and only XNU sets it. An object with such a page is not
 * taken (signed); one that was taken goes back whole before a page of it can get one (um_native_home). A window page never has any.
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#define SHM_HOWMANY(x, y) (((x) + (y) - 1) / (y))
#define VM_UNSAFE_TYPES 1
#include <mach/mach_types.h>
#include <kern/kern_types.h>
#include <kern/kalloc.h>
#include <kern/ledger.h>
#include <kern/locks.h>
#include <kern/misc_protos.h>
#include <kern/sched_prim.h>
#include <kern/startup.h>
#include <kern/task.h>
#include <kern/thread.h>
#include <os/atomic_private.h>
#include <vm/pmap.h>
#include <vm/vm_fault_internal.h>
#include <vm/vm_map_internal.h>
#include <vm/vm_map_lock_internal.h>
#include <vm/vm_object_internal.h>
#include <vm/vm_page_internal.h>
#include <um/hostops.h>
#include <um/hostops_b.h>
#include "um_private.h"
#include "um_native_kind.h"
#include "um_shm.h"
#include "um_hosted.h"

static TUNABLE(uint32_t, um_shm_arg, "um_shm", 0);
extern uint32_t um_ip_on;               /* in-process mode */
extern bool um_native_use(void);
extern int64_t (*um_mapped_present_op)(um_as_t as, const uint64_t (*r)[2], uint32_t n);
bool um_shm_on;

extern int64_t um_native_alloc(uint64_t size, uint64_t *pa);
extern void um_native_free(uint64_t pa, uint64_t size);
extern int64_t um_native_resident(uint64_t pa, uint64_t size, uint8_t *vec);
extern bool um_pmap_dying(pmap_t pmap);
extern uint32_t um_pmap_ho_owner(pmap_t pmap, int *pid, int missed);
extern task_t um_hosted_task_of_pid(int pid);

/* what one ledger was charged for one thing: bytes in each entry that is not 0 */
struct um_shm_chg {
	ledger_t          l;            /* referenced */
	ledger_entry_id_t id[3];
	uint64_t          bytes;
};
#define SHM_MOVE_MAX (1ull << 30)       /* larger, and with pages already: not taken (4 bytes of list per page of its size) */
#define SHM_BACK 8              /* places in one task where a page that goes back to XNU stays mapped; at more it faults */
#define SHM_RUNS 4              /* a page map can show an object at several places: mapped runs followed at once while it is taken */
#define SHM_NOT_ASKED (-2)
#define SHM_LEAVES 32           /* a page that more mappings have than this: its object is not taken */
struct um_shm_run {
	uint64_t           va, pg, n;
};
struct um_shm_map {
	struct um_shm_map *next;
	struct um_shm_map *pnext;       /* the others of this pmap; um_shm_lock */
	struct um_shm     *r;
	pmap_t             pmap;
	struct um_shm_chg  c;
	uint64_t          *owed;        /* pages it had mapped when the object was taken: charged while it has them mapped, present or
	                                 * not: the host can drop its page table entries later. Stays as long as the record. NULL: none */
	uint64_t           held;        /* what of this object is in um_shm_held of pmap */
	bool               alt;
	bool               tell;        /* um_shm_ask: its task is owed a footprint callback; um_shm_tell tells it */
	int64_t            asked;       /* um_shm_ask only: the answer, -1: none, SHM_NOT_ASKED: not a question of this one */
	uint32_t           nrun;
	int                nback;        /* um_shm_take only: the places that have the page */
	uint64_t           back[SHM_BACK];
	struct um_shm_run  run[SHM_RUNS];       /* um_shm_adopt only */
};
struct um_shm {
	struct um_nobj     n;           /* first: the registry's record */
	struct um_shm     *next;        /* all records, by id; um_shm_lock */
	lck_mtx_t          lock;
	uint32_t           users;       /* um_shm_lock */
	bool               gone;        /* of no use any more: the last user frees it */
	uint64_t           id;
	uint64_t           npages;
	uint64_t           pulled;      /* bytes taken since the last settling */
	uint64_t          *bits;        /* 1: the page is XNU's */
	ppnum_t           *pns;         /* um_shm_adopt only: the pages that move, by offset */
	struct um_shm_map *maps;
	struct um_shm_chg  own;         /* purgeable and ledger-tagged objects: the owner */
	bool               closed;      /* no more ranges: later writes must fault */
	bool               home;        /* all of it is XNU's, for good: every bit is set. The record only keeps it from being taken again */
	bool               dead;        /* the object is gone; the slot waits for dying page maps */
	bool               asking;      /* um_shm_ask is at the host without the lock: r, its slot, its page map records and their page maps stay */
	bool               waiting;     /* somebody waits for that to end */
	uint32_t           ending;      /* so many of them free r or a record of it: no new question, they go first */
	uint32_t           less;        /* pages taken away or given up, so far: an older answer may count them */
};
static LCK_GRP_DECLARE(um_shm_grp, "um_shm");
static LCK_MTX_DECLARE(um_shm_lock, &um_shm_grp);
#define LIST_LOCK() lck_mtx_lock(&um_shm_lock)
#define LIST_UNLOCK() lck_mtx_unlock(&um_shm_lock)
#define SHM_LOCK(r) lck_mtx_lock(&(r)->lock)
#define SHM_UNLOCK(r) lck_mtx_unlock(&(r)->lock)
#define SHM_LOOK 64     /* so many records are looked at in one hold of um_shm_lock */
static struct um_shm *um_shm_list, **um_shm_tail = &um_shm_list;
static uint64_t um_shm_ids;

enum { UW_FILE, UW_PRIVATE, UW_ZONE, UW_COW, UW_EXEC, UW_WIRED, UW_IOKIT, UW_SPECIAL, UW_OTHER, UW_BLOCKED, UW_ROOM, UW_CLOSED, UW_PAGE, UW_RIGHTS, UW_MAP, UW_SIGNED, UW_OTHERMAP, UW_N };
static const char *const um_shm_wn[UW_N] = { "file", "private", "zone", "cow", "exec", "wired", "iokit", "special", "otherkind", "blocked", "room",
	"closed", "xnupage", "rights", "mapfail", "signed", "othermap" };
static uint64_t um_shm_why[UW_N];
enum { US_ADOPT, US_MOVED, US_KEPT, US_GRANT, US_AGAIN, US_PULL, US_PULLZERO, US_SHORT, US_CLOSE, US_PURGE, US_PURGED, US_DISCARD, US_DROP, US_PARK,
       US_UNPARK, US_BAD, US_PASS, US_CNTFAIL, US_SIGNED, US_HOME, US_LATE, US_SWEEP, US_SWEPT, US_FLAT, US_SWAP,
           US_UNOWED, US_BACK, US_UNBACK, US_LETGO, US_LETWAIT, US_ENDWAIT, US_DYING, US_OPEN, US_MADE, US_TOLD, US_PASSNS, US_PASSMAX, US_N };
static const char *const um_shm_sn[US_N] = { "adopt", "moved", "kept", "grant", "again", "pull", "pullzero", "short", "close", "purge", "purged",
	"discard", "drop", "park", "unpark", "bad", "pass", "cntfail", "signedobj", "home", "late", "sweep", "swept",
	    "flat", "swap", "unowed", "back", "unback", "letgo", "letwait", "endwait", "dying", "open", "made",
	    "told", "pass_ns", "passmax_ns" };
static uint64_t um_shm_st[US_N];
static uint64_t um_shm_live[2];         /* slots, their bytes: back to where it was when all objects are gone */
#define ST(i) os_atomic_inc(&um_shm_st[i], relaxed)

extern const struct um_nkind um_kind_shm;

static inline bool
um_shm_bit(const struct um_shm *r, uint64_t pg)
{
	return (r->bits[pg >> 6] >> (pg & 63)) & 1;
}

/* why a page is XNU's: one byte per page, in the same block behind r->bits; it means something only where the bit is set */
enum { SL_WIRED, SL_BUSY, SL_PAGED, SL_ODD, SL_PULLED, SL_ZERO, SL_SIGNED, SL_N };
static const char *const um_shm_ln[SL_N] = { "wired", "busy", "compressed", "odd", "pulled", "zero", "signed" };
static uint64_t um_shm_lt[SL_N];                /* ever */
#define SHM_BITS(np) (SHM_HOWMANY(np, 64) * sizeof(uint64_t))
#define SHM_BLOCK(np) (SHM_BITS(np) + (np))
#define SHM_WHY(r) ((uint8_t *)(r)->bits + SHM_BITS((r)->npages))

static void
um_shm_set(struct um_shm *r, uint64_t pg, uint8_t why)
{
	r->bits[pg >> 6] |= 1ull << (pg & 63);
	SHM_WHY(r)[pg] = why;
	os_atomic_inc(&um_shm_lt[why], relaxed);
}

/* the record of a locked object, or NULL */
static struct um_shm *
um_shm_of(vm_object_t object)
{
	struct um_nobj *e = object->um_native ? um_nreg_find(object) : NULL;

	return e != NULL && e->kind == &um_kind_shm ? (struct um_shm *)e : NULL;
}

static void
um_shm_punch(uint64_t pa, uint64_t size)
{
	const int64_t e = um_ops->phys_discard(pa, size);

	if (e != 0) {
		panic("xnu-um shm: phys_discard [%#llx, +%#llx) = %lld", pa, size, e);
	}
}

/* ---- the lists ---- */

/* r is in no list and nobody can reach it */
static void
um_shm_free_record(struct um_shm *r)
{
	um_native_free(r->n.pa, r->n.size);     /* punches it */
	kfree_data(r->bits, SHM_BLOCK(r->npages));
	lck_mtx_destroy(&r->lock, &um_shm_grp);
	kfree_type(struct um_shm, r);
}

/* um_shm_lock held: one user less. true: it was the last one of a record that is gone; it has left the list, the caller frees it */
static bool
um_shm_put_locked(struct um_shm *r)
{
	struct um_shm **pp = &um_shm_list;

	if (--r->users != 0 || !r->gone) {
		return false;
	}
	while (*pp != r) {
		pp = &(*pp)->next;
	}
	*pp = r->next;
	if (um_shm_tail == &r->next) {
		um_shm_tail = pp;
	}
	um_shm_live[0]--;
	um_shm_live[1] -= r->n.size;
	return true;
}

static void
um_shm_put(struct um_shm *r)
{
	LIST_LOCK();
	const bool last = um_shm_put_locked(r);
	LIST_UNLOCK();
	if (last) {
		um_shm_free_record(r);
	}
}

static void
um_shm_use(struct um_shm *r)
{
	LIST_LOCK();
	r->users++;
	LIST_UNLOCK();
}

/* does r charge this ledger? r's lock or um_shm_lock held; with the latter alone a hint */
static bool
um_shm_charges(const struct um_shm *r, ledger_t l)
{
	bool y = r->own.l == l;

	for (const struct um_shm_map *m = r->maps; m != NULL && !y; m = m->next) {
		y = m->c.l == l;
	}
	return y;
}

/*
 * The record after r, or the first one for NULL, with the caller as its user; he is no user of r any more. NULL: none
 * up to the id last. mine: it may charge l (any, for LEDGER_NULL), and the caller looks again under its lock. Not
 * mine: only the place to go on from
 */
static struct um_shm *
um_shm_step(struct um_shm *r, ledger_t l, uint64_t last, bool *mine)
{
	LIST_LOCK();
	struct um_shm *n = r == NULL ? um_shm_list : r->next;
	const bool end = r != NULL && um_shm_put_locked(r);

	*mine = l == LEDGER_NULL;
	for (int k = 0; n != NULL && !*mine && n->id <= last; k++) {
		*mine = um_shm_charges(n, l);
		if (*mine || k == SHM_LOOK) {
			break;
		}
		n = n->next;
	}
	if (n != NULL && n->id > last) {
		n = NULL;
	}
	if (n != NULL) {
		n->users++;
	}
	LIST_UNLOCK();
	if (end) {
		um_shm_free_record(r);
	}
	return n;
}

static void um_shm_charge(struct um_shm_chg *c, ledger_t l, const ledger_entry_id_t id[3], uint64_t bytes);

/* m->r locked: a new record of pmap, or one less. It has its ledger before others find it: who reads the figures of a task
 * then waits for the end of an um_shm_adopt that moves its pages. The one taken off is the caller's to uncharge and free;
 * its pmap can be freed from then on, so that is the last use of m->pmap */
static void
um_shm_map_add(struct um_shm *r, struct um_shm_map *m, pmap_t pmap, bool alt)
{
	struct um_shm_map **const pm = um_pmap_shm_maps(pmap);
	const ledger_entry_id_t id[3] = { task_ledgers.phys_mem, task_ledgers.internal,
		                          alt ? task_ledgers.alternate_accounting : task_ledgers.phys_footprint };

	m->r = r;
	m->pmap = pmap;
	m->alt = alt;
	um_shm_charge(&m->c, pmap->ledger, id, 0);
	LIST_LOCK();
	m->next = r->maps;
	r->maps = m;
	m->pnext = *pm;
	*pm = m;
	LIST_UNLOCK();
}

static void
um_shm_map_del(struct um_shm_map **pp)
{
	struct um_shm_map *const m = *pp, **pm = um_pmap_shm_maps(m->pmap);

	LIST_LOCK();
	*pp = m->next;
	while (*pm != m) {
		pm = &(*pm)->pnext;
	}
	*pm = m->pnext;
	LIST_UNLOCK();
}

/* ---- charges (the record's lock held) ---- */

static void
um_shm_charge(struct um_shm_chg *c, ledger_t l, const ledger_entry_id_t id[3], uint64_t bytes)
{
	if (c->l != l || c->id[0] != id[0] || c->id[1] != id[1] || c->id[2] != id[2]) {
		for (int i = 0; i < 3 && c->bytes != 0; i++) {
			if (c->id[i] != 0) {
				ledger_debit(c->l, c->id[i], (ledger_amount_t)c->bytes);
			}
		}
		if (l != LEDGER_NULL) {
			ledger_reference(l);
		}
		if (c->l != LEDGER_NULL) {
			ledger_dereference(c->l);
		}
		*c = (struct um_shm_chg){ .l = l, .id = { id[0], id[1], id[2] } };
	}
	if (l == LEDGER_NULL || bytes == c->bytes) {
		return;
	}
	for (int i = 0; i < 3; i++) {
		if (id[i] == 0) {
			continue;
		}
		if (bytes > c->bytes) {
			ledger_credit(l, id[i], (ledger_amount_t)(bytes - c->bytes));
		} else {
			ledger_debit(l, id[i], (ledger_amount_t)(c->bytes - bytes));
		}
	}
	c->bytes = bytes;
}

static void
um_shm_uncharge(struct um_shm_chg *c)
{
	const ledger_entry_id_t none[3] = { 0, 0, 0 };

	um_shm_charge(c, LEDGER_NULL, none, 0);
}

static uint64_t
um_shm_slot_bytes(struct um_shm *r, uint64_t old)
{
	const int64_t n = um_native_resident(r->n.pa, r->n.size, NULL);

	if (n < 0) {
		ST(US_CNTFAIL);
		return old;
	}
	return (uint64_t)n << PAGE_SHIFT;
}

/* the owner as the object says now (object locked) */
static void
um_shm_owner(struct um_shm *r, vm_object_t object)
{
	const ledger_t l = VM_OBJECT_LEDGER(object);
	ledger_entry_id_t id[3] = { 0, 0, 0 };

	if (l == LEDGER_NULL) {
		um_shm_uncharge(&r->own);
		return;
	}
	const vmo_ledgers_t v = vm_object_ledger_tag_ledgers(object);
	if (object->purgable == VM_PURGABLE_VOLATILE || object->purgable == VM_PURGABLE_EMPTY) {
		id[0] = v.vmo_volatile;
	} else {
		id[0] = v.vmo_nonvolatile;
		id[1] = v.vmo_footprint;
	}
	um_shm_charge(&r->own, l, id, um_shm_slot_bytes(r, r->own.bytes));
}

static void
um_shm_held_set(struct um_shm_map *m, uint64_t bytes)
{
	if (m->held != bytes) {
		um_pmap_shm_count(m->pmap, (int64_t)(bytes - m->held));
		m->held = bytes;
	}
}

/* um_shm_held after a settling: what a page map is charged for, or its task as the owner */
static void
um_shm_held_all(struct um_shm *r)
{
	for (struct um_shm_map *m = r->maps; m != NULL; m = m->next) {
		const bool own = r->own.l != LEDGER_NULL && r->own.l == m->pmap->ledger;
		um_shm_held_set(m, m->c.bytes + (own ? r->own.bytes : 0));
	}
}

/* the amounts, as the host has them now */
static void
um_shm_settle(struct um_shm *r)
{
	r->pulled = 0;
	if (r->own.l != LEDGER_NULL) {
		um_shm_charge(&r->own, r->own.l, r->own.id, um_shm_slot_bytes(r, r->own.bytes));
	}
	for (struct um_shm_map *m = r->maps; m != NULL; m = m->next) {
		if (m->c.l == LEDGER_NULL) {
			continue;
		}
		const int64_t b = um_pmap_shm_present(m->pmap, r->n.pa, r->n.size, NULL);
		const int64_t o = m->owed != NULL ? um_pmap_shm_present(m->pmap, r->n.pa, r->n.size, m->owed) : 0;
		if (b < 0 || o < 0) {
			ST(US_CNTFAIL);
			continue;
		}
		um_shm_charge(&m->c, m->c.l, m->c.id, (uint64_t)(b + o));
	}
	um_shm_held_all(r);
}

/*
 * The tasks that a pass charged over a footprint limit or its warning level. Stock's check sets the AST of the thread
 * that charges (le_check_callback), here the pass's own, so the task would learn of it only at a charge of its own,
 * which a task that uses only this memory may never make. The pass tells it: its threads run ledger_ast on their way
 * to user mode, and the callback of the limit decides as for any other charge. A task is found by the pid its page map
 * has noted (um_hosted_owner), without a walk over all tasks, and told with no lock held. A charge to an owner
 * (purgeable and tagged memory) has no page map to find the task by: that task learns of it at its own next charge.
 */
#define SHM_TELL 16             /* tasks told with one hold of a record's lock */
static uint32_t um_shm_pass_n;          /* the pass's number; the pass thread's alone */

/* no lock held. A pid whose process has made a new map since, or is another process now, gets an AST it does not
   need: ledger_ast finds nothing owed */
static void
um_shm_tell_pids(const int *pid, uint32_t n)
{
	for (uint32_t i = 0; i < n; i++) {
		const task_t task = um_hosted_task_of_pid(pid[i]);
		if (task != TASK_NULL) {
			um_task_check_ledger(task);
			task_deallocate(task);
			ST(US_TOLD);
		}
	}
}

/*
 * The pass, no lock held, r a record it uses: tells the tasks of r's page maps that um_shm_ask marked, SHM_TELL at a
 * time, until a walk finds none. Each walk starts from the first, as a page map record can go meanwhile. A page map
 * told in this pass already is passed over, so that a task with many records is told once.
 */
static void
um_shm_tell(struct um_shm *r, uint32_t pass)
{
	for (;;) {
		int pid[SHM_TELL];
		uint32_t n = 0;
		bool more = false;

		SHM_LOCK(r);
		for (struct um_shm_map *m = r->maps; m != NULL; m = m->next) {
			if (!m->tell) {
				continue;
			}
			if (n == SHM_TELL) {
				more = true;
				break;
			}
			m->tell = false;
			uint32_t *const told = um_pmap_shm_told(m->pmap);
			if (*told != pass) {
				int p;
				(void)um_pmap_ho_owner(m->pmap, &p, 0);
				if (p > 0) {            /* not noted yet: its first thread notes it, and a later pass tells it */
					*told = pass;
					pid[n++] = p;
				}
			}
		}
		SHM_UNLOCK(r);
		um_shm_tell_pids(pid, n);
		if (!more) {
			return;
		}
	}
}

/* r locked, and let go while somebody asks for it. The caller is a user of r, or has its object locked */
static void
um_shm_asked_wait(struct um_shm *r)
{
	ST(US_LETWAIT);
	r->waiting = true;
	(void)lck_mtx_sleep(&r->lock, LCK_SLEEP_DEFAULT, (event_t)&r->asking, THREAD_UNINT);
}

/*
 * um_shm_settle with the questions to the host asked without the lock. r is locked and alive, and nobody asks for it. It
 * is locked again at the end. The caller is a user of it, or has its object locked. Meanwhile whoever wants to free r, a page map record of it, or a page map
 * (um_shm_drop, um_shm_pmap_gone) waits. New records are put in front of those asked about. A page that was taken away meanwhile has had its charge
 * taken off already: an answer from before may not bring it back, so then a charge only goes down; the next look sets it right.
 * who: only what is charged to this ledger (a reader of one task's figures); LEDGER_NULL: everything.
 * tell: mark the page map records whose task is owed a footprint callback now, for um_shm_tell; true: one is marked.
 */
static bool
um_shm_ask(struct um_shm *r, ledger_t who, bool tell)
{
	bool owed = false;
	const uint32_t less = r->less;
	const bool own = r->own.l != LEDGER_NULL && (who == LEDGER_NULL || r->own.l == who);
	struct um_shm_map *const first = r->maps;
	int64_t slot = -1;

	r->asking = true;
	if (who == LEDGER_NULL) {
		r->pulled = 0;
	}
	for (struct um_shm_map *m = first; m != NULL; m = m->next) {
		m->asked = who == LEDGER_NULL || m->c.l == who ? -1 : SHM_NOT_ASKED;    /* under the lock: c can change later */
	}
	ST(US_LETGO);
	SHM_UNLOCK(r);
	if (own) {
		slot = um_native_resident(r->n.pa, r->n.size, NULL);
	}
	for (struct um_shm_map *m = first; m != NULL; m = m->next) {
		if (m->asked == SHM_NOT_ASKED) {
			continue;
		}
		const int64_t b = um_pmap_shm_present(m->pmap, r->n.pa, r->n.size, NULL);
		const int64_t o = b >= 0 && m->owed != NULL ? um_pmap_shm_present(m->pmap, r->n.pa, r->n.size, m->owed) : 0;
		m->asked = b < 0 || o < 0 ? -1 : b + o;
	}
	SHM_LOCK(r);
	const bool cap = r->less != less;
	if (own && slot < 0) {
		ST(US_CNTFAIL);
	} else if (own && r->own.l != LEDGER_NULL) {
		const uint64_t v = (uint64_t)slot << PAGE_SHIFT;
		um_shm_charge(&r->own, r->own.l, r->own.id, cap ? MIN(v, r->own.bytes) : v);
	}
	for (struct um_shm_map *m = first; m != NULL; m = m->next) {
		if (m->asked == SHM_NOT_ASKED) {
			continue;
		}
		if (m->asked < 0) {
			ST(um_pmap_dying(m->pmap) ? US_DYING : US_CNTFAIL);      /* dying: um_shm_pmap_gone takes the charge off */
		} else if (m->c.l != LEDGER_NULL) {
			um_shm_charge(&m->c, m->c.l, m->c.id, cap ? MIN((uint64_t)m->asked, m->c.bytes) : (uint64_t)m->asked);
			if (tell && um_ledger_callback_owed(m->c.l)) {
				m->tell = true;
				owed = true;
			}
		}
	}
	um_shm_held_all(r);
	r->asking = false;
	if (r->waiting) {
		r->waiting = false;
		thread_wakeup((event_t)&r->asking);
	}
	return owed;
}

/*
 * A reader of a task's memory figures gets the last charge: the pass below runs every second, and nobody asks the host
 * or waits in a read. Readers hold locks of their own (task_info the task's lock, memorystatus its list's), and a
 * question to the host for every record could keep them for seconds. No reader needs a newer figure: task_info,
 * rusage, memorystatus, coalitions and the figures at exit all take a snapshot. Peaks that come and go between two
 * passes are not seen. A task that the pass charges over a footprint limit is told by the pass (um_shm_tell).
 */

static void
um_shm_thread(__unused void *arg, __unused wait_result_t wr)
{
	for (;;) {
		const uint64_t t0 = um_ops->now_ns();
		bool any;

		if (++um_shm_pass_n == 0) {
			um_shm_pass_n = 1;      /* 0: never told */
		}
		const uint32_t pass = um_shm_pass_n;

		for (struct um_shm *r = NULL; (r = um_shm_step(r, LEDGER_NULL, UINT64_MAX, &any)) != NULL;) {
			bool owed = false;

			SHM_LOCK(r);
			if (!r->dead && !r->asking && r->ending == 0) {
				owed = um_shm_ask(r, LEDGER_NULL, true);
			}
			SHM_UNLOCK(r);
			if (owed) {
				um_shm_tell(r, pass);
			}
		}
		const uint64_t d = um_ops->now_ns() - t0;
		ST(US_PASS);
		os_atomic_add(&um_shm_st[US_PASSNS], d, relaxed);
		os_atomic_max(&um_shm_st[US_PASSMAX], d, relaxed);
		assert_wait_timeout((event_t)&um_shm_ids, THREAD_UNINT, 1000, NSEC_PER_MSEC);
		thread_block(THREAD_CONTINUE_NULL);
	}
}

/* ---- the object's side ---- */

/* no page map reaches [off, off + size) of the slot once this returns, nor does a kernel copy (r locked) */
static void
um_shm_out(struct um_shm *r, uint64_t off, uint64_t size)
{
	for (struct um_shm_map *m = r->maps; m != NULL; m = m->next) {
		um_pmap_shm_unmap(m->pmap, r->n.pa + off, size);
	}
}

/* the data of these pages is gone: nobody owes for them (r locked) */
static void
um_shm_unowe(struct um_shm *r, uint64_t p0, uint64_t p1)
{
	r->less++;
	for (struct um_shm_map *m = r->maps; m != NULL; m = m->next) {
		for (uint64_t pg = p0; pg < p1 && m->owed != NULL; pg++) {
			m->owed[pg >> 6] &= ~(1ull << (pg & 63));
		}
	}
}

/* no page map writes [off, off + size) of the slot once this returns, nor does a kernel copy; who has it mapped can still read it (r locked) */
static void
um_shm_lower(struct um_shm *r, uint64_t off, uint64_t size)
{
	for (struct um_shm_map *m = r->maps; m != NULL; m = m->next) {
		um_pmap_shm_lower(m->pmap, r->n.pa + off, size);
	}
}

/*
 * um_nkind.take: XNU wants the page at offset, which is not resident. From now on it is XNU's. Who had it mapped and was charged for it goes on so, now
 * by its page map as for any page: with the right to read, a write faults. A closed object that lost all rights (um_native_close) has no range, so
 * nothing is mapped then.
 */
static int
um_shm_take(struct um_nobj *e, vm_object_t object, vm_object_offset_t offset)
{
	struct um_shm *r = (struct um_shm *)e;
	const uint64_t pg = offset >> PAGE_SHIFT;
	uint8_t res = 0;

	vm_object_lock_assert_exclusive(object);
	if (pg >= r->npages || um_shm_bit(r, pg)) {
		return 0;
	}
	const uint64_t pa = r->n.pa + offset, bit = 1ull << (pg & 63);
	SHM_LOCK(r);
	um_shm_lower(r, offset, PAGE_SIZE);
	/* the object is locked: nothing maps it again before the bit is set */
	if (um_native_resident(r->n.pa + offset, PAGE_SIZE, &res) < 0) {
		panic("xnu-um shm: no answer about a page of slot %#llx", r->n.pa);
	}
	vm_page_t m = VM_PAGE_NULL;
	if (res & 1) {
		m = vm_page_grab_options(VM_PAGE_GRAB_NOPAGEWAIT); /* no wait: pageout may want this lock */
		if (m == VM_PAGE_NULL) {
			SHM_UNLOCK(r);
			ST(US_SHORT);
			return -1;
		}
		memcpy(um_phystokv(ptoa_64(VM_PAGE_GET_PHYS_PAGE(m))), um_phystokv(r->n.pa + offset), PAGE_SIZE);
	}
	um_shm_set(r, pg, m != VM_PAGE_NULL ? SL_PULLED : SL_ZERO);
	r->less++;
	if (m == VM_PAGE_NULL) {
		um_shm_out(r, offset, PAGE_SIZE);
		um_shm_punch(pa, PAGE_SIZE);    /* a read since the question above can have made a zero page */
		um_shm_unowe(r, pg, pg + 1);
		SHM_UNLOCK(r);
		ST(US_PULLZERO);
		return 0;               /* never touched: the stock zero fill is right */
	}
	for (struct um_shm_map *t = r->maps; t != NULL; t = t->next) {
		t->nback = um_pmap_shm_held(t->pmap, pa, t->owed != NULL && (t->owed[pg >> 6] & bit) != 0, t->back, SHM_BACK);
		if (t->nback < 0) {
			ST(US_CNTFAIL);
			t->nback = 0;
		}
		if (t->nback != 0) {
			m->vmp_pmapped = TRUE;  /* before it is mapped: whoever frees the page must look for mappings */
			/* one charge: this one goes before the page map makes its own */
			um_shm_charge(&t->c, t->c.l, t->c.id, t->c.bytes - MIN(t->c.bytes, (uint64_t)t->nback << PAGE_SHIFT));
		}
	}
	for (struct um_shm_map *t = r->maps; t != NULL; t = t->next) {
		const int k = um_pmap_shm_back(t->pmap, pa, VM_PAGE_GET_PHYS_PAGE(m), t->alt, t->back, t->nback);
		os_atomic_add(&um_shm_st[US_BACK], (uint64_t)k, relaxed);
		os_atomic_add(&um_shm_st[US_UNBACK], (uint64_t)(t->nback - k), relaxed);        /* unmapped meanwhile, or no memory for the mapping */
	}
	um_shm_unowe(r, pg, pg + 1);
	um_shm_punch(pa, PAGE_SIZE);
	if (r->own.bytes >= PAGE_SIZE) {
		um_shm_charge(&r->own, r->own.l, r->own.id, r->own.bytes - PAGE_SIZE);    /* the insert below charges the owner */
	}
	r->pulled += PAGE_SIZE;
	if (r->pulled >= (1ull << 20)) {
		um_shm_settle(r);
	}
	SHM_UNLOCK(r);
	vm_page_insert(m, object, offset);
	m->vmp_dirty = TRUE;
	vm_page_wakeup_done(object, m);
	vm_page_lockspin_queues();
	vm_page_activate(m);
	vm_page_unlock_queues();
	ST(US_PULL);
	return 1;
}

/* um_nkind.discard. Pages that are XNU's have an empty window page: punching it again does nothing */
static void
um_shm_discard(struct um_nobj *e, __unused vm_object_t object, vm_object_offset_t start, vm_object_offset_t end, bool zero)
{
	end = MIN(end, e->size);
	start = zero ? trunc_page_64(start) : round_page_64(start);
	end = zero ? round_page_64(end) : trunc_page_64(end);
	if (start < end) {
		struct um_shm *const r = (struct um_shm *)e;
		SHM_LOCK(r);
		um_shm_unowe(r, start >> PAGE_SHIFT, end >> PAGE_SHIFT);
		SHM_UNLOCK(r);
		um_shm_punch(e->pa + start, end - start);
		ST(US_DISCARD);
	}
}

void
um_shm_free(vm_object_t object, vm_object_offset_t start, vm_object_size_t size)
{
	struct um_shm *r = um_shm_of(object);

	if (r != NULL && start < r->n.size) {
		um_shm_discard(&r->n, object, start, start + size, false);
	}
}

/* um_nkind.demote: the object is about to be shared. It may be: that is what this kind is for */
static void
um_shm_demote(__unused struct um_nobj *e, __unused vm_object_t object)
{
}

static void
um_shm_maps_free(struct um_shm_map *m, uint64_t npages)
{
	while (m != NULL) {
		struct um_shm_map *n = m->next;
		if (m->owed != NULL) {
			kfree_data(m->owed, SHM_HOWMANY(npages, 64) * sizeof(uint64_t));
		}
		kfree_type(struct um_shm_map, m);
		m = n;
	}
}

/* um_nkind.drop: the object dies. A map that is being torn down may still have a thread that runs: then the slot waits for um_shm_pmap_gone */
static void
um_shm_drop(struct um_nobj *e, vm_object_t object)
{
	struct um_shm *r = (struct um_shm *)e;
	struct um_shm_map *done = NULL;
	const uint64_t npages = r->npages;
	vm_page_t p;

	vm_page_queue_iterate(&object->memq, p, vmp_listq) {
		if (!vm_page_is_fictitious(p) && (p->vmp_offset >> PAGE_SHIFT) < r->npages && !um_shm_bit(r, p->vmp_offset >> PAGE_SHIFT)) {
			ST(US_BAD);             /* a page had two homes */
		}
	}
	um_nreg_del_locked(e);          /* on no list of a program: no lock but that of the bucket */
	object->um_native = FALSE;
	um_shm_use(r);
	SHM_LOCK(r);
	r->ending++;                    /* for good */
	while (r->asking) {
		ST(US_ENDWAIT);
		um_shm_asked_wait(r);
	}
	um_shm_out(r, 0, r->n.size);
	um_shm_uncharge(&r->own);
	for (struct um_shm_map **pp = &r->maps, *m; (m = *pp) != NULL;) {
		um_shm_uncharge(&m->c);
		um_shm_held_set(m, 0);
		if (um_pmap_dying(m->pmap)) {
			pp = &m->next;
			continue;
		}
		um_shm_map_del(pp);
		m->next = done;
		done = m;
	}
	r->dead = true;
	r->n.object = NULL;
	r->gone = r->maps == NULL;
	if (!r->gone) {
		ST(US_PARK);
	}
	SHM_UNLOCK(r);
	um_shm_put(r);
	ST(US_DROP);
	um_shm_maps_free(done, npages);
}

void
um_shm_pmap_gone(pmap_t pmap)
{
	struct um_shm_map **const pm = um_pmap_shm_maps(pmap);

	if (!um_shm_on) {
		return;
	}
	/* pmap is marked as dying since before its host address space went, and nobody has it pinned: no new record of it comes.
	 * um_shm_drop leaves those it finds to this call, and their object's record too */
	for (;;) {
		struct um_shm_map *m = NULL, **pp;

		LIST_LOCK();
		struct um_shm *const r = *pm != NULL ? (*pm)->r : NULL;
		if (r != NULL) {
			r->users++;
		}
		LIST_UNLOCK();
		if (r == NULL) {
			return;
		}
		SHM_LOCK(r);
		while (r->asking) {
			r->ending++;
			ST(US_ENDWAIT);
			um_shm_asked_wait(r);
			r->ending--;
		}
		/* not there: a drop that had looked before pmap was marked has taken it off */
		for (pp = &r->maps; *pp != NULL && (*pp)->pmap != pmap; pp = &(*pp)->next) {
		}
		if (*pp != NULL) {
			m = *pp;
			um_shm_uncharge(&m->c);
			um_shm_held_set(m, 0);
			um_shm_map_del(pp);
			m->next = NULL;
			if (r->dead && r->maps == NULL) {
				ST(US_UNPARK);
				r->gone = true;
			}
		}
		const uint64_t npages = r->npages;
		SHM_UNLOCK(r);
		um_shm_put(r);
		um_shm_maps_free(m, npages);
	}
}

static int64_t
um_shm_present(struct um_nobj *e, uint64_t offset, uint64_t size)
{
	const int64_t n = um_native_resident(e->pa + offset, size, NULL);

	return n < 0 ? -1 : n << PAGE_SHIFT;
}

const struct um_nkind um_kind_shm = {
	.name = "shm", .take = um_shm_take, .discard = um_shm_discard, .demote = um_shm_demote, .drop = um_shm_drop, .present = um_shm_present,
};

/* ---- called from the VM (core patch), object->um_native set ---- */

/* later writes to the object must fault, for good: a delayed copy, or a call that takes rights from every mapping. Object locked, shared
 * is enough. false: another kind */
static bool
um_shm_close(vm_object_t object, bool read)
{
	struct um_shm *r = um_shm_of(object);

	if (r == NULL) {
		return false;
	}
	SHM_LOCK(r);
	if (!r->closed) {
		r->closed = true;
		ST(US_CLOSE);
	}
	r->less++;
	if (read) {
		um_shm_lower(r, 0, r->n.size);
	} else {
		um_shm_out(r, 0, r->n.size);
	}
	SHM_UNLOCK(r);
	return true;
}

bool um_native_close(vm_object_t object);
bool
um_native_close(vm_object_t object)
{
	return um_shm_close(object, false);
}

/* the same where only the right to write has to go: what is mapped stays so, and stays charged */
bool um_native_close_write(vm_object_t object);
bool
um_native_close_write(vm_object_t object)
{
	return um_shm_close(object, true);
}

/* the purgeable state or the owner has changed (object locked exclusive) */
void um_native_changed(vm_object_t object);
void
um_native_changed(vm_object_t object)
{
	struct um_shm *r = um_shm_of(object);

	if (r != NULL) {
		SHM_LOCK(r);
		um_shm_owner(r, object);
		SHM_UNLOCK(r);
	}
}

/* the object is EMPTY: its window pages go, in place, and every mapping of them reads zero. How many there were */
unsigned int um_native_purge(vm_object_t object);
unsigned int
um_native_purge(vm_object_t object)
{
	struct um_shm *r = um_shm_of(object);

	if (r == NULL) {
		return 0;
	}
	SHM_LOCK(r);
	const uint64_t b = um_shm_slot_bytes(r, 0);
	um_shm_unowe(r, 0, r->npages);
	um_shm_punch(r->n.pa, r->n.size);
	um_shm_owner(r, object);
	SHM_UNLOCK(r);
	ST(US_PURGE);
	os_atomic_add(&um_shm_st[US_PURGED], b >> PAGE_SHIFT, relaxed);
	return (unsigned int)(b >> PAGE_SHIFT);
}

/* pages of [start, start + size) that hold data in the window (resident or swapped out on the host): present memory of
   the object, though not resident in it. Object locked */
uint64_t um_native_pages(vm_object_t object, vm_object_offset_t start, vm_object_size_t size);
uint64_t
um_native_pages(vm_object_t object, vm_object_offset_t start, vm_object_size_t size)
{
	struct um_shm *r = um_shm_of(object);

	start = trunc_page_64(start);
	if (r == NULL || start >= r->n.size || size == 0) {
		return 0;
	}
	const uint64_t len = MIN(round_page_64(size), r->n.size - start);
	const int64_t n = um_native_resident(r->n.pa + start, len, NULL);
	return n >= 0 ? (uint64_t)n : len >> PAGE_SHIFT;   /* no answer: all there, so no caller takes a page for empty */
}

/* a page of the object is about to be mapped executable, or signed: is there still something to bring back? Object locked, shared is enough */
bool um_native_home_due(vm_object_t object);
bool
um_native_home_due(vm_object_t object)
{
	struct um_shm *r = um_shm_of(object);

	return r != NULL && !r->home;
}

/* the whole object goes back to XNU, for good. The caller has a reference and no lock of the VM; may wait for memory */
void um_native_home(vm_object_t object);
void
um_native_home(vm_object_t object)
{
	struct um_shm *r;

	vm_object_lock(object);
	if ((r = um_shm_of(object)) != NULL && !r->home) {
		SHM_LOCK(r);
		r->closed = true;
		um_shm_lower(r, 0, r->n.size);
		SHM_UNLOCK(r);
		for (uint64_t pg = 0; pg < r->npages;) {
			if (um_shm_bit(r, pg) || um_shm_take(&r->n, object, pg << PAGE_SHIFT) >= 0) {
				pg++;
				continue;
			}
			vm_object_unlock(object);
			VM_PAGE_WAIT();
			vm_object_lock(object);         /* the record stays as long as the object, and that has a reference */
		}
		if (!r->home) {
			r->home = true;
			ST(US_HOME);
		}
	}
	vm_object_unlock(object);
}

/* where the state is set: must never find one that is not back (late:0) */
void um_native_exec_check(vm_object_t object);
void
um_native_exec_check(vm_object_t object)
{
	if (um_native_home_due(object)) {
		ST(US_LATE);
	}
}

/* any kind of record: the page at offset, which is not resident, has no data in the window either. A kind that cannot say: false. Object locked */
bool um_native_absent(vm_object_t object, vm_object_offset_t offset);
bool
um_native_absent(vm_object_t object, vm_object_offset_t offset)
{
	struct um_nobj *e = object->um_native ? um_nreg_find(object) : NULL;

	offset = trunc_page_64(offset);
	if (e == NULL || offset >= e->size) {
		return true;
	}
	return e->kind->present != NULL && e->kind->present(e, offset, PAGE_SIZE) == 0;
}

/* ---- the faulting side ---- */

/* why this entry cannot have a range, or UW_N. Without the entry's lock only a hint */
static uint32_t
um_shm_entry_why(vm_map_entry_t e)
{
	const vm_object_t o = e->is_sub_map ? VM_OBJECT_NULL : VME_OBJECT(e);

	if (o == VM_OBJECT_NULL) {
		return e->is_sub_map ? UW_SPECIAL : UW_PRIVATE;
	}
	if (!o->internal) {
		return UW_FILE;
	}
	if (is_kernel_object(o)) {
		return UW_SPECIAL;
	}
	/* memory shared by fork has no true_share: there the entry says so, and the object copies with delay
	   (vm_map_fork_share). What will be shared by the
	 * next fork has such an object from its mapping on (um_shm_open) */
	if (o->purgable == VM_PURGABLE_DENY && !o->true_share &&
	    !((e->is_shared || e->inheritance == VM_INHERIT_SHARE) && o->copy_strategy == MEMORY_OBJECT_COPY_DELAY)) {
		return UW_PRIVATE;
	}
	if (o->copy_strategy == MEMORY_OBJECT_COPY_DELAY_FORK && !e->is_shared) {
		return UW_ZONE;         /* a private malloc zone; true_share is only stock's mark on it. One that is shared is as any other */
	}
	if (e->needs_copy || o->shadow != VM_OBJECT_NULL || o->vo_copy != VM_OBJECT_NULL) {
		return UW_COW;
	}
	if ((e->protection & VM_PROT_ALLEXEC) != 0 || e->used_for_jit) {
		return UW_EXEC;
	}
	if (e->wired_count != 0 || e->user_wired_count != 0) {
		return UW_WIRED;
	}
	if (e->iokit_acct) {
		return UW_IOKIT;
	}
	if (e->superpage_size || e->vme_xnu_user_debug || o->phys_contiguous || o->private || o->pageout || o->code_signed ||
	    o->wimg_bits != VM_WIMG_USE_DEFAULT || o->vo_size == 0 || (o->vo_size & PAGE_MASK) != 0) {
		return UW_SPECIAL;
	}
	return UW_N;
}

static void
um_shm_unused(struct um_shm *r)
{
	if (r != NULL) {
		if (r->n.pa != 0) {
			um_native_free(r->n.pa, r->n.size);
		}
		if (r->bits != NULL) {
			kfree_data(r->bits, SHM_BLOCK(r->npages));
		}
		if (r->pns != NULL) {
			kfree_data(r->pns, r->npages * sizeof(*r->pns));
		}
		lck_mtx_destroy(&r->lock, &um_shm_grp);
		kfree_type(struct um_shm, r);
	}
}

static struct um_shm *
um_shm_new(uint64_t size, bool pages)
{
	struct um_shm *r = kalloc_type(struct um_shm, Z_WAITOK | Z_ZERO);

	if (r == NULL) {
		return NULL;
	}
	lck_mtx_init(&r->lock, &um_shm_grp, LCK_ATTR_NULL);
	r->n.kind = &um_kind_shm;
	r->n.size = size;
	r->npages = size >> PAGE_SHIFT;
	r->bits = kalloc_data(SHM_BLOCK(r->npages), Z_WAITOK | Z_ZERO);
	if (r->bits == NULL || um_native_alloc(size, &r->n.pa) != 0) {
		r->n.pa = 0;
		um_shm_unused(r);
		return NULL;
	}
	if (pages && (r->pns = kalloc_data(r->npages * sizeof(*r->pns), Z_WAITOK | Z_ZERO)) == NULL) {
		um_shm_unused(r);
		return NULL;
	}
	return r;
}

/* the record of pmap in r, made when there is none (r locked; no wait). alt: its pages count in the task's other ledger */
static struct um_shm_map *
um_shm_map_of(struct um_shm *r, pmap_t pmap, bool alt)
{
	struct um_shm_map *m = r->maps;

	while (m != NULL && m->pmap != pmap) {
		m = m->next;
	}
	if (m != NULL) {
		return m;
	}
	m = kalloc_type(struct um_shm_map, Z_NOWAIT | Z_ZERO);
	if (m == NULL) {
		return NULL;
	}
	m->owed = kalloc_data(SHM_HOWMANY(r->npages, 64) * sizeof(uint64_t), Z_NOWAIT | Z_ZERO);
	if (m->owed == NULL) {
		kfree_type(struct um_shm_map, m);
		return NULL;
	}
	um_shm_map_add(r, m, pmap, alt);
	return m;
}

static void
um_shm_run_end(struct um_shm *r, struct um_shm_map *m, struct um_shm_run *u)
{
	if (u->n != 0) {
		const uint64_t done = um_pmap_shm_swap(m->pmap, u->va, u->n, r->n.pa + (u->pg << PAGE_SHIFT), r->pns + u->pg);
		os_atomic_add(&um_shm_st[US_SWAP], done, relaxed);
	}
	u->n = 0;
}

/* a mapping of page pg at va in m's page map: part of an open run, or the start of one. swap: runs that end are changed over, else only counted */
static void
um_shm_run_add(struct um_shm *r, struct um_shm_map *m, uint64_t va, uint64_t pg, bool swap)
{
	struct um_shm_run *u = NULL;

	for (int i = 0; i < SHM_RUNS; i++) {
		if (m->run[i].n != 0 && m->run[i].va + (m->run[i].n << PAGE_SHIFT) == va && m->run[i].pg + m->run[i].n == pg) {
			m->run[i].n++;
			return;
		}
	}
	for (int i = 0; i < SHM_RUNS && u == NULL; i++) {
		u = m->run[i].n == 0 || m->run[i].pg + m->run[i].n < pg ? &m->run[i] : NULL;       /* free, or it did not go on */
	}
	u = u != NULL ? u : &m->run[0];
	if (swap) {
		um_shm_run_end(r, m, u);
	}
	*u = (struct um_shm_run){ .va = va, .pg = pg, .n = 1 };
	m->nrun++;
}

#if XNU_UM_TESTS
/* so many of NTH adopts with pages are refused, all but one; how many had the pages of two tasks or more */
static uint32_t um_shm_nth, um_shm_nths;
static uint64_t um_shm_forced;

static bool
um_shm_force(const struct um_shm *r)
{
	const uint32_t nth = os_atomic_load(&um_shm_nth, relaxed);

	if (nth == 0 || os_atomic_inc(&um_shm_nths, relaxed) % nth == 0) {
		return false;
	}
	if (r->maps != NULL && r->maps->next != NULL) {
		os_atomic_inc(&um_shm_forced, relaxed);
	}
	return true;
}

uint64_t um_shm_refuse_test(const uint32_t *nth);
uint64_t
um_shm_refuse_test(const uint32_t *nth)
{
	if (nth != NULL) {
		os_atomic_store(&um_shm_nth, *nth, relaxed);
	}
	return os_atomic_load(&um_shm_forced, relaxed);
}
#endif

/*
 * object (locked exclusive, no record yet) becomes this kind: what it has moves to the slot, what cannot move stays XNU's. false: it cannot, and
 * nothing has changed. r is the caller's only if *fresh still names it: a record that others can have seen ends here.
 * Who had a page mapped keeps it mapped, now in the slot, and keeps the charge for it (owed), touched again or not. The order: no page can be
 * written; copy; then each mapping changes over in one step under the pmap lock, or is gone already because its task unmapped it. So no mapping is
 * made that its task did not have, with no more rights than it had. um_pmap_shm_leaves pins the page maps it
 * names, and then a record of them keeps them: um_shm_pmap_gone comes to it and waits for the lock of r.
 */
static bool
um_shm_adopt(struct um_shm **fresh, vm_object_t object)
{
	struct um_shm *const r = *fresh;
	struct um_shm_leaf lv[SHM_LEAVES];
	vm_page_t p, next;
	uint64_t moved = 0, kept = 0;
	const bool paged = object->pager != MEMORY_OBJECT_NULL || object->pager_created;
	bool ok = true;

	vm_page_queue_iterate(&object->memq, p, vmp_listq) {
		if (p->vmp_cs_validated != VMP_CS_ALL_FALSE || p->vmp_cs_tainted != VMP_CS_ALL_FALSE || p->vmp_cs_nx != VMP_CS_ALL_FALSE || p->vmp_xpmapped) {
			r->home = r->closed = true;     /* its state stays where it is: no page moves */
			memset(r->bits, 0xff, SHM_BITS(r->npages));
			memset(SHM_WHY(r), SL_SIGNED, r->npages);
			os_atomic_add(&um_shm_lt[SL_SIGNED], r->npages, relaxed);
			break;
		}
	}
	/* 1. which pages move */
	vm_page_queue_iterate(&object->memq, p, vmp_listq) {
		const uint64_t pg = p->vmp_offset >> PAGE_SHIFT;
		if (pg >= r->npages || r->home) {
			continue;
		}
		if (vm_page_is_fictitious(p) || vm_page_is_private(p) || VM_PAGE_WIRED(p) || p->vmp_busy || p->vmp_absent || VMP_ERROR_GET(p) || p->vmp_restart ||
		    p->vmp_laundry || p->vmp_cleaning || p->vmp_overwriting || p->vmp_gobbled || p->vmp_unusual ||
		    (paged && vm_object_compressor_pager_state_get(object, p->vmp_offset) == VM_EXTERNAL_STATE_EXISTS)) {
			um_shm_set(r, pg, vm_page_is_fictitious(p) || vm_page_is_private(p) || VMP_ERROR_GET(p) || p->vmp_gobbled ? SL_ODD : VM_PAGE_WIRED(p) ? SL_WIRED :
			    p->vmp_busy || p->vmp_absent || p->vmp_restart || p->vmp_laundry || p->vmp_cleaning || p->vmp_overwriting || p->vmp_unusual ? SL_BUSY :
			    SL_PAGED);
			kept++;
			continue;
		}
		if (r->pns == NULL) {
			return false;           /* there was no page when um_shm_new looked */
		}
		r->pns[pg] = VM_PAGE_GET_PHYS_PAGE(p);
		moved++;
	}
	*fresh = NULL;
	SHM_LOCK(r);
	r->n.object = object;
	r->users = 1;
	LIST_LOCK();                    /* in the list, but locked until it is whole */
	r->id = ++um_shm_ids;
	*um_shm_tail = r;
	um_shm_tail = &r->next;
	um_shm_live[0]++;
	um_shm_live[1] += r->n.size;
	LIST_UNLOCK();
	/* 2. who has them mapped, and is there room to go on having them */
	for (uint64_t pg = 0; pg < r->npages && moved != 0 && ok; pg++) {
		const int n = r->pns[pg] != 0 ? um_pmap_shm_leaves(r->pns[pg], lv, SHM_LEAVES) : 0;
		ok = n >= 0;
		for (int i = 0; i < n && ok; i++) {
			struct um_shm_map *m = um_shm_map_of(r, lv[i].pmap, lv[i].alt);
			ok = m != NULL;
			if (ok) {
				um_shm_run_add(r, m, lv[i].va, pg, false);
			}
		}
		um_pmap_shm_leaves_done(lv, n);
	}
	for (struct um_shm_map *m = r->maps; m != NULL && ok; m = m->next) {
		ok = um_pmap_shm_room_now(m->pmap, 2 * m->nrun + 8);
		memset(m->run, 0, sizeof(m->run));
	}
#if XNU_UM_TESTS
	ok = ok && !(moved != 0 && um_shm_force(r));
#endif
	if (!ok) {
		struct um_shm_map *done = NULL;

		while (r->maps != NULL) {
			struct um_shm_map *const m = r->maps;
			um_shm_map_del(&r->maps);
			um_shm_uncharge(&m->c);
			m->next = done;
			done = m;
		}
		const uint64_t np = r->npages;
		kfree_data(r->pns, np * sizeof(*r->pns));       /* only an object with pages can come to this */
		r->pns = NULL;
		r->dead = r->gone = true;
		r->n.object = NULL;
		SHM_UNLOCK(r);
		um_shm_put(r);
		um_shm_maps_free(done, np);
		return false;
	}
	/* 3. nobody writes them any more: copy */
	for (uint64_t pg = 0; pg < r->npages && moved != 0; pg++) {
		if (r->pns[pg] != 0) {
			pmap_page_protect(r->pns[pg], VM_PROT_READ);
			memcpy(um_phystokv(r->n.pa + (pg << PAGE_SHIFT)), um_phystokv(ptoa_64(r->pns[pg])), PAGE_SIZE);
		}
	}
	/* 4. each mapping changes over */
	for (uint64_t pg = 0; pg < r->npages && moved != 0; pg++) {
		const int n = r->pns[pg] != 0 ? um_pmap_shm_leaves(r->pns[pg], lv, SHM_LEAVES) : 0;
		for (int i = 0; i < n; i++) {
			struct um_shm_map *m = um_shm_map_of(r, lv[i].pmap, lv[i].alt);
			if (m != NULL) {
				if (!lv[i].free) {
					m->owed[pg >> 6] |= 1ull << (pg & 63);
				}
				um_shm_run_add(r, m, lv[i].va, pg, true);
			}
		}
		um_pmap_shm_leaves_done(lv, n);
	}
	for (struct um_shm_map *m = r->maps; m != NULL; m = m->next) {
		for (int i = 0; i < SHM_RUNS; i++) {
			um_shm_run_end(r, m, &m->run[i]);
		}
	}
	for (uint64_t pg = 0; pg < r->npages && moved != 0; pg++) {
		if (r->pns[pg] != 0) {
			const int n = um_pmap_shm_leaves(r->pns[pg], lv, SHM_LEAVES);
			if (n != 0) {
				ST(US_UNOWED);          /* one could not change over: its task pays again when it touches the page. Must be 0 */
			}
			um_pmap_shm_leaves_done(lv, n);
			(void)pmap_disconnect(r->pns[pg]);
		}
	}
	um_shm_owner(r, object);
	SHM_UNLOCK(r);
	for (p = (vm_page_t)vm_page_queue_first(&object->memq); !vm_page_queue_end(&object->memq, (vm_page_queue_entry_t)p); p = next) {
		next = (vm_page_t)vm_page_queue_next(&p->vmp_listq);
		const uint64_t pg = p->vmp_offset >> PAGE_SHIFT;
		if (moved != 0 && pg < r->npages && r->pns[pg] != 0) {
			vm_page_lock_queues();
			vm_page_free(p);
			vm_page_unlock_queues();
		}
	}
	if (paged) {
		SHM_LOCK(r);
		for (uint64_t pg = 0; pg < r->npages; pg++) {
			if (!um_shm_bit(r, pg) && vm_object_compressor_pager_state_get(object, pg << PAGE_SHIFT) == VM_EXTERNAL_STATE_EXISTS) {
				um_shm_set(r, pg, SL_PAGED);
				kept++;
			}
		}
		SHM_UNLOCK(r);
	}
	if (r->pns != NULL) {
		kfree_data(r->pns, r->npages * sizeof(*r->pns));
		r->pns = NULL;
	}
	um_nreg_add_locked(&r->n, 0);
	object->um_native = TRUE;
	um_shm_put(r);                  /* the object has it */
	if (r->home) {
		ST(US_SIGNED);
	}
	ST(US_ADOPT);
	os_atomic_add(&um_shm_st[US_MOVED], moved, relaxed);
	os_atomic_add(&um_shm_st[US_KEPT], kept, relaxed);
	return true;
}

/* entry locked shared, object exclusive: map the run of window pages around va. UW_N: done */
static uint32_t
um_shm_grant(struct um_shm *r, vm_object_t object, pmap_t pmap, vm_map_entry_t e, uint64_t va, vm_prot_t need, struct um_shm_map **spare)
{
	const vm_prot_t prot = e->protection & (VM_PROT_READ | VM_PROT_WRITE);
	const uint64_t eo = VME_OFFSET(e), off = va - e->vme_start + eo;
	uint32_t why = UW_N;

	if ((need & ~prot) != 0 || !(prot & VM_PROT_READ)) {
		return UW_RIGHTS;
	}
	if ((eo & PAGE_MASK) != 0 || off >= r->n.size) {
		return UW_SPECIAL;
	}
	if (object->blocked_access) {
		return UW_BLOCKED;
	}
	SHM_LOCK(r);
	const uint64_t pg = off >> PAGE_SHIFT;
	if (r->home) {
		why = UW_SIGNED;
	} else if (r->closed) {
		why = UW_CLOSED;
	} else if (um_shm_bit(r, pg)) {
		why = UW_PAGE;
	} else {
		const uint64_t p0 = eo >> PAGE_SHIFT, p1 = MIN(r->npages, (eo + (e->vme_end - e->vme_start)) >> PAGE_SHIFT);
		uint64_t a = pg, b = pg + 1;
		while (a > p0 && !um_shm_bit(r, a - 1)) {
			a--;
		}
		while (b < p1 && !um_shm_bit(r, b)) {
			b++;
		}
		/* the page map is on the list before it can have a range */
		struct um_shm_map *m = r->maps;
		while (m != NULL && m->pmap != pmap) {
			m = m->next;
		}
		if (m == NULL) {
			m = *spare;
			*spare = NULL;
			um_shm_map_add(r, m, pmap, !e->use_pmap);
		}
		/* room for the range was made before any lock: no wait for memory here, pageout may want this lock (um_native_purge) */
		if (um_pmap_shm_map(pmap, va - ((pg - a) << PAGE_SHIFT), va + ((b - pg) << PAGE_SHIFT), r->n.pa + (a << PAGE_SHIFT), prot) != KERN_SUCCESS) {
			why = UW_MAP;
		}
	}
	SHM_UNLOCK(r);
	return why;
}

/* objects that were refused with their pages (UW_OTHERMAP) are left alone for a second: a try costs a slot and a look at every page. By address, one
 * place for several: an object can wait for another's sake or be tried too early, both harmless */
#define SHM_NO 64
static struct { uint64_t object, until; } um_shm_no[SHM_NO];

static uint32_t
um_shm_no_slot(vm_object_t o)
{
	return (uint32_t)(((uint64_t)o * 0x9e3779b97f4a7c15ull) >> 58);
}

static bool
um_shm_refused(vm_object_t o)
{
	const uint32_t i = um_shm_no_slot(o);

#if XNU_UM_TESTS
	if (os_atomic_load(&um_shm_nth, relaxed) != 0) {
		return false;   /* many tries, with the pages of more and more tasks */
	}
#endif
	return os_atomic_load(&um_shm_no[i].object, relaxed) == (uint64_t)o && mach_absolute_time() < os_atomic_load(&um_shm_no[i].until, relaxed);
}

static void
um_shm_refuse(vm_object_t o)
{
	const uint32_t i = um_shm_no_slot(o);
	uint64_t dt;

	nanoseconds_to_absolutetime(NSEC_PER_SEC, &dt);
	os_atomic_store(&um_shm_no[i].until, mach_absolute_time() + dt, relaxed);
	os_atomic_store(&um_shm_no[i].object, (uint64_t)o, relaxed);
}

bool
um_shm_fault(vm_map_t map, uint64_t va, uint32_t access)
{
	const pmap_t pmap = map != VM_MAP_NULL && map != kernel_map ? vm_map_pmap(map) : PMAP_NULL;
	const vm_prot_t need = ((access & UM_PROT_READ) ? VM_PROT_READ : 0) | ((access & UM_PROT_WRITE) ? VM_PROT_WRITE : 0) |
	    ((access & UM_PROT_EXEC) ? VM_PROT_EXECUTE : 0);
	struct vm_object_fault_info fi = { .interruptible = THREAD_UNINT };
	struct um_shm *fresh = NULL;
	struct um_shm_map *spare = NULL;
	vm_object_t object = VM_OBJECT_NULL;
	uint64_t size = 0;
	bool known = false, pages = false, had = false;

	va = trunc_page_64(va);
	if (pmap == PMAP_NULL || pmap == kernel_pmap || (need & VM_PROT_EXECUTE) || VM_MAP_PAGE_SHIFT(map) != PAGE_SHIFT || !um_pmap_shm_ok(pmap)) {
		return false;
	}
	/* a look first: most faults are not ours */
	vm_map_ilk_lock_shared(map);
	vm_map_entry_t e = vm_map_lookup(map, va);
	uint32_t why = e == VM_MAP_ENTRY_NULL ? UW_SPECIAL : um_shm_entry_why(e);
	if (why == UW_N) {
		object = VME_OBJECT(e);
		size = object->vo_size;
		known = object->um_native;
		pages = object->resident_page_count != 0;
		if (!known && um_shm_refused(object)) {
			why = UW_OTHERMAP;
		} else if (!known && pages && size > SHM_MOVE_MAX) {
			why = UW_ROOM;
		}
	}
	vm_map_ilk_unlock_shared(map);
	if (why != UW_N) {
		os_atomic_inc(&um_shm_why[why], relaxed);
		return false;
	}
	if (!um_pmap_shm_room(pmap)) {
		os_atomic_inc(&um_shm_why[UW_MAP], relaxed);
		return false;
	}
	spare = kalloc_type(struct um_shm_map, Z_WAITOK | Z_ZERO);
	static uint64_t um_shm_room_next;       /* no slot was to be had: try again after 100 ms, not at each fault */
	if (!known && mach_absolute_time() >= os_atomic_load(&um_shm_room_next, relaxed) && (fresh = um_shm_new(size, pages)) == NULL) {
		uint64_t dt;
		nanoseconds_to_absolutetime(100 * NSEC_PER_MSEC, &dt);
		os_atomic_store(&um_shm_room_next, mach_absolute_time() + dt, relaxed);
	}
	if (!known && fresh == NULL) {
		os_atomic_inc(&um_shm_why[UW_ROOM], relaxed);
		kfree_type(struct um_shm_map, spare);
		return false;
	}

	/* asked for reading: that never makes a shadow object, whatever the entry is */
	vm_map_t m2 = map, real = VM_MAP_NULL;
	vm_object_offset_t offset = 0;
	vm_prot_t prot = VM_PROT_NONE;
	boolean_t wired = FALSE;
	vm_object_t o2 = VM_OBJECT_NULL;
	VM_MAP_LOCK_CTX_DECLARE(ctx);
	vm_map_lock_ctx_init(ctx);
	if (vm_map_lookup_object_and_lock_entry(&m2, va, VM_PROT_READ, &o2, &e, &offset, &prot, &wired, &fi, &real, ctx, NULL, false) != KERN_SUCCESS) {
		why = UW_RIGHTS;
	} else {
		if (m2 != map || real != map || wired || e->is_sub_map || VME_OBJECT(e) != object || e->vme_start > va || e->vme_end <= va) {
			why = UW_SPECIAL;       /* changed since the look */
		} else {
			vm_object_lock(object);
			why = um_shm_entry_why(e);
			if (why == UW_N && (!object->alive || object->terminating || object->blocked_access)) {
				why = UW_BLOCKED;
			}
			if (why == UW_N) {
				struct um_shm *r = um_shm_of(object);
				if (r == NULL && object->um_native) {
					why = UW_OTHER;
				} else if (r == NULL && (fresh == NULL || fresh->n.size != object->vo_size)) {
					why = UW_SPECIAL;
				} else {
					struct um_shm *const f = fresh;
					if (r == NULL && um_shm_adopt(&fresh, object)) {
						r = f;
						had = os_atomic_load(&r->maps, relaxed) != NULL;
					}
					if (r == NULL) {
						um_shm_refuse(object);
					}
					why = r == NULL ? UW_OTHERMAP : um_shm_grant(r, object, pmap, e, va, need, &spare);
					if (had) {      /* what moved just left the ledgers; the object is locked: r stays */
						SHM_LOCK(r);
						if (!r->asking && r->ending == 0) {
							(void)um_shm_ask(r, LEDGER_NULL, false);        /* the next pass tells */
						}
						SHM_UNLOCK(r);
					}
				}
			}
			vm_object_unlock(object);
		}
		vm_map_range_sh_unlock(ctx, NULL);
	}
	um_shm_unused(fresh);
	if (spare != NULL) {
		kfree_type(struct um_shm_map, spare);
	}
	if (why != UW_N) {
		os_atomic_inc(&um_shm_why[why], relaxed);
		return false;
	}
	ST(US_GRANT);
	return true;
}

/* an entry without an object that the next fork will share (mmap, MAP_SHARED and MAP_ANON): it gets the object that
   fork would make (vm_map_fork_share) */
static void
um_shm_make(vm_map_t map, uint64_t start, uint64_t end)
{
	vm_map_t m2 = map;

	VM_MAP_LOCK_CTX_DECLARE(ctx);
	vm_map_lock_ctx_init(ctx);
	if (vm_map_range_ex_lock(ctx, &m2, start, end, VMRL_EX_ATOMIC | VMRL_EX_RESOLVE_COW_AND_OBJ) != KERN_SUCCESS) {
		return;
	}
	const vm_map_entry_t e = vm_map_range_atomic_next(ctx);
	const vm_object_t o = e == VM_MAP_ENTRY_NULL || e->is_sub_map || e->vme_start != start || e->vme_end != end ?
	    VM_OBJECT_NULL : VME_OBJECT(e);
	if (o != VM_OBJECT_NULL && e->inheritance == VM_INHERIT_SHARE && !e->needs_copy) {
		vm_object_lock(o);
		if (o->internal && !o->um_native && o->copy_strategy == MEMORY_OBJECT_COPY_SYMMETRIC &&
		    o->resident_page_count == 0 && !o->pager_created &&
		    o->shadow == VM_OBJECT_NULL && o->vo_copy == VM_OBJECT_NULL && os_ref_get_count_raw(&o->ref_count) == 1) {
			o->copy_strategy = MEMORY_OBJECT_COPY_DELAY;
			ST(US_MADE);
		}
		vm_object_unlock(o);
	}
	vm_map_range_ex_unlock(ctx, &m2);
}

void
um_shm_open(vm_map_t map, uint64_t start, uint64_t end)
{
	if (map != current_map() || current_thread()->vm_map_lock_ctx_held != NULL || !preemption_enabled() ||
	    !ml_get_interrupts_enabled()) {
		return;
	}
	for (uint64_t va = trunc_page_64(start), to = 0; va < end; va = to) {
		bool none = false;

		vm_map_ilk_lock_shared(map);
		const vm_map_entry_t e = vm_map_is_sealed(map) ? VM_MAP_ENTRY_NULL : vm_map_lookup(map, va);
		if (e != VM_MAP_ENTRY_NULL) {
			to = e->vme_end;
			none = !e->is_sub_map && VME_OBJECT(e) == VM_OBJECT_NULL &&
			    e->inheritance == VM_INHERIT_SHARE && e->vme_start == va &&
			    (e->protection & VM_PROT_ALLEXEC) == 0 && !e->used_for_jit;
		}
		vm_map_ilk_unlock_shared(map);
		if (to <= va) {
			return;
		}
		if (none) {
			um_shm_make(map, va, to);
		}
		if (um_shm_fault(map, va, UM_PROT_READ)) {
			ST(US_OPEN);
		}
	}
}

/* a shared object whose only obstacle is an object below it. Without the locks a hint */
static bool
um_shm_shadow_only(vm_map_entry_t e)
{
	const vm_object_t o = VME_OBJECT(e);

	return !e->needs_copy && o->shadow != VM_OBJECT_NULL && o->vo_copy == VM_OBJECT_NULL && !o->um_native && o->purgable == VM_PURGABLE_DENY &&
	       (e->protection & VM_PROT_ALLEXEC) == 0 && !e->used_for_jit && e->wired_count == 0 && e->user_wired_count == 0 && !e->iokit_acct;
}

/* stock's own step, which its faults do too (vm_object_collapse; it may let go of the object lock in between, the entry keeps the object). No lock
 * held. true: nothing is below it any more, and it may be taken. Else it stays XNU's */
static bool
um_shm_flatten(vm_map_t map, uint64_t va)
{
	struct vm_object_fault_info fi = { .interruptible = THREAD_UNINT };
	vm_map_t m2 = map, real = VM_MAP_NULL;
	vm_object_t object = VM_OBJECT_NULL;
	vm_object_offset_t offset = 0;
	vm_map_entry_t e;
	vm_prot_t prot = VM_PROT_NONE;
	boolean_t wired = FALSE;
	bool ok = false;

	VM_MAP_LOCK_CTX_DECLARE(ctx);
	vm_map_lock_ctx_init(ctx);
	if (vm_map_lookup_object_and_lock_entry(&m2, va, VM_PROT_READ, &object, &e, &offset, &prot, &wired, &fi, &real, ctx, NULL, false) != KERN_SUCCESS) {
		return false;
	}
	if (m2 == map && real == map && !wired && !e->is_sub_map && object != VM_OBJECT_NULL && VME_OBJECT(e) == object) {
		vm_object_lock(object);
		if (um_shm_entry_why(e) == UW_COW && um_shm_shadow_only(e) && object->shadow->internal) {
			vm_object_collapse(object, vm_object_trunc_page(offset), TRUE);
			ok = um_shm_entry_why(e) == UW_N;
		}
		vm_object_unlock(object);
	}
	vm_map_range_sh_unlock(ctx, NULL);
	if (ok) {
		ST(US_FLAT);
	}
	return ok;
}

/*
 * The calling task's own map, no lock held: take what may be this kind's and is not. A fault does that too, but memory that was mapped page by page
 * before it became shared (um_ho_settle after mach_make_memory_entry, a remap or a fork) has no fault any more. All the rules are um_shm_fault's.
 */
void
um_shm_sweep(vm_map_t map)
{
	uint64_t va = 0;

	if (!um_shm_on || vm_map_is_sealed(map)) {
		return;
	}
	ST(US_SWEEP);
	for (;;) {
		vm_map_entry_t e;
		uint64_t s = 0, t = 0;
		uint32_t why = UW_N;

		vm_map_ilk_lock_shared(map);
		(void)vm_map_lookup_or_next(map, va, &e);
		for (; e != vm_map_to_entry(map) && e != VM_MAP_ENTRY_NULL; e = e->vme_next) {
			if (e->vme_start < va || e->is_sub_map || (e->protection & VM_PROT_READ) == 0) {
				continue;
			}
			/* the entry's reference keeps the object while the map is locked. A guess: it is looked at again with the locks */
			why = um_shm_entry_why(e);
			const vm_object_t o = VME_OBJECT(e);
			if ((why == UW_N && !o->um_native && o->resident_page_count != 0) || (why == UW_COW && um_shm_shadow_only(e))) {
				s = e->vme_start;
				t = e->vme_end;
				break;
			}
		}
		vm_map_ilk_unlock_shared(map);
		if (t == 0) {
			return;
		}
		if ((why == UW_N || um_shm_flatten(map, s)) && um_shm_fault(map, s, UM_PROT_READ)) {
			ST(US_SWEPT);
		}
		va = t;
	}
}

/* ---- start, report ---- */

/* um_ip_enable, after um_hosted_enable; once */
void
um_shm_enable(const struct um_slot_ops_b1 *ops)
{
	thread_t th;

	if (um_shm_arg == 0 || um_ip_on == 0) {
		return;
	}
	if (!um_hosted_on) {            /* only the low-memory rule (um_hosted_room.c) bounds this memory */
		printf("xnu-um shm: off (um_shm=1 needs um_hosted=1)\n");
		return;
	}
	if (!um_native_use()) {
		printf("xnu-um shm: off (no native window)\n");
		return;
	}
	um_mapped_present_op = UM_SLOT_OPS_HAS(ops, mapped_present) ? ops->mapped_present : NULL;
	if (kernel_thread_start_priority(um_shm_thread, NULL, MINPRI_KERNEL, &th) != KERN_SUCCESS) {
		printf("xnu-um shm: off (no thread)\n");
		return;
	}
	thread_set_thread_name(th, "um_shm_settle");
	thread_deallocate(th);
	um_shm_on = true;
	printf("xnu-um shm: on: shared anonymous, named and purgeable memory of tasks in this process is the host's\n");
}

static void
um_shm_refuse_early(void)
{
	uint32_t ip = 0;

	if (um_shm_arg != 0 && (!PE_parse_boot_argn("um_inproc", &ip, sizeof(ip)) || ip == 0)) {
		printf("xnu-um shm: off (um_shm=1 needs um_inproc=1)\n");
	}
}
STARTUP(EARLY_BOOT, STARTUP_RANK_LAST, um_shm_refuse_early);

/*
 * The pages of taken objects that are XNU's, by the reason they became so. Per reason: ever/now/resident/wired/used/compressed. now: pages of live
 * objects with the mark; of these resident: XNU holds them in memory now, of which wired, and used (busy or on the way in or out) at this moment;
 * compressed: not resident, but the compressor has them. The rest of now is empty. skipped: objects somebody had locked, not in the last four.
 */
int um_shm_left_report(char *buf, size_t len);
int
um_shm_left_report(char *buf, size_t len)
{
	uint64_t c[SL_N][5] = { { 0 } }, skipped = 0;
	bool any;
	int w = 0;

	LIST_LOCK();
	const uint64_t last = um_shm_ids;
	LIST_UNLOCK();
	for (struct um_shm *r = NULL; (r = um_shm_step(r, LEDGER_NULL, last, &any)) != NULL;) {
		SHM_LOCK(r);
		if (r->dead) {
			SHM_UNLOCK(r);
			continue;
		}
		const uint8_t *const why = SHM_WHY(r);
		const vm_object_t o = (vm_object_t)(uintptr_t)r->n.object;      /* there as long as r is not dead: um_shm_drop needs its lock */
		const bool got = vm_object_lock_try_shared(o);  /* the order is object, record: no wait here */
		const bool paged = got && (o->pager != MEMORY_OBJECT_NULL || o->pager_created);
		skipped += !got;
		for (uint64_t g = 0; g < r->npages; g++) {
			if (r->bits[g >> 6] == 0) {
				g |= 63;
			} else if (um_shm_bit(r, g)) {
				c[why[g]][0]++;
				/* a resident page can have a copy in the compressor too: taken off below */
				c[why[g]][4] += paged && vm_object_compressor_pager_state_get(o, g << PAGE_SHIFT) == VM_EXTERNAL_STATE_EXISTS;
			}
		}
		if (got) {
			vm_page_t p;
			vm_page_queue_iterate(&o->memq, p, vmp_listq) {
				const uint64_t g = p->vmp_offset >> PAGE_SHIFT;
				if (g >= r->npages || !um_shm_bit(r, g) || vm_page_is_fictitious(p)) {
					continue;
				}
				c[why[g]][1]++;
				c[why[g]][2] += VM_PAGE_WIRED(p);
				c[why[g]][3] += p->vmp_busy || p->vmp_absent || p->vmp_laundry || p->vmp_cleaning || p->vmp_overwriting;
				c[why[g]][4] -= paged && vm_object_compressor_pager_state_get(o, p->vmp_offset) == VM_EXTERNAL_STATE_EXISTS;
			}
			vm_object_unlock(o);
		}
		SHM_UNLOCK(r);
	}
	w += scnprintf(buf + w, len - (size_t)w, "ever/now/resident/wired/used/compressed");
	uint64_t t[5] = { 0 }, ever = 0;
	for (int i = 0; i < SL_N; i++) {
		w += scnprintf(buf + w, len - (size_t)w, " %s:%llu/%llu/%llu/%llu/%llu/%llu", um_shm_ln[i], um_shm_lt[i], c[i][0], c[i][1], c[i][2], c[i][3], c[i][4]);
		ever += um_shm_lt[i];
		for (int k = 0; k < 5; k++) {
			t[k] += c[i][k];
		}
	}
	w += scnprintf(buf + w, len - (size_t)w, " all:%llu/%llu/%llu/%llu/%llu/%llu skipped:%llu", ever, t[0], t[1], t[2], t[3], t[4], skipped);
	return w;
}

int
um_shm_report(char *buf, size_t len)
{
	uint64_t n = 0, res = 0, xnu = 0, maps = 0, parked = 0;
	bool any;
	int w = scnprintf(buf, len, "%s", um_shm_on ? "on" : "off");

	for (struct um_shm *r = NULL; (r = um_shm_step(r, LEDGER_NULL, UINT64_MAX, &any)) != NULL;) {
		SHM_LOCK(r);
		n++;
		parked += r->dead;
		res += um_shm_slot_bytes(r, 0);
		for (uint64_t i = 0; i < SHM_HOWMANY(r->npages, 64); i++) {
			xnu += (uint64_t)__builtin_popcountll(r->bits[i]);
		}
		for (struct um_shm_map *m = r->maps; m != NULL; m = m->next) {
			maps++;
		}
		SHM_UNLOCK(r);
	}
	w += scnprintf(buf + w, len - (size_t)w, " live:%llu/%llukb records:%llu parked:%llu maps:%llu present_kb:%llu xnupages:%llu", um_shm_live[0],
	    um_shm_live[1] >> 10, n, parked, maps, res >> 10, xnu);
	for (int i = 0; i < US_N; i++) {
		w += scnprintf(buf + w, len - (size_t)w, " %s:%llu", um_shm_sn[i], um_shm_st[i]);
	}
	w += scnprintf(buf + w, len - (size_t)w, " | not:");
	for (int i = 0; i < UW_N; i++) {
		w += scnprintf(buf + w, len - (size_t)w, " %s:%llu", um_shm_wn[i], um_shm_why[i]);
	}
	return w;
}
