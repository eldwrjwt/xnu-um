/* um_hosted.h - host-owned private memory (um_hosted.c). SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef UM_HOSTED_H
#define UM_HOSTED_H
#include <kern/ledger.h>
#include "um_native_kind.h"    /* PMAP_OPTIONS_UM_DELETE: vm_map_delete, the data goes. Any other remove only takes rights away from such a range */
/* who asked for a conversion; the last two are the um_native hooks: fault (rights came back), shared */
extern uint32_t um_hosted_bytes;           /* 1: no conversion where stock copies bytes or only looks at the object */
extern uint64_t um_hosted_bytes_n[3];      /* calls that went without: copyin, overwrite, purgable_control */
enum { UM_HO_FORK, UM_HO_COPYIN, UM_HO_REMAP, UM_HO_EXTRACT, UM_HO_WIRE, UM_HO_PROTECT, UM_HO_INHERIT, UM_HO_PURGE, UM_HO_ADVICE,
       UM_HO_OVERWRITE, UM_HO_MOVE, UM_HO_UPL, UM_HO_FAULT, UM_HO_SHARED, UM_HO_NWHY };
extern bool um_hosted_on;
void um_hosted_owner(task_t task, vm_map_t map); /* map is task's (a thread made, on its way to user mode, exec) */
extern uint32_t um_hosted_arg;          /* asked for at boot (um_hosted=1); um_hosted_on says whether it is on */
/* the host calls of this mode (um_pmap.c), set by um_hosted_enable; NULL: not there. take and self: both or none */
extern int64_t (*um_hosted_take_op)(uint64_t as, uint64_t va, uint64_t size, const uint64_t *pa, uint32_t *present);
extern int64_t (*um_hosted_present_op)(uint64_t as, const uint64_t (*r)[2], uint32_t n);
extern int64_t (*um_hosted_pages_op)(uint64_t as, const uint64_t (*r)[2], uint32_t n, uint64_t base, uint64_t *bits);
extern int64_t (*um_hosted_anon_op)(uint64_t as);
extern int64_t (*um_hosted_unshared_op)(uint64_t as, const uint64_t (*r)[2], uint32_t n);
extern int64_t (*um_hosted_advise_op)(uint64_t as, uint64_t va, uint64_t size, uint32_t how);
extern int64_t (*um_hosted_lazy_op)(uint64_t as);
extern int64_t (*um_hosted_fold_op)(uint64_t as, uint64_t va, uint64_t size, uint32_t prot, uint64_t *bits);
extern int64_t (*um_hosted_give_op)(uint64_t as, uint64_t va, uint64_t size, uint32_t prot, const uint64_t *pa);
extern int64_t (*um_ip_clone_op)(uint64_t *as, uint64_t from, const uint64_t (*r)[2], uint32_t n);
extern int (*um_ip_self)(uint64_t as);
struct um_slot_ops_b1;
void um_hosted_enable(const struct um_slot_ops_b1 *ops);   /* um_kb_enable, in-process mode on: the host calls of this mode */
/* um_hosted_room.c: before Linux runs out of memory XNU ends a program */
void um_hosted_room_start(const struct um_slot_ops_b1 *ops);
int um_hosted_room_report(char *buf, size_t len);
void *um_hosted_find(int pid, uint64_t uid);    /* um_hosted_bsd.c */
/*
 * Every task but the kernel's, each with a reference (um_tasks_take, um_hosted.c). tasks_threads_lock is held only to
 * take the references; the caller locks each task after that. A task's own lock may be held for seconds (while its
 * threads stop), and whoever waits for it with tasks_threads_lock held stops every fork, exec, exit and new thread.
 * um_tasks_put gives them back with no lock held: a last reference ends the task, and its map with it.
 */
