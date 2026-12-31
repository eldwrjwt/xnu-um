/* um_ho_adopt.h - every plain private anonymous entry becomes host-owned (boot-arg um_hosted_all=1).
 * SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef UM_HO_ADOPT_H
#define UM_HO_ADOPT_H
extern uint32_t um_hosted_all;          /* boot-arg um_hosted_all: 1 on */
/* why an entry stays with XNU, by the last look at it; and what was done */
enum { UM_HA_N_ADOPT, UM_HA_N_STEP, UM_HA_N_RAISE, UM_HA_N_PAGES, UM_HA_N_KIB, UM_HA_N_GATE, UM_HA_N_LIMIT, UM_HA_N_ROOM, UM_HA_N_SHARED, UM_HA_N_CHAIN,
       UM_HA_N_PAGED, UM_HA_N_PAGE, UM_HA_N_MOVED, UM_HA_N_GIVE, UM_HA_N_SWEEP, UM_HA_N_SLOT, UM_HA_N_SPUR, UM_HA_N_GIVENS, UM_HA_N_FILE, UM_HA_N_PURGE, UM_HA_N_SIGNED, UM_HA_N_DEEP, UM_HA_N_MANY, UM_HA_N_ZKIB, UM_HA_N_N };
extern uint64_t um_ha_n[UM_HA_N_N];
/* limits and the VM total, end form (um_hosted_exact=1) */
extern uint32_t um_hosted_exact;
struct um_ho_need {             /* why a step was not opened */
	uint8_t  why;           /* UM_HO_NEED_* */
	bool     last;          /* in: folded already, open one page whatever the limit says */
	uint8_t  cause;         /* with ROOM: UM_HO_W_* */
	uint64_t size;
};
enum { UM_HO_NEED_NONE, UM_HO_NEED_FOLD, UM_HO_NEED_ROOM };
/* what a thread waits for the balloon for: a fork (all of the parent at once), the next step of a range of ours, a range that becomes ours */
enum { UM_HO_W_FORK, UM_HO_W_STEP, UM_HO_W_NEW, UM_HO_W_OTHER, UM_HO_W_N };
void um_ho_slim(vm_map_t map);                          /* the calling task, no locks: opened memory that was never touched goes, and its charge */
int um_ho_wait(uint64_t size, uint32_t cause);          /* no locks: 1 the balloon covers size more, 0 it does not, -1 the thread is being ended */
struct um_nobj;
uint64_t um_ho_ask(uint64_t want, struct um_ho_need *need, bool *near);        /* how much of want the limit of the calling task allows: want, a page, or 0 and need says why */
void um_ho_opened(struct um_nobj *h, pmap_t pmap, uint64_t va, uint64_t bytes, bool fill);     /* object held: near a limit the page of the fault is there before the fault ends */
bool um_pmap_hosted_fold(pmap_t pmap, uint64_t *at, uint64_t end, uint64_t pa, uint64_t size, uint64_t *gone, uint64_t *left);
uint64_t um_pmap_pieces(pmap_t pmap);                    /* host-owned ranges of the pmap, a hint (no lock) */
/* the balloon thread (um_native.c), pages */
uint64_t um_hosted_nb_want(void);                       /* what it should hold for us */
bool um_hosted_nb_cover(uint64_t pages);                /* what it holds. false: less than what is open, do not give back */
void um_hosted_nb_short(uint64_t missing);              /* XNU has no free pages for the rest */
void um_nb_wake(void);
extern uint64_t um_nb_reserve;                          /* bytes of what it holds that are only kept for the next process */
#define UM_HA_INC(k) os_atomic_inc(&um_ha_n[k], relaxed)
/* a range is opened in steps, at most UM_HO_STEPS of at least 256 KiB */
#define UM_HO_STEPS 256u
static inline uint8_t
um_ho_shift(uint64_t size)
{
	uint8_t sh = 18;
	while (((size + (1ull << sh) - 1) >> sh) > UM_HO_STEPS) {
		sh++;
	}
	return sh;
}
/* a user fault, or one of a copy to or from the caller's own memory, before stock's (no locks). true: something changed, touch it again */
/* 2: the thread is being ended while it waited for memory */
int um_hosted_touch(vm_map_t map, uint64_t va, vm_prot_t prot);
/* the calling task, no locks: entries that went back to XNU, or came from another task, go to the host again */
void um_hosted_sweep(vm_map_t map);
void um_hosted_sweep_now(vm_map_t map);         /* before a fork by clone, due or not */
/* um_hosted.c */
bool um_ho_can_adopt(vm_map_t map);
uint64_t um_ho_opening(void);                           /* the most one first touch opens, a power of 2 */
bool um_ho_opening_ok(uint64_t bytes);                  /* may it be that much: no limit near, and the balloon covers it now */
/* um_pmap.c. A host-owned piece with the rights prot is at va already: another thread opened it. True only once in a row for a thread and an address */
bool um_pmap_hosted_there(pmap_t pmap, uint64_t va, vm_prot_t prot);
/* entry locked exclusively, object is its object: open the step at va, or give a piece there the rights of the entry. false: stock's fault */
bool um_ho_open(vm_object_t object, pmap_t pmap, uint64_t va, uint64_t start, uint64_t end, uint64_t off, vm_prot_t prot, struct um_ho_need *need);
/* a record and an object for [va, va + size), of which the steps in open are charged; the object comes back locked, with the copy marks of like
   (NULL: none). NULL: refused */
struct um_nobj *um_ho_make(vm_map_t map, uint64_t va, uint64_t size, int alias, const uint64_t open[UM_HO_STEPS / 64], uint8_t sh, uint64_t less, vm_object_t like,
    vm_object_t *object, struct um_ho_need *need);
void um_ho_given(struct um_nobj *h, uint8_t block);     /* all of open is in the process and in the page map; block: log2 of a first block, or 0 */
/* smaller first steps: less of um_ho_make: bytes of the open steps that are not given now. The first block's log2, 0: whole steps, as before */
uint8_t um_ho_grow0(void);
void um_ho_unmake(struct um_nobj *h, vm_object_t object);       /* nothing of it was given yet */
bool um_ho_is_anon(const void *object);          /* one of ours */
uint64_t um_ho_cookie(const struct um_nobj *h);
bool um_ho_is(const void *object);
void um_ho_back(vm_map_t map, uint64_t start, uint64_t end);    /* the calling task: what is there goes to XNU, mapped and charged by page */
bool um_ho_due(vm_map_t map);                   /* is a sweep due? Asked by the sweep: it is not any more */
void um_ho_due_again(pmap_t pmap);
/* um_pmap.c: private memory of the process at [va, va + size) with the contents of the guest pages pa[] (0: zero). No leaf lies in there, and the
   caller holds the entry */
kern_return_t um_pmap_hosted_give(pmap_t pmap, uint64_t va, uint64_t size, uint64_t cookie, vm_prot_t prot, const uint64_t *pa);
bool um_pmap_hosted_raise(pmap_t pmap, uint64_t va, uint64_t start, uint64_t end, vm_prot_t prot);
void um_pmap_ho_due_set(pmap_t pmap);
int um_pmap_ho_due(pmap_t pmap, bool take);     /* !take: is one due that nobody was told of? It is told now. take: -1: due, but too early */
#endif