struct um_tasks {
	task_t  *t;
	uint32_t n, size;
};
struct um_tasks_note {
	const char *who;                /* NULL: none of ours has the lock */
	uint64_t    since;              /* mach_absolute_time */
	thread_t    th;                 /* compared only */
};
extern struct um_tasks_note um_tasks_note;
void um_tasks_take(struct um_tasks *ts, const char *who);
void um_tasks_put(struct um_tasks *ts);
void um_hosted_end_proc(void *proc, uint64_t size, uint64_t room);
void um_hosted_end_pieces(void *proc, uint32_t n);
void um_hosted_many(void);              /* a program has too many pieces: ends it. Any context */
bool um_pmap_hosted_many(pmap_t pmap, uint32_t *n);
extern uint32_t um_nr_many;
extern uint32_t um_ho_n;
bool um_hosted_p1_ok(void);
vm_object_t um_hosted_grant(pmap_t pmap, vm_map_serial_t serial, uint64_t va, uint64_t size, vm_prot_t prot, vm_prot_t maxprot, int alias);
/*
 * What stock will ask of the entries of the range, for a look before any page is moved. 0: stock asks nothing, no look. It is a filter
 * only: "no" and "can't tell" both leave the pages where they are and stock answers; "yes" gives no access, stock still asks itself.
 */
#define UM_HN(cur, max) (1u << 31 | (uint32_t)((cur) & VM_PROT_ALL) | (uint32_t)((max) & VM_PROT_ALL) << 8)
#define UM_HN_WIRED     (1u << 16)      /* not asked of an entry that is wired already */
#define UM_HN_FIRST     (1u << 17)      /* only the entry at start counts */
#define UM_HN_SHARE     (1u << 18)      /* shared remap: stock prepares the memory for sharing, which moves its pages, and asks for the protection after
                                           that. The only call that may move pages and be refused; counted apart */
#define UM_HN_PART      (1u << 19)      /* a write: stock does what comes before the first entry that is not writable, then fails */
#define UM_HB_ASIS      (1 << 30)       /* in the value of um_hosted_begin: nothing was moved */
bool um_hosted_nocow(int alias);
bool um_ho_zone(int alias);     /* a malloc tag the boot-arg lets in */
bool um_hosted_zone_ok(int alias, uint64_t size, vm_prot_t prot, vm_prot_t maxprot);     /* a malloc zone a grant could take */
void um_hosted_unmap(pmap_t pmap, uint64_t start, uint64_t end);                          /* a delete: parts of ranges leave the charge */
void um_pmap_hosted_up(pmap_t pmap, uint64_t start, uint64_t end, uint64_t pa, uint64_t size, vm_prot_t prot);
/* vm_map_protect gave more */
void um_ho_rights(vm_object_t object, pmap_t pmap, uint64_t start, uint64_t end, uint64_t off, vm_prot_t prot);
bool um_pmap_hosted_cut(pmap_t pmap, uint64_t start, uint64_t end, uint64_t pa, uint64_t size, uint64_t *charged);
int um_hosted_begin(vm_map_t map, uint64_t start, uint64_t end, int why, uint32_t need);
int um_hosted_gate(vm_map_t map);        /* no new grants for map until um_hosted_end */
bool um_hosted_gated(vm_map_t map);      /* a gate of map is up: no hand-over. To stay so for a new record: in the hold that adds it */
void um_hosted_end(int begun, vm_map_t map);
void um_hosted_end_kr(int begun, int why, kern_return_t kr, vm_map_t map, uint64_t start, uint64_t end);
void um_hosted_keep(pmap_t pmap, uint64_t start, uint64_t end);
/* 1: all of it, 0: not from the start on, -1: only the first entries */
int um_ho_look(vm_map_t map, uint64_t start, uint64_t end, uint32_t need);
/* charging (um_hosted.c): the footprint of a task with private memory, and the step before the ledger callbacks run */
kern_return_t um_hosted_balance(ledger_t l, ledger_entry_id_t entry, bool settle, ledger_amount_t *v);
void um_hosted_peak(ledger_t l, bool reset);
void um_hosted_before_delete(pmap_t pmap, uint64_t size, bool ending);
bool um_hosted_limit_set(task_t task);
/* um_w_ledger.c: the ledger as it is, with the bound */
kern_return_t um_ledger_balance_raw(ledger_t l, ledger_entry_id_t entry, bool settle, ledger_amount_t *v);
ledger_amount_t um_ledger_max_raw(ledger_t l, ledger_entry_id_t entry, bool interval);
void um_ledger_callback_again(ledger_t l);
bool um_ledger_callback_owed(ledger_t l);        /* a footprint callback is due and its task was not told */
#define UM_FP_EV 128
extern struct um_fp_ev { int pid; char what; int64_t bytes, limit; uint64_t ns; } um_fp_ev[UM_FP_EV];  /* the last callbacks and limits set, a ring */
extern uint32_t um_fp_ev_n;
extern uint64_t um_fp_cb[4];                    /* um_w_task.c */
void um_ledger_max_set(ledger_t l, ledger_entry_id_t entry, bool interval, ledger_amount_t v);
void um_hosted_ast(void);
struct um_nprog;
struct um_nobj *um_hosted_np_gone(struct um_nprog *np);        /* np locked, its page map goes. Then without the lock: */
void um_hosted_owed_free(struct um_nobj *h);
bool um_hosted_fatal_limit(void *proc);         /* um_hosted_bsd.c: is one of them fatal? */
int64_t um_hosted_low_limit(void *proc);        /* um_hosted_bsd.c: the lowest limit the process has, 0 none */
uint32_t um_hosted_resident(vm_map_t map, uint64_t va, uint32_t n, uint64_t *bits);     /* um_w_vm_map.c */
uint64_t um_hosted_held(vm_map_t map, uint64_t start, uint64_t end, uint64_t *bits);
extern uint64_t um_ho_nocover[2];       /* pages it left alone: the host's piece is there; an object on top of want has the page at the host or lost it */
uint32_t um_hosted_enter(vm_map_t map, uint64_t va, uint64_t end, vm_object_t want, uint64_t off, uint64_t *next);
int um_hosted_report(char *buf, size_t len);
/* um_pmap.c */
#define UM_HO_PIECES 16384u      /* a process with more pieces than this gets no more by folds and read-only ranges */
#define UM_HP_ZERO   (1ull << 32)       /* um_pmap_hosted_list, in the word with the rights: a zero piece, not charged */
kern_return_t um_pmap_hosted_map(pmap_t pmap, uint64_t va, uint64_t size, uint64_t pa, vm_prot_t prot, bool zero);
bool um_pmap_hosted_next_z(pmap_t pmap, uint64_t start, uint64_t end, uint64_t pa, uint64_t size, uint64_t *va, uint64_t *rpa, uint64_t *len, bool *zero);
bool um_pmap_hosted_zdrop(pmap_t pmap, uint64_t va, uint64_t len);
extern uint64_t um_hz_again[3];
void um_pmap_hosted_zero(pmap_t pmap, uint64_t r[4]);
bool um_pmap_hosted_next(pmap_t pmap, uint64_t start, uint64_t end, uint64_t pa, uint64_t size, uint64_t *va, uint64_t *rpa, uint64_t *len);
kern_return_t um_pmap_hosted_take(pmap_t pmap, uint64_t va, uint64_t cookie, uint64_t len, const uint64_t *pa, uint32_t *present);
uint64_t um_pmap_hosted_bytes(pmap_t pmap);
int um_pmap_hosted_advise(pmap_t pmap, uint64_t start, uint64_t end, uint64_t pa, uint64_t size, uint32_t how);
int64_t um_pmap_hosted_lazy(pmap_t pmap);
int64_t um_pmap_hosted_anon(pmap_t pmap);
uint64_t *um_pmap_hosted_seen(pmap_t pmap);
bool um_hosted_advice_ok(vm_map_t map);        /* free and reuse advice for this map needs no conversion */
void um_hosted_free(vm_object_t object, uint64_t start, uint64_t size, bool reusable);
int um_pmap_hosted_present(pmap_t pmap, uint64_t *at, uint64_t end, uint64_t *sum, bool unshared, uint64_t base, uint64_t *bits);
bool um_hosted_exceeded(bool critical);         /* critical: the limit, else its warning level. A limit's callback for the calling task: is it true? */
void um_task_check_ledger(task_t task);          /* um_w_task.c: its threads run ledger_ast on their way to user mode */
uint32_t um_pmap_hosted_list(pmap_t pmap, uint64_t (*r)[4], uint32_t max);
bool um_pmap_hosted_same(pmap_t pmap, const uint64_t (*r)[4], uint32_t n);
bool um_pmap_hosted_adopt(pmap_t pmap, uint64_t as, const uint64_t (*r)[4], uint32_t n);
/* fork by clone: Linux copies the host-owned ranges on write (um_hosted.c um_hofk_*). machdep.um.hosted_fork */
struct um_hofk_e {                        /* an entry that shows a host-owned object */
	uint64_t    start, end, off;
	const void *object;             /* compared only */
	uint32_t    refs, o;            /* references to the object; its record in um_hofk.o */
	uint16_t    alias;
	uint8_t     prot, maxprot, why; /* why: UM_HOFK_ODD_*, 0: Linux can copy it */
	bool        copy, seen;         /* the child gets it; the loop met it, unchanged */
};
struct um_hofk_o {                        /* a record */
	const void *object;
	uint64_t    va, size, pa, bytes, seen[4];       /* bytes: of its pieces that the child gets */
	uint32_t    n;                  /* entries */
	uint16_t    alias;
	uint8_t     sh, why;
	uint64_t    cpa;                /* the child's record and object; own: a reference of ours */
	void       *own;
};
/* why a range is converted before the fork */
enum { UM_HOFK_ODD_NONE, UM_HOFK_ODD_PAGES, UM_HOFK_ODD_ENTRY, UM_HOFK_ODD_REFS, UM_HOFK_ODD_N };
/* an entry that the first pass of a clone fork has given to the child (um_w_vm_map.c) */
struct um_hofk_d {
	uint64_t    start, end, off;
	const void *object;
	bool        needs_copy, share, pushed, sub;     /* pushed: a delayed copy; a later write leaves the old page in the child's object. sub: a submap */
};
struct um_hofk {
	pmap_t      pmap;
	int         gate;
	uint32_t    ne, no, np, nc, seen, ea;           /* ea: room in e */
	bool        bad;                /* an entry was not as it should be: this map is thrown away */
	bool        nomem;              /* a list could not be had */
	struct um_hofk_e *e;              /* by address */
	struct um_hofk_o *o;              /* by object */
	uint64_t  (*p)[4];              /* the parent's host-owned pieces, all of them, by address: va, end, cookie, rights */
	uint64_t  (*c)[4];              /* the child's; cookies of the parent until its records are made */
	uint32_t   *co;                 /* the record of each */
	/* one moment for all of it (um_hofk_next) */
	uint32_t    pass, room, nd, di, nh;             /* room: in d and h */
	struct um_hofk_d *d;              /* first pass, by address */
	struct vm_map_entry **h, *cur;  /* the parent's entries kept locked; the one to keep next */
	vm_map_t    map;
	uint64_t    t0;                 /* the first one was kept */
};
extern uint32_t um_hosted_fork;
struct um_hofk *um_hofk_begin(vm_map_t map);        /* NULL: fork the old way */
struct um_hofk *um_hofk_cur(void);                  /* the calling thread's */
bool um_hofk_finish(struct um_hofk *f, vm_map_t child);
int um_hofk_prepare(pmap_t pmap);                 /* um_pmap_prepare, but nothing for the child of a clone fork */
void um_hofk_end(struct um_hofk *f);
bool um_hofk_calm(const struct um_hofk *f, vm_map_t child);         /* nothing that the first pass copied was written since */
void um_hofk_unhold(struct um_hofk *f);             /* the kept entries are let go; again: nothing */
void um_hofk_held(uint64_t ns, uint32_t n);
uint32_t um_hofk_entries(vm_map_t map, struct um_hofk_e *v, uint32_t max);         /* um_w_vm_map.c: how many there are; the first max go into v */
kern_return_t um_hofk_enter(vm_map_t map, const struct um_hofk_e *e, vm_object_t object);
#endif
