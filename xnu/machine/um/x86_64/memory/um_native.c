/*
 * um_native.c - P-G1 native anonymous memory, guest side (prototype, off by default).
 *
 * The host gives a guest-physical window [um_nat_base, +um_nat_size) above the GPU window (own memfd,
 * physmap-covered) and three ops: nat_alloc (a zero-filled range), nat_free (punch a subrange), nat_mincore
 * (host residency, one byte per page). Native anonymous objects get their pages from it: one as_map maps a
 * whole entry, the host allocates on first touch, and XNU never zero-fills, queues or compresses those pages.
 *
 * This file is step 1 of G1.8: the window and op detection, the state and the counters. Everything is off
 * unless the host provides the window (UM_BOOTEXT_HAVE_NATIVE, nat_size != 0, the three ops in the table)
 * and the boot-arg / boot_ext tunable um_native_anon=1 is set. Until runtime's prom7 the host has none of it.
 */
#define VM_UNSAFE_TYPES 1
#include <mach/mach_types.h>
#include <kern/kern_types.h>
#include <kern/kalloc.h>
#include <kern/locks.h>
#include <vm/vm_page_internal.h>
#include <vm/vm_object_internal.h>
#include <kern/startup.h>
#include <kern/misc_protos.h>
#include <os/atomic_private.h>
#include <mach/vm_param.h>
#include <mach/vm_statistics.h>
#include <vm/pmap.h>
#include <pexpert/pexpert.h>
#include <kern/thread.h>
#include <kern/sched.h>
#include <kern/sched_prim.h>
#include <kern/clock.h>
#include <sys/event_private.h>      /* the pressure levels (balloon of host-owned memory) */
#include <um/hostops.h>
#include "um_private.h"
#include "um_native_kind.h"
#include "um_shm.h"
#include "um_hosted.h"
#include "um_ho_adopt.h"

static TUNABLE(uint32_t, um_native_anon, "um_native_anon", 0);

uint64_t um_nat_base, um_nat_size;      /* guest-physical window (boot_ext only) */
bool um_native_on;                      /* window + ops + um_native_anon=1 */
static bool um_nat_ops;                 /* window + ops: what um_shm.c needs */
/*
 * vm_map_enter calls um_native_grant while this is set: native on, or the anon census (GPU 12-24, CoreAnimation
 * surfaces: which tags and sizes of fresh private anonymous entries are there, to pick the G1 grant tags). Boot-arg
 * um_anon_census=0 turns the census off. machdep.um.anoncensus: "tag/class:entries:KiB" per non-empty cell; classes
 * <64K, 64K-1M, 1-4M, 4-16M, 16M+.
 */
bool um_native_hook;
static TUNABLE(bool, um_anon_census, "um_anon_census", true);
/*
 * What is granted, a bit mask (boot-arg um_native_policy). Not set: UM_NP_GRANT with um_native_anon=1, else 0.
 *   UM_NP_GRANT   1  grant at all: MALLOC_TINY, _SMALL, _NANO, stacks, small untagged entries, um_native_tag0..3
 *   UM_NP_NOCOW   2  also ranges that stock gives a no-cow object: vm_map_enter offers them first (um_native_nocow_defer)
 *   UM_NP_DYLD    8  + VM_MEMORY_DYLD, VM_MEMORY_DYLD_MALLOC
 *   UM_NP_MALLOC 16  + VM_MEMORY_MALLOC, VM_MEMORY_MALLOC_MEDIUM
 */
#define UM_NP_GRANT     1u
#define UM_NP_NOCOW     2u
#define UM_NP_DYLD      8u
#define UM_NP_MALLOC    16u
static TUNABLE_WRITEABLE(uint32_t, um_native_policy, "um_native_policy", UINT32_MAX);   /* written once, at start */
#define UM_AC_CLASSES 5u
static uint64_t um_ac_n[256][UM_AC_CLASSES], um_ac_kb[256][UM_AC_CLASSES];
static const char *um_native_why = "not started";

static int64_t (*um_nat_alloc_op)(uint64_t size, uint64_t *pa);
static int64_t (*um_nat_free_op)(uint64_t pa, uint64_t size);
static int64_t (*um_nat_mincore_op)(uint64_t pa, uint64_t size, uint8_t *vec);

/* counters (machdep.um.native): [0] ranges allocated, [1] bytes allocated, [2] ranges/subranges freed,
   [3] bytes freed, [4] alloc failures, [5] mincore calls, [6] demotions (shared / named / wired / UPL), [7] debug-check violations,
   [8] pages copied out by the fault fill, [9] grants, [10] grants refused by a cap, [11] fills of a page the host
   never had (zero fill), [12] fills short of memory, [13] objects torn down, [14] zero-range punches,
   [15] grants whose pmap map failed */
uint64_t um_native_st[16];
extern uint64_t um_native_tst[3];       /* G1 surface tags (below) */
uint64_t um_native_live;                /* bytes of live native objects (granted, not yet torn down) */
uint64_t um_nat_hw;                     /* high-water offset of nat_alloc ranges in the window */
/* balloon (G1.9 part 1, at the end): [0] held pages, [1] target, [2] native resident pages (last sample),
   [3] grabbed, [4] given back, [5] passes short of free pages, [6] passes, [7] peak held, [8] host punches,
   [9] last shortfall pages, [10] sample failures. The balloon of host-owned memory (um_hosted_exact=1) also: [11] runs punched,
   [12] pages waiting for their punch, [13] of these given back unpunched, [14] punch time (ns), [15] wakes during a pass,
   [16] grab time (ns), [17] most pages waiting for a punch, [18] pages whose host copy was gone already */
uint64_t um_nb_st[21];
static void um_nb_start(void);
bool um_pmap_discarded(ppnum_t pn);     /* <arch>/um_pmap.c: host copy already discarded */

/* called from um_vm_init (early, before kalloc) after the GPU window; returns what physmap_max grows by */
uint64_t um_native_early_window(uint64_t prev_end);
uint64_t
um_native_early_window(uint64_t prev_end)
{
	uint64_t b, s;

	if (!UM_BEXT_HAS(nat_size) || !(um_bext->flags & UM_BOOTEXT_HAVE_NATIVE) || um_bext->nat_size == 0) {
		um_native_why = "no window";
		return 0;
	}
	b = um_bext->nat_base;
	s = um_bext->nat_size;
	/*
	 * runtime 12-24: the window starts at or above the end of every earlier window. The gap is the GPU window's host
	 * part (device rings, shm: host-backed memfd memory, XNU_UM_GPU_HOST_MB) and is covered by the physmap too.
	 */
	if (b < prev_end || ((b | s) & ((2ull << 20) - 1)) != 0 || atop_64(b + s) > (uint64_t)PPNUM_MAX ||
	    atop_64(s) > UINT32_MAX || b - prev_end > (1ull << 30)) {
		um_native_why = "window below an earlier window, not 2 MiB aligned, or too large";
		return 0;
	}
	um_nat_base = b;
	um_nat_size = s;
	return b + s - prev_end;        /* physmap_max = nat_base + nat_size */
}

bool um_pa_is_native(uint64_t pa);
bool
um_pa_is_native(uint64_t pa)
{
	return pa - um_nat_base < um_nat_size;
}

static void
um_native_start(void)
{
	bool anon = um_native_anon;

	if (um_nat_size == 0) {
		printf("xnu-um native: off (%s)\n", um_native_why);
		um_native_hook = um_anon_census || um_hosted_arg;
		um_native_policy = 0;
		if (um_hosted_arg && um_hosted_exact != 0) {
			um_nb_start();
		}
		return;
	}
	um_nat_alloc_op = um_hostop_sz(nat_alloc);
	um_nat_free_op = um_hostop_sz(nat_free);
	um_nat_mincore_op = um_hostop_sz(nat_mincore);
	if (um_nat_alloc_op == NULL || um_nat_free_op == NULL || um_nat_mincore_op == NULL) {
		um_native_why = "host has no nat_alloc/nat_free/nat_mincore";
		anon = false;
	} else {
		um_nat_ops = true;
	}
	if (!um_nat_ops) {
		/* the reason is set */
	} else if (!anon) {
		um_native_why = "um_native_anon=0";
	} else {
		um_native_why = "on";
		um_native_on = true;
	}
	printf("xnu-um native: window [%#llx, %#llx) %llu MiB, %s\n", um_nat_base, um_nat_base + um_nat_size,
	    um_nat_size >> 20, um_native_why);
	um_native_hook = um_native_on || um_anon_census || um_hosted_arg;
	if (um_native_policy == UINT32_MAX) {
		um_native_policy = um_native_on ? UM_NP_GRANT : 0;
	}
	if (um_native_on || (um_hosted_arg && um_hosted_exact != 0)) {
		um_nb_start();
	}
}
STARTUP(EARLY_BOOT, STARTUP_RANK_LAST, um_native_start);

/* a new zero-filled native range of size bytes (page multiple); 0 or a negative errno */
int64_t um_native_alloc(uint64_t size, uint64_t *pa);
int64_t
um_native_alloc(uint64_t size, uint64_t *pa)
{
	int64_t r;

	if (!um_nat_ops || size == 0 || (size & PAGE_MASK) != 0) {
		return -22;   /* EINVAL */
	}
	r = um_nat_alloc_op(size, pa);
	if (r == 0 && (!um_pa_is_native(*pa) || !um_pa_is_native(*pa + size - 1) || (*pa & PAGE_MASK) != 0)) {
		panic("xnu-um native: host nat_alloc returned [%#llx, +%#llx) outside the window", *pa, size);
	}
	if (r == 0) {
		os_atomic_max(&um_nat_hw, *pa + size - um_nat_base, relaxed);
		os_atomic_inc(&um_native_st[0], relaxed);
		os_atomic_add(&um_native_st[1], size, relaxed);
	} else {
		os_atomic_inc(&um_native_st[4], relaxed);
	}
	return r;
}

/* give back a page-aligned subrange of earlier um_native_alloc ranges */
void um_native_free(uint64_t pa, uint64_t size);
void
um_native_free(uint64_t pa, uint64_t size)
{
	int64_t r;

	if (size == 0) {
		return;
	}
	assert(um_nat_ops && um_pa_is_native(pa) && um_pa_is_native(pa + size - 1));
	r = um_nat_free_op(pa, size);
	if (r != 0) {
		panic("xnu-um native: host nat_free [%#llx, +%#llx) = %lld", pa, size, r);
	}
	os_atomic_inc(&um_native_st[2], relaxed);
	os_atomic_add(&um_native_st[3], size, relaxed);
}

/* resident pages of [pa, +size) on the host, or -1; vec (optional) gets one byte per page, bit 0 = resident */
int64_t um_native_resident(uint64_t pa, uint64_t size, uint8_t *vec);
int64_t
um_native_resident(uint64_t pa, uint64_t size, uint8_t *vec)
{
	uint8_t buf[256];
	int64_t n = 0;

	if (!um_nat_ops) {
		return -1;
	}
	os_atomic_inc(&um_native_st[5], relaxed);
	for (uint64_t o = 0; o < size;) {
		uint64_t c = MIN(size - o, (uint64_t)sizeof(buf) << PAGE_SHIFT);
		uint8_t *v = vec != NULL ? vec + (o >> PAGE_SHIFT) : buf;
		if (um_nat_mincore_op(pa + o, c, v) != 0) {
			return -1;
		}
		for (uint64_t i = 0; i < (c >> PAGE_SHIFT); i++) {
			n += v[i] & 1;
		}
		o += c;
	}
	return n;
}

/*
 * G1.8 step 3: the native object registry and the fault fill (decided 12-24: fault hook plus registry; the object
 * stays internal anonymous memory with no pager). An entry maps a VM object to its native range [pa, pa + size)
 * at object offset 0. The vm_fault hooks (xnu/patches/um, next step) call um_native_fault_fill() with the object
 * locked when the object carries the um_native bit; until then nothing registers and every lookup misses.
 */
extern int proc_selfpid(void);
extern pmap_t get_task_pmap(task_t task);
#define UM_NREG_BUCKETS 1024u
static struct um_nobj *um_nreg[UM_NREG_BUCKETS];
static LCK_GRP_DECLARE(um_native_lck_grp, "um_native");
LCK_MTX_DECLARE(um_nreg_lock, &um_native_lck_grp);
uint64_t um_nreg_st[8];
uint64_t um_nreg_at[8][3];
#if XNU_UM_TESTS
static uint64_t um_nreg_t0;             /* both by the holder */
static uint32_t um_nreg_sw;
#endif

static inline void
um_nreg_held(void)
{
#if XNU_UM_TESTS
	um_nreg_sw = current_thread()->c_switch;
	um_nreg_t0 = mach_absolute_time();
#endif
}

void
um_nreg_take(void)
{
	lck_mtx_lock(&um_nreg_lock);
	um_nreg_held();
}

void
um_nreg_sleep(event_t ev)
{
	(void)lck_mtx_sleep(&um_nreg_lock, LCK_SLEEP_DEFAULT, ev, THREAD_UNINT);
	um_nreg_held();
}

void
um_nreg_drop_at(__unused uint32_t at)
{
#if XNU_UM_TESTS
	const bool off = current_thread()->c_switch != um_nreg_sw;
	uint64_t ns = 0;

	absolutetime_to_nanoseconds(mach_absolute_time() - um_nreg_t0, &ns);
	um_nreg_st[0]++;
	um_nreg_st[1] += ns;
	um_nreg_st[off ? 2 : 4] += ns > NSEC_PER_MSEC;
	for (int i = 0; ns > NSEC_PER_MSEC && i < 8; i++) {
		if (um_nreg_at[i][0] == at || um_nreg_at[i][0] == 0) {
			um_nreg_at[i][0] = at;
			um_nreg_at[i][1]++;
			um_nreg_at[i][2] = MAX(um_nreg_at[i][2], ns);
			break;
		}
	}
	if (ns > um_nreg_st[off ? 3 : 5]) {
		um_nreg_st[off ? 3 : 5] = ns;
		um_nreg_st[off ? 7 : 6] = at;
	}
#endif
	lck_mtx_unlock(&um_nreg_lock);
}
static uint32_t um_nreg_n;             /* window ranges */
#define UM_NREG_PBUCKETS 256u
static struct um_nobj *um_nreg_p[UM_NREG_PBUCKETS];

static inline uint32_t
um_nreg_bucket(const void *object)
{
	return (uint32_t)(((uintptr_t)object >> 6) * 0x9E3779B1u) & (UM_NREG_BUCKETS - 1);
}

static inline struct um_nobj **
um_nreg_phead(pmap_t pmap)
{
	return &um_nreg_p[((uint32_t)(((uintptr_t)pmap >> 6) * 0x9E3779B1u) >> 16) % UM_NREG_PBUCKETS];
}

struct um_nobj *
um_nreg_of_pmap(pmap_t pmap)
{
	return *um_nreg_phead(pmap);
}

void
um_nreg_add_locked(struct um_nobj *e, int alias)
{
	struct um_nobj **b = &um_nreg[um_nreg_bucket(e->object)], **p = e->pmap != PMAP_NULL ? um_nreg_phead(e->pmap) : NULL;

	e->pid = proc_selfpid();
	e->tag = ((uint32_t)alias & 0xffu) | (e->pmap != get_task_pmap(current_task()) ? 0x100u : 0u);
	e->next = *b;
	*b = e;
	if (p != NULL) {                /* kind shm keeps its own list of page maps */
		e->pnext = *p;
		*p = e;
	}
	um_nreg_n += e->kind == &um_kind_window;
}

void
um_nreg_unpmap_locked(struct um_nobj *e)
{
	if (e->pmap == PMAP_NULL) {
		return;
	}
	struct um_nobj **pp = um_nreg_phead(e->pmap);
	while (*pp != NULL && *pp != e) {
		pp = &(*pp)->pnext;
	}
	if (*pp == NULL) {
		panic("xnu-um native: record on no page map chain");
	}
	*pp = e->pnext;
	e->pnext = NULL;
	e->pmap = PMAP_NULL;
}

/* off the chain by object; it stays on that of its page map */
static void
um_nreg_unobj_locked(struct um_nobj *e)
{
	struct um_nobj **pp = &um_nreg[um_nreg_bucket(e->object)];

	while (*pp != NULL && *pp != e) {
		pp = &(*pp)->next;
	}
	if (*pp == NULL) {
		panic("xnu-um native: record on no object chain");
	}
	*pp = e->next;
	e->next = NULL;
	um_nreg_n -= e->kind == &um_kind_window;
}

void
um_nreg_del_locked(struct um_nobj *e)
{
	um_nreg_unobj_locked(e);
	um_nreg_unpmap_locked(e);
}

struct um_nobj *
um_nreg_find(const void *object)
{
	um_nreg_take();
	struct um_nobj *e = um_nreg[um_nreg_bucket(object)];
	while (e != NULL && e->object != object) {
		e = e->next;
	}
	um_nreg_drop();
	return e;
}

bool
um_nreg_is_plain(const void *object, const struct um_nkind *kind)
{
	um_nreg_take();
	const struct um_nobj *e = um_nreg[um_nreg_bucket(object)];
	while (e != NULL && e->object != object) {
		e = e->next;
	}
	const bool r = e != NULL && e->kind == kind && e->fvp == NULL;
	um_nreg_drop();
	return r;
}

const struct um_nkind *
um_nreg_kind(const void *object)
{
	um_nreg_take();
	const struct um_nobj *e = um_nreg[um_nreg_bucket(object)];
	while (e != NULL && e->object != object) {
		e = e->next;
	}
	const struct um_nkind *const k = e != NULL ? e->kind : NULL;
	um_nreg_drop();
	return k;
}

static bool
um_native_register(const void *object, uint64_t pa, uint64_t size, pmap_t pmap, int alias)
{
	struct um_nobj *e = kalloc_type(struct um_nobj, Z_WAITOK | Z_ZERO);

	if (e == NULL) {
		return false;
	}
	e->kind = &um_kind_window;
	e->object = object;
	e->pa = pa;
	e->size = size;
	e->pmap = pmap;
	um_nreg_take();
	um_nreg_add_locked(e, alias);
	um_nreg_drop();
	return true;
}

/* machdep.um.native (um_sysctl.c); um_nr_st: um_pmap.c native ranges */
extern uint64_t um_nr_st[12];   /* UMNR_ST */
int um_native_report(char *buf, size_t len, bool addrs);
int
um_native_report(char *buf, size_t len, bool addrs)
{
	char win[48] = "", hw[32] = "";

	if (addrs) {            /* root only: guest-physical addresses */
		(void)scnprintf(win, sizeof(win), " window:%#llx+%#llx", um_nat_base, um_nat_size);
		(void)scnprintf(hw, sizeof(hw), " hw:%#llx", um_nat_hw);
	}
	return scnprintf(buf, len, "%s%s alloc:%llu/%llu free:%llu/%llu fail:%llu mincore:%llu "
	           "bad:%llu grant:%llu capped:%llu mapfail:%llu live:%llu objs:%u fill:%llu fillzero:%llu fillshort:%llu "
	           "term:%llu zero:%llu ranges:%llu clip:%llu psplit:%llu dropped:%llu%s balloon:%llu btarget:%llu bres:%llu "
	           "bgrab:%llu brel:%llu bshort:%llu bgap:%llu bpass:%llu bpeak:%llu bpunch:%llu bfail:%llu demote:%llu "
	           "tgrant:%llu tgrantkb:%llu tcapped:%llu", um_native_why,
	           win, um_native_st[0], um_native_st[1], um_native_st[2], um_native_st[3], um_native_st[4],
	           um_native_st[5], um_native_st[7], um_native_st[9], um_native_st[10], um_native_st[15], um_native_live,
	           um_nreg_n, um_native_st[8], um_native_st[11], um_native_st[12], um_native_st[13], um_native_st[14],
	           um_nr_st[0], um_nr_st[1], um_nr_st[2], um_nr_st[3], hw, um_nb_st[0], um_nb_st[1], um_nb_st[2],
	           um_nb_st[3], um_nb_st[4], um_nb_st[5], um_nb_st[9], um_nb_st[6], um_nb_st[7], um_nb_st[8], um_nb_st[10],
	           um_native_st[6], um_native_tst[0], um_native_tst[1], um_native_tst[2]);
}

/*
 * G1.8 step 4 (machine 12-24): native objects. A plain anonymous private entry that passes the grant policy
 * (G1.9 part 4) gets, at vm_map_enter, a new internal object with the um_native bit, a native range of the same size
 * and one pmap native range: one as_map maps the whole entry, and the host fills pages on first touch.
 *
 * The invariant (G1.8): a page resident in the object is never range-mapped. It holds by construction, so no
 * demotion hooks are needed:
 *  - while a page is not resident in the object, its data is the window page at pa + offset (zero if the host never
 *    had it), and only the grant pmap's ranges can map it;
 *  - every XNU path that wants the page (a fault after a range piece was dropped or write-protected, a CoW copy for a
 *    child or a vm_map_copyin, a wire, a UPL) goes through vm_fault_page, whose hook (um_native_fault_fill) first
 *    clips the page out of the grant pmap's ranges, then copies the window page into a RAM page of the object and
 *    punches the window page (phys_discard), so the data has exactly one home. The object then behaves as stock
 *    anonymous memory for that page (pageout, compressor, CoW, per-page revokes);
 *  - range-based revokes (pmap_remove, pmap_protect) reach the ranges directly (um_pmap.c umnr_*);
 *  - vm_object_collapse never collapses a native object into its shadow parent (its absent pages are not zero), and
 *    vm_object_coalesce never extends one (xnu/patches/um/vm-um-native-anon.patch); vm_object_zero punches;
 *  - vm_object_terminate frees the whole native range (nat_free) after clipping any range left on it.
 * A fork, memory entry or remap therefore needs no demotion for correctness: the sharer's faults pull the pages it
 * touches into RAM. The cost of a pulled page is one host mincore, one copy and one punch. G1 surfaces (coordinator)
 * still demote on share (um_native_demote below, boot-arg um_native_demote=1, the default): the whole range leaves
 * the grant pmap at vm_object_mark_shared / VM_OBJECT_SET_TRUE_SHARE, so a shared object has no window mapping at all;
 * um_native_demote=0 only counts the shares (the per-page pull above then does the work).
 */
extern kern_return_t um_pmap_native_map(pmap_t pmap, uint64_t va, uint64_t size, uint64_t pa, vm_prot_t prot);
extern void um_pmap_native_unmap_pa(pmap_t pmap, uint64_t pa, uint64_t size);
extern uint32_t um_pmap_native_ranges(pmap_t pmap, uint64_t *bytes);

/* grant caps (G1.9 part 4; boot-args so the A/B can sweep them) */
static TUNABLE(uint32_t, um_native_task_mb, "um_native_task_mb", 64);   /* per pmap, mapped native bytes */
static TUNABLE(uint32_t, um_native_max_mb, "um_native_max_mb", 0);      /* live native objects; 0: MEM/4 */
static TUNABLE(uint32_t, um_native_entry_mb, "um_native_entry_mb", 16); /* largest entry made native */
/* G1 surfaces: extra VM tags granted (boot-args um_native_tag0..3 = tag 1..255; none by default, the anon census
   picks them), with their own per-task budget on top of um_native_task_mb (mapped native bytes, so live ones) */
static TUNABLE(uint32_t, um_native_tag0, "um_native_tag0", 0);
static TUNABLE(uint32_t, um_native_tag1, "um_native_tag1", 0);
static TUNABLE(uint32_t, um_native_tag2, "um_native_tag2", 0);
static TUNABLE(uint32_t, um_native_tag3, "um_native_tag3", 0);
static TUNABLE(uint32_t, um_native_tag_mb, "um_native_tag_mb", 64);
static TUNABLE(uint32_t, um_native_untagged_kb, "um_native_untagged_kb", 1024);  /* untagged entries below this */
static TUNABLE(uint32_t, um_native_demote_on, "um_native_demote", 1);
uint64_t um_native_tst[3];      /* [0] tagged grants, [1] their KiB, [2] tagged grants refused by the tagged budget */

/* 0: not granted; 1: base policy; 2: an extra (surface) tag */
static int
um_native_tag_ok(int alias, uint64_t size)
{
	switch (alias) {
	case VM_MEMORY_MALLOC_TINY:
	case VM_MEMORY_MALLOC_SMALL:
	case VM_MEMORY_MALLOC_NANO:
	case VM_MEMORY_STACK:
		return 1;
	case VM_MEMORY_DYLD:
	case VM_MEMORY_DYLD_MALLOC:
		if (um_native_policy & UM_NP_DYLD) {
			return 1;
		}
		break;
	case VM_MEMORY_MALLOC:
	case VM_MEMORY_MALLOC_MEDIUM:
		if (um_native_policy & UM_NP_MALLOC) {
			return 1;
		}
		break;
	case 0:
		return size < ((uint64_t)um_native_untagged_kb << 10);  /* untagged anon below 1 MiB by default */
	default:
		break;
	}
	if (alias == (int)um_native_tag0 || alias == (int)um_native_tag1 || alias == (int)um_native_tag2 ||
	    alias == (int)um_native_tag3) {
		return 2;
	}
	return 0;
}

/*
 * vm_map_enter (patch): a no-cow anonymous range of user_alias about to get the stock no-cow object. True: leave the
 * entry without an object; the hook grants it, or makes the stock no-cow object for it after all. Only for what a
 * grant could take (so a refusal is rare: the caps).
 */
bool um_native_nocow_defer(int alias, uint64_t size, vm_prot_t prot, vm_prot_t maxprot);
bool
um_native_nocow_defer(int alias, uint64_t size, vm_prot_t prot, vm_prot_t maxprot)
{
	const vm_prot_t rw = VM_PROT_READ | VM_PROT_WRITE;

	if (__improbable(um_hosted_on) && um_hosted_zone_ok(alias, size, prot, maxprot)) {
		return true;
	}
	return um_native_on && (um_native_policy & (UM_NP_GRANT | UM_NP_NOCOW)) == (UM_NP_GRANT | UM_NP_NOCOW) &&
	       (prot & VM_PROT_ALL) == rw && (maxprot & rw) == rw && size != 0 && (size & PAGE_MASK) == 0 &&
	       size <= ((uint64_t)um_native_entry_mb << 20) && um_native_tag_ok(alias, size) != 0;
}

/* punch window pages of a live object (they read zero after; the range stays allocated to the object) */
static void
um_native_discard(uint64_t pa, uint64_t size)
{
	int64_t r = um_ops->phys_discard(pa, size);

	if (r != 0) {
		panic("xnu-um native: phys_discard [%#llx, +%#llx) = %lld", pa, size, r);
	}
}

/*
 * vm_map_enter (patch; map locked exclusive): a new anonymous entry [va, va + size) of pmap with no object yet.
 * Returns a native object for it (the caller sets it as the entry's object at offset 0), or VM_OBJECT_NULL: stock.
 */
vm_object_t um_native_grant(pmap_t pmap, vm_map_serial_t serial, uint64_t va, uint64_t size, vm_prot_t prot,
    vm_prot_t maxprot, int alias);
vm_object_t
um_native_grant(pmap_t pmap, vm_map_serial_t serial, uint64_t va, uint64_t size, vm_prot_t prot, vm_prot_t maxprot,
    int alias)
{
	const vm_prot_t rw = VM_PROT_READ | VM_PROT_WRITE;
	uint64_t pa = 0, mapped = 0, gmax, tcap;
	vm_object_t object;
	int how = 0;

	if (um_anon_census && pmap != PMAP_NULL && pmap != kernel_pmap && (prot & VM_PROT_ALL) == rw &&
	    (maxprot & rw) == rw) {
		uint32_t t = (uint32_t)alias & 0xffu;
		uint32_t c = size < (64ull << 10) ? 0 : size < (1ull << 20) ? 1 : size < (4ull << 20) ? 2 :
		    size < (16ull << 20) ? 3 : 4;
		os_atomic_inc(&um_ac_n[t][c], relaxed);
		os_atomic_add(&um_ac_kb[t][c], size >> 10, relaxed);
	}
	if ((object = um_hosted_grant(pmap, serial, va, size, prot, maxprot, alias)) != VM_OBJECT_NULL) {
		return object;
	}
	if (!um_native_on || !um_hosted_p1_ok() || (um_native_policy & UM_NP_GRANT) == 0 || pmap == PMAP_NULL || pmap == kernel_pmap ||
	    size == 0 || (size & PAGE_MASK) != 0 ||
	    (prot & VM_PROT_ALL) != rw || (maxprot & rw) != rw || size > ((uint64_t)um_native_entry_mb << 20) ||
	    (how = um_native_tag_ok(alias, size)) == 0) {
		return VM_OBJECT_NULL;
	}
	gmax = um_native_max_mb != 0 ? (uint64_t)um_native_max_mb << 20 : max_mem / 4;
	tcap = (uint64_t)um_native_task_mb << 20;
	if (how == 2) {
		tcap += (uint64_t)um_native_tag_mb << 20;       /* surface tags: their own budget on top */
	}
	(void)um_pmap_native_ranges(pmap, &mapped);
	if (os_atomic_load(&um_native_live, relaxed) + size > gmax || mapped + size > tcap) {
		os_atomic_inc(&um_native_st[10], relaxed);
		if (how == 2) {
			os_atomic_inc(&um_native_tst[2], relaxed);
		}
		return VM_OBJECT_NULL;
	}
	if (um_native_alloc(size, &pa) != 0) {
		return VM_OBJECT_NULL;
	}
	object = vm_object_allocate(size, serial);
	if (!um_native_register(object, pa, size, pmap, alias)) {
		um_native_free(pa, size);
		vm_object_deallocate(object);
		return VM_OBJECT_NULL;
	}
	os_atomic_add(&um_native_live, size, relaxed);
	vm_object_lock(object);
	object->um_native = TRUE;
	vm_object_unlock(object);
	if (um_pmap_native_map(pmap, va, size, pa, prot) != KERN_SUCCESS) {
		os_atomic_inc(&um_native_st[15], relaxed);
		vm_object_deallocate(object);   /* vm_object_terminate -> um_native_terminate frees the range */
		return VM_OBJECT_NULL;
	}
	os_atomic_inc(&um_native_st[9], relaxed);
	if (how == 2) {
		os_atomic_inc(&um_native_tst[0], relaxed);
		os_atomic_add(&um_native_tst[1], size >> 10, relaxed);
	}
	return object;
}

/*
 * vm_fault_page hook (object locked exclusive, offset page aligned, no page resident at offset): bring the window
 * page into the object as a RAM page. 1: a page was inserted; 0: nothing to bring (not native at offset, or the host
 * never had the page: the stock zero fill, or the compressor for a page pulled and paged out earlier, is right);
 * -1: no free page (the caller returns VM_FAULT_MEMORY_SHORTAGE and the fault retries).
 */
int um_native_fault_fill(vm_object_t object, vm_object_offset_t offset);
int
um_native_fault_fill(vm_object_t object, vm_object_offset_t offset)
{
	if (vm_page_lookup(object, offset) != VM_PAGE_NULL) {
		return 0;
	}
	struct um_nobj *e = um_nreg_find(object);
	return e != NULL && offset < e->size ? e->kind->take(e, object, offset) : 0;
}

/*
 * Take [pa, pa + size) of the window out of pmap (um_nreg_lock held). In-process mode: the host has done it when this returns, for a queued
 * unmap would leave the memory within reach of the guest process. false, in-process mode only: the page map is being destroyed. Its queue is
 * gone and its process can have the memory mapped until um_native_pmap_gone.
 */
static bool
um_nw_unmap(pmap_t pmap, uint64_t pa, uint64_t size)
{
	if (__improbable(um_ip_on != 0)) {
		return um_pmap_shm_unmap(pmap, pa, size);
	}
	um_pmap_native_unmap_pa(pmap, pa, size);
	return true;
}

/* no process can reach its memory any more, and e is on no chain */
static void
um_nw_free(struct um_nobj *e)
{
	um_native_free(e->pa, e->size);
	os_atomic_sub(&um_native_live, e->size, relaxed);
	kfree_type(struct um_nobj, e);
}

static int
um_nw_take(struct um_nobj *e, vm_object_t object, vm_object_offset_t offset)
{
	const uint64_t pa = e->pa;
	uint8_t res = 0;
	vm_page_t m;

	um_nreg_take();            /* keeps the page map from going away */
	if (e->pmap != PMAP_NULL) {
		/* first: no user thread of the grant pmap can touch the window page any more */
		(void)um_nw_unmap(e->pmap, pa + offset, PAGE_SIZE);     /* a dying program's late writes are nobody's data */
	}
	um_nreg_drop();
	if (um_native_resident(pa + offset, PAGE_SIZE, &res) < 0 || (res & 1) == 0) {
		os_atomic_inc(&um_native_st[11], relaxed);
		return 0;
	}
	m = vm_page_grab_options(VM_PAGE_GRAB_OPTIONS_NONE);
	if (m == VM_PAGE_NULL) {
		os_atomic_inc(&um_native_st[12], relaxed);
		return -1;
	}
	memcpy(um_phystokv(ptoa_64(VM_PAGE_GET_PHYS_PAGE(m))), um_phystokv(pa + offset), PAGE_SIZE);
	vm_page_insert(m, object, offset);
	m->vmp_dirty = TRUE;
	vm_page_wakeup_done(object, m);
	vm_page_lockspin_queues();
	vm_page_activate(m);
	vm_page_unlock_queues();
	um_native_discard(pa + offset, PAGE_SIZE);       /* one home for the data: the RAM page */
	os_atomic_inc(&um_native_st[8], relaxed);
	return 1;
}

/* vm_object_terminate hook (object locked exclusive, last reference): free the native range */
void um_native_terminate(vm_object_t object);
void
um_native_terminate(vm_object_t object)
{
	struct um_nobj *e = um_nreg_find(object);

	if (e != NULL) {
		e->kind->drop(e, object);
	}
	object->um_native = FALSE;
}

static void
um_nw_drop(struct um_nobj *e, vm_object_t object)
{
	um_nreg_take();
	um_nreg_unobj_locked(e);
	/* normally no range is left: the entry was removed. Its unmap can still be queued */
	const bool out = e->pmap == PMAP_NULL || um_nw_unmap(e->pmap, e->pa, e->size);
	if (out) {
		um_nreg_unpmap_locked(e);
	} else {
		e->object = NULL;       /* um_native_pmap_gone frees it. No wait here: the object is locked */
	}
	um_nreg_drop();
	object->um_native = FALSE;
	os_atomic_inc(&um_native_st[13], relaxed);
	if (out) {
		um_nw_free(e);
	}
}

/* vm_object_zero hook (MADV_ZERO; object locked exclusive): the window pages of [start, end) read zero after */
void um_native_zero(vm_object_t object, vm_object_offset_t start, vm_object_offset_t end);
void
um_native_zero(vm_object_t object, vm_object_offset_t start, vm_object_offset_t end)
{
	struct um_nobj *e = um_nreg_find(object);

	if (e != NULL && start < e->size) {
		e->kind->discard(e, object, start, end, true);
	}
}

static void
um_nw_discard(struct um_nobj *e, __unused vm_object_t object, vm_object_offset_t start, vm_object_offset_t end, bool zero)
{
	end = round_page_64(MIN(end, e->size));
	start = trunc_page_64(start);
	if (!zero || start >= end) {
		return;                         /* free advice: the window keeps its pages */
	}
	um_native_discard(e->pa + start, end - start);
	os_atomic_inc(&um_native_st[14], relaxed);
}

/*
 * vm_object_mark_shared / VM_OBJECT_SET_TRUE_SHARE hook (patch; object locked exclusive): the object is about to be
 * reachable some other way than its grant entry (a named entry, a share remap or fork share, wiring, a UPL / IOPL).
 * Demote it: take the whole range out of the grant pmap, so no pmap maps a window page any more and every access goes
 * through vm_fault, whose fill copies the window page out (one home for the data). The object stays native for its
 * absent offsets until they are filled or it is terminated; it is never range-mapped again.
 */
void um_native_demote(vm_object_t object);
void
um_native_demote(vm_object_t object)
{
	struct um_nobj *e = um_nreg_find(object);

	if (e != NULL) {
		e->kind->demote(e, object);
	}
}

static void
um_nw_demote(struct um_nobj *e, __unused vm_object_t object)
{
	bool done = false;

	um_nreg_take();
	if (e->pmap != PMAP_NULL) {
		if (um_native_demote_on && um_nw_unmap(e->pmap, e->pa, e->size)) {
			um_nreg_unpmap_locked(e);       /* else the page map goes in a moment, and takes e off itself */
		}
		done = true;            /* um_native_demote=0: counted only, the next share counts again */
	}
	um_nreg_drop();
	if (done) {
		os_atomic_inc(&um_native_st[6], relaxed);
	}
}

static int64_t
um_nw_present(struct um_nobj *e, uint64_t offset, uint64_t size)
{
	const int64_t n = um_native_resident(e->pa + offset, size, NULL);

	return n < 0 ? -1 : n << PAGE_SHIFT;
}

const struct um_nkind um_kind_window = {
	.name = "window", .take = um_nw_take, .discard = um_nw_discard, .demote = um_nw_demote, .drop = um_nw_drop, .present = um_nw_present,
};

/* pmap_destroy (um_pmap.c) of a pmap that had native ranges, its host address space is gone: forget it before it is freed */
void um_native_pmap_gone(pmap_t pmap);
void
um_native_pmap_gone(pmap_t pmap)
{
	struct um_nobj *done = NULL;

	um_nreg_take();
	for (struct um_nobj *e = um_nreg_of_pmap(pmap), *n; e != NULL; e = n) {
		n = e->pnext;
		if (e->pmap == pmap) {
			if (e->kind->pmap_gone != NULL) {
				e->kind->pmap_gone(e);
			}
			um_nreg_unpmap_locked(e);
			if (e->kind == &um_kind_window && e->object == NULL) {  /* um_nw_drop left it */
				e->pnext = done;
				done = e;
			}
		}
	}
	struct um_nobj *owed = um_hosted_pmap_owed(pmap);
	um_nreg_drop();
	for (struct um_nobj *n; done != NULL; done = n) {
		n = done->pnext;
		um_nw_free(done);
	}
	um_hosted_owed_free(owed);
}

/*
 * The zero-sum balloon. A resident native page lives in the host memfd,
 * outside vm_pages[], so XNU does not see it as used. Each one is paid for by one guest RAM page that XNU cannot
 * use. The balloon thread does three things on every pass:
 *   - samples the native resident count with nat_mincore over the window, up to the high-water mark of nat_alloc;
 *   - sets target = max(0, resident - um_native_slack_mb);
 *   - grabs free pages up to the target (gobbled: counted as wired, kept on a private list) and punches their host
 *     copies (phys_discard, skipped for pages free-page reporting already discarded), or gives pages back above
 *     target + UM_NB_HYST.
 * Container memory then stays at about MEM plus the fixed overhead, whatever native holds, and XNU applies its
 * normal pressure (pageout, compressor, memorystatus) to its own pages. The thread grabs only while
 * vm_page_free_count stays above vm_page_free_min. Below that the pageout daemon is already running (vm_page_grab
 * woke it), and the pass counts the shortfall instead (bshort, bgap: the reclaimer of G1.9 part 2 works on it).
 * Boot-args: um_native_balloon=0 turns it off; um_native_slack_mb [8]; um_native_balloon_ms, the idle pass period
 * [1000] (a pass that hits UM_NB_STEP runs again after 20 ms).
 */
static TUNABLE(uint32_t, um_native_balloon, "um_native_balloon", 1);
static TUNABLE(uint32_t, um_native_slack_mb, "um_native_slack_mb", 8);
static TUNABLE(uint32_t, um_native_balloon_ms, "um_native_balloon_ms", 1000);
#define UM_NB_STEP      8192u   /* pages grabbed or given back per pass at most (32 MiB) */
#define UM_NB_HYST      256u    /* give back only when over the target by more than this (1 MiB) */
#define UM_NB_BATCH     64u     /* pages per page-queue lock hold */

static uint8_t   um_nb_vec[16384];      /* nat_mincore vector, 64 MiB of window per host call (balloon thread only) */
static vm_page_t um_nb_list;            /* held pages, linked through vmp_snext (balloon thread only) */

/* native resident pages in [um_nat_base, + high-water), or -1 */
static int64_t
um_nb_resident(void)
{
	uint64_t hw = os_atomic_load(&um_nat_hw, relaxed);
	int64_t n = 0;

	for (uint64_t o = 0; o < hw;) {
		uint64_t c = MIN(hw - o, (uint64_t)sizeof(um_nb_vec) << PAGE_SHIFT);
		if (um_nat_mincore_op(um_nat_base + o, c, um_nb_vec) != 0) {
			return -1;
		}
		for (uint64_t i = 0; i < (c >> PAGE_SHIFT); i++) {
			n += um_nb_vec[i] & 1;
		}
		o += c;
	}
	os_atomic_inc(&um_native_st[5], relaxed);
	return n;
}

/* grab up to want free pages into the balloon; returns how many */
static uint32_t
um_nb_grow(uint32_t want)
{
	vm_page_t got[UM_NB_BATCH];
	uint32_t done = 0;

	while (done < want) {
		uint32_t n = 0, b = MIN(want - done, UM_NB_BATCH);

		while (n < b && vm_page_free_count > vm_page_free_min) {
			vm_page_t m = vm_page_grab_options(VM_PAGE_GRAB_NOPAGEWAIT);
			if (m == VM_PAGE_NULL) {
				break;
			}
			got[n++] = m;
		}
		if (n == 0) {
			break;
		}
		vm_page_lockspin_queues();
		for (uint32_t i = 0; i < n; i++) {
			/* the cpm convention: gobbled pages count as wired until vm_page_free_prepare_queues */
			got[i]->vmp_gobbled = TRUE;
			vm_page_gobble_count++;
			vm_page_wire_count++;
		}
		vm_page_unlock_queues();
		for (uint32_t i = 0; i < n; i++) {
			ppnum_t pn = VM_PAGE_GET_PHYS_PAGE(got[i]);
			if (!um_pmap_discarded(pn)) {
				um_native_discard(ptoa_64(pn), PAGE_SIZE);
				um_nb_st[8]++;
			}
			got[i]->vmp_snext = um_nb_list;
			um_nb_list = got[i];
		}
		done += n;
		if (n < b) {
			break;
		}
	}
	return done;
}

/* give up to n balloon pages back to the free queues; returns how many */
static uint32_t
um_nb_shrink(uint32_t n)
{
	uint32_t done = 0;

	while (done < n && um_nb_list != VM_PAGE_NULL) {
		vm_page_t m = um_nb_list;
		um_nb_list = m->vmp_snext;
		m->vmp_snext = VM_PAGE_NULL;
		vm_page_free_unlocked(m);       /* ungobbles; the host makes a zero page at the next touch */
		done++;
	}
	return done;
}

/*
 * The balloon of host-owned memory (um_hosted.c, um_hosted_exact=1), as a thread of its own that runs instead of um_nb_thread when
 * host-owned memory with this balloon was asked for at boot. What is open is what the host can come to hold without anybody asking:
 * the balloon holds at least that much, beside what the window needs. What a waiting program needs (um_ho_wait) is that XNU cannot use
 * the pages any more: that is so once they are grabbed. The punch only makes the host's copy go. It costs about ten times the grab, one
 * host call each, and most pages come back within a second when programs start and end. So pages are grabbed, counted
 * (um_hosted_nb_cover) and the waiters woken first. They are punched afterwards, sorted and in runs, when nobody has asked for 100 ms or
 * when more than UM_NB_RAW of them wait; and they are the first to be given back. Until then the host holds up to UM_NB_RAW pages more
 * than counted. um_native_balloon_late=0: punch before counting.
 */
#define UM_NB_PAGES(kb) ((uint32_t)((kb) * 1024u / PAGE_SIZE))
#define UM_NB_SLICE     UM_NB_PAGES(2048)       /* grabbed before the waiters are told, and sorted for one round of punches: 2 MiB */
#define UM_NB_RAW       UM_NB_PAGES(32768)      /* may wait for their punch: 32 MiB */
static TUNABLE(uint32_t, um_native_balloon_late, "um_native_balloon_late", 0);
static vm_page_t um_nb_raw;             /* held pages whose host copy is still there, the same way; um_nb_st[12] counts them */
static vm_page_t um_nb_sort[UM_NB_SLICE];
static uint32_t  um_nb_again;           /* somebody asked since the thread last began a pass */
/*
 * What vm_page_wire_count has of the balloon: up in the same hold of the page queue lock, down before the page is freed. The two are read one after the
 * other, so the result can be off by what the balloon did in between: it shifts a soft limit and nothing else. The pages stand for memory of programs that
 * stock could page out; mlock's limit for all programs (vm_map_preflight_global_wire_space, the only caller) must not count them as wired. Nobody can page
 * them out here, though. So over the stock limit there must be memory left that can be had, the compressor's pages not counted: the request and 1/16 of
 * memory. Else the answer stays the stock refusal (um_nb_wire[2]), not a kill.
 */
static uint32_t um_nb_wired;
uint64_t um_nb_reserve;
uint64_t um_nb_wire[3];                 /* [0] looks, [1] of these over the limit only because of the balloon, [2] refused for want of memory */
unsigned int um_nb_wire_count(uint64_t size);
unsigned int
um_nb_wire_count(uint64_t size)
{
	const unsigned int all = vm_page_wire_count, b = os_atomic_load(&um_nb_wired, relaxed);
	const uint64_t rsv = os_atomic_load(&um_nb_reserve, relaxed);   /* goes back when XNU is short: memory that can be had */

	if (!um_hosted_on || b == 0 || b > all) {
		return all;
	}
	os_atomic_inc(&um_nb_wire[0], relaxed);
	if (size + ptoa_64(all) > vm_global_user_wire_limit) {
		if (size + ptoa_64(all) > max_mem - max_mem / 16 + rsv || ptoa_64(AVAILABLE_NON_COMPRESSED_MEMORY) + rsv < size + max_mem / 16) {
			os_atomic_inc(&um_nb_wire[2], relaxed);
			return all;
		}
		os_atomic_inc(&um_nb_wire[1], relaxed);
	}
	return all - b;
}

/* punch the host copies of up to UM_NB_SLICE pages that wait for it (balloon thread, no locks) */
static void
um_nb_punch(void)
{
	const uint64_t t0 = mach_absolute_time();
	uint64_t ns = 0;
	uint32_t n = 0, k = 0;

	while (n < UM_NB_SLICE && um_nb_raw != VM_PAGE_NULL) {
		um_nb_sort[n] = um_nb_raw;
		um_nb_raw = um_nb_raw->vmp_snext;
		n++;
	}
	um_nb_st[12] -= n;
	for (uint32_t gap = n / 2; gap != 0; gap /= 2) {
		for (uint32_t i = gap; i < n; i++) {
			const vm_page_t m = um_nb_sort[i];
			uint32_t j = i;
			for (; j >= gap && VM_PAGE_GET_PHYS_PAGE(um_nb_sort[j - gap]) > VM_PAGE_GET_PHYS_PAGE(m); j -= gap) {
				um_nb_sort[j] = um_nb_sort[j - gap];
			}
			um_nb_sort[j] = m;
		}
	}
	for (uint32_t i = 0; i < n; i = k) {
		const ppnum_t pn = VM_PAGE_GET_PHYS_PAGE(um_nb_sort[i]);
		const bool gone = um_pmap_discarded(pn);
		for (k = i + 1; k < n && VM_PAGE_GET_PHYS_PAGE(um_nb_sort[k]) == pn + (k - i) && um_pmap_discarded(pn + (k - i)) == gone; k++) {
		}
		if (!gone) {
			um_native_discard(ptoa_64(pn), ptoa_64((uint64_t)(k - i)));
			um_nb_st[8] += k - i;
			um_nb_st[11]++;
		} else {
			um_nb_st[18] += k - i;
		}
	}
	for (uint32_t i = 0; i < n; i++) {
		um_nb_sort[i]->vmp_snext = um_nb_list;
		um_nb_list = um_nb_sort[i];
	}
	absolutetime_to_nanoseconds(mach_absolute_time() - t0, &ns);
	um_nb_st[14] += ns;
}

/* um_nb_grow for host-owned memory; returns how many. Their host copies go later (um_nb_punch) */
static uint32_t
um_nbh_grow(uint32_t want)
{
	vm_page_t got[UM_NB_BATCH];
	uint32_t done = 0;

	while (done < want) {
		uint32_t n = 0, b = MIN(want - done, UM_NB_BATCH);

		while (n < b && vm_page_free_count > vm_page_free_min) {
			vm_page_t m = vm_page_grab_options(VM_PAGE_GRAB_NOPAGEWAIT);
			if (m == VM_PAGE_NULL) {
				break;
			}
			got[n++] = m;
		}
		if (n == 0) {
			break;
		}
		vm_page_lockspin_queues();
		for (uint32_t i = 0; i < n; i++) {
			/* the cpm convention: gobbled pages count as wired until vm_page_free_prepare_queues */
			got[i]->vmp_gobbled = TRUE;
			vm_page_gobble_count++;
			vm_page_wire_count++;
		}
		os_atomic_add(&um_nb_wired, n, relaxed);
		vm_page_unlock_queues();
		for (uint32_t i = 0; i < n; i++) {
			got[i]->vmp_snext = um_nb_raw;
			um_nb_raw = got[i];
		}
		um_nb_st[12] += n;
		um_nb_st[17] = MAX(um_nb_st[17], um_nb_st[12]);
		done += n;
		if (n < b) {
			break;
		}
	}
	return done;
}

/* um_nb_shrink for host-owned memory: unpunched pages go first; returns how many */
static uint32_t
um_nbh_shrink(uint32_t n)
{
	uint32_t done = 0;

	while (done < n && (um_nb_raw != VM_PAGE_NULL || um_nb_list != VM_PAGE_NULL)) {
		vm_page_t m = um_nb_raw;
		if (m != VM_PAGE_NULL) {
			um_nb_raw = m->vmp_snext;
			um_nb_st[12]--;
			um_nb_st[13]++;
		} else {
			m = um_nb_list;
			um_nb_list = m->vmp_snext;
		}
		m->vmp_snext = VM_PAGE_NULL;
		os_atomic_dec(&um_nb_wired, relaxed);
		vm_page_free_unlocked(m);       /* ungobbles; the host makes a zero page at the next touch */
		done++;
	}
	return done;
}

void
um_nb_wake(void)
{
	os_atomic_store(&um_nb_again, 1, seq_cst);      /* what it is to see (um_ho_want) is written before this, under um_nreg_lock */
	thread_wakeup((event_t)&um_nb_list);
}

/*
 * The reserve (um_hosted_reserve_mb, 0: none). When a program ends, the balloon would give back what the next one needs again a moment later, as other
 * pages whose host copies must go first. So it gives back later: it keeps what it holds up to the highest target of the last 2 s, at most
 * um_hosted_reserve_mb above the target of now. Without a new peak that halves each second. It never grabs for it. The kept pages count as cover, have no
 * host copy, and are XNU's again as soon as XNU is short: pressure level not normal; available pages not clearly above the level where it would leave
 * normal (stock's own test for going back to normal, 1.2 x); or free pages below XNU's target (so also when a pass of ours got too few). Then all goes in
 * one pass and no reserve is made for UM_NB_HOLD. All of this is the balloon thread's own; only um_nb_reserve is read by others.
 */
static TUNABLE(uint32_t, um_hosted_reserve_mb, "um_hosted_reserve_mb", 0);
#define UM_NB_SEEN      20u                     /* the last 2 s of targets, 100 ms each */
#define UM_NB_HOLD      (5 * NSEC_PER_SEC)
enum { UM_NB_OK, UM_NB_LEVEL, UM_NB_AVAIL, UM_NB_FREE, UM_NB_WHY };
extern vm_pressure_level_t memorystatus_vm_pressure_level;
extern boolean_t VM_PRESSURE_WARNING_TO_NORMAL(void);
static struct { uint64_t slot, lo, hi; } um_nb_seen[UM_NB_SEEN];
static uint64_t um_nb_last;                     /* target of the pass before */
static const uint32_t um_nb_try_mb[4] = { 64, 128, 256, 512 };
/* pages. Always counted: [0] rises of the target, [1] of these up to a peak of the 2 s before, [2..5] what a reserve of um_nb_try_mb would have kept of [1],
   [6] deepest dip that was filled again within 2 s */
static uint64_t um_nb_dip[7];
/* [0] pages taken again out of the reserve, [1] given back while XNU was short, [2] most kept, [3] longest time with one, [4] longest pass that gave all back
   (ns), [5] passes that would have kept pages but for the hold; um_nb_why: how often it was given up, by reason */
static uint64_t um_nb_rs[6], um_nb_why[UM_NB_WHY];

static uint32_t
um_nb_xnu_short(void)
{
	if (memorystatus_vm_pressure_level != kVMPressureNormal) {
		return UM_NB_LEVEL;
	}
	if (!VM_PRESSURE_WARNING_TO_NORMAL()) {
		return UM_NB_AVAIL;
	}
	return vm_page_free_count < vm_page_free_target ? UM_NB_FREE : UM_NB_OK;
}

/* one pass's target goes into the last 2 s; returns the highest one of them */
static uint64_t
um_nb_peak(uint64_t now, uint64_t target)
{
	const uint64_t slot = now / (100 * NSEC_PER_MSEC) + UM_NB_SEEN;         /* an empty entry (0) is never one of the last */
	uint64_t peak = 0, low = um_nb_last, run = um_nb_last;

	for (uint32_t i = 0; i < UM_NB_SEEN; i++) {                             /* newest first */
		const uint32_t k = (uint32_t)((slot - i) % UM_NB_SEEN);
		if (um_nb_seen[k].slot != slot - i) {
			continue;
		}
		if (um_nb_seen[k].hi > peak) {
			peak = um_nb_seen[k].hi;
			low = run;                                              /* the lowest since that peak */
		}
		run = MIN(run, um_nb_seen[k].lo);
	}
	if (target > um_nb_last) {
		const uint64_t top = MIN(target, peak);
		um_nb_dip[0] += target - um_nb_last;
		if (top > um_nb_last) {
			um_nb_dip[1] += top - um_nb_last;
			um_nb_dip[6] = MAX(um_nb_dip[6], top - low);
			for (uint32_t i = 0; i < 4; i++) {
				const uint64_t kept = MIN(top, low + atop_64((uint64_t)um_nb_try_mb[i] << 20));
				um_nb_dip[2 + i] += kept > um_nb_last ? kept - um_nb_last : 0;
			}
		}
	}
	const uint32_t k = (uint32_t)(slot % UM_NB_SEEN);
	if (um_nb_seen[k].slot != slot) {
		um_nb_seen[k].slot = slot;
		um_nb_seen[k].lo = um_nb_seen[k].hi = target;
	}
	um_nb_seen[k].lo = MIN(um_nb_seen[k].lo, target);
	um_nb_seen[k].hi = MAX(um_nb_seen[k].hi, target);
	return MAX(peak, target);
}

/* how many of the held pages stay above the target; *all: XNU is short, what is above the target goes in this pass */
static uint64_t
um_nb_keep(uint64_t held, uint64_t target, bool *all)
{
	static uint64_t keep, t_half, t_from, t_hold;
	uint64_t now;

	*all = false;
	absolutetime_to_nanoseconds(mach_absolute_time(), &now);
	const uint64_t peak = um_nb_peak(now, target), most = atop_64((uint64_t)um_hosted_reserve_mb << 20);
	const uint64_t rise = target > um_nb_last ? target - um_nb_last : 0, had = keep;
	um_nb_last = target;
	if (most == 0 || !um_hosted_on || um_hosted_exact == 0) {
		return 0;
	}
	um_nb_rs[0] += MIN(rise, had);
	if (now - t_half >= NSEC_PER_SEC) {
		keep /= 2;
		t_half = now;
	}
	keep = MIN(MIN(MAX(keep, peak - target), most), held > target ? held - target : 0);
	if (keep < UM_NB_HYST) {
		keep = 0;
	}
	if (keep != 0 || had != 0 || held < target) {
		const uint32_t why = um_nb_xnu_short();
		if (why != UM_NB_OK) {
			um_nb_why[why] += had != 0 && held > target;
			t_hold = now + UM_NB_HOLD;
		}
	}
	if (now < t_hold) {
		um_nb_rs[5] += keep != 0;
		keep = 0;
		*all = true;
	}
	if (keep != 0 && had == 0) {
		t_from = now;
	} else if (keep == 0 && had != 0) {
		um_nb_rs[3] = MAX(um_nb_rs[3], now - t_from);
	}
	um_nb_rs[2] = MAX(um_nb_rs[2], keep);
	os_atomic_store(&um_nb_reserve, ptoa_64(keep), relaxed);
	return keep;
}

#if XNU_UM_TESTS
/* machdep.um.hosted_reserve (um_sysctl.c) */
int um_nb_reserve_report(char *buf, size_t len);
int
um_nb_reserve_report(char *buf, size_t len)
{
	return scnprintf(buf, len, "max_mb:%u now_kb:%llu most_kb:%llu again:%llu short_back:%llu longest_ms:%llu back_us:%llu held_off:%llu "
	           "short level:%llu avail:%llu free:%llu rise:%llu dip:%llu dip64/128/256/512:%llu/%llu/%llu/%llu deepest_kb:%llu",
	           um_hosted_reserve_mb, os_atomic_load(&um_nb_reserve, relaxed) >> 10, ptoa_64(um_nb_rs[2]) >> 10, um_nb_rs[0], um_nb_rs[1],
	           um_nb_rs[3] / NSEC_PER_MSEC, um_nb_rs[4] / NSEC_PER_USEC, um_nb_rs[5], um_nb_why[UM_NB_LEVEL], um_nb_why[UM_NB_AVAIL],
	           um_nb_why[UM_NB_FREE], um_nb_dip[0], um_nb_dip[1], um_nb_dip[2], um_nb_dip[3], um_nb_dip[4], um_nb_dip[5],
	           ptoa_64(um_nb_dip[6]) >> 10);
}
#endif /* XNU_UM_TESTS */

static void
__attribute__((noreturn)) um_nbh_thread(void *arg __unused, wait_result_t wr __unused)
{
	const uint64_t slack = atop_64((uint64_t)um_native_slack_mb << 20);
	/* with a reserve no page keeps a host copy: what is kept must cost the host nothing */
	const uint32_t raw = um_native_balloon_late && um_hosted_reserve_mb == 0 ? UM_NB_RAW : 0;
	bool quiet = false;

	for (;;) {
		(void)os_atomic_xchg(&um_nb_again, 0, seq_cst);         /* before anything is read: a wake after this makes one more pass */
		uint64_t held = um_nb_st[0], target, ms = um_native_balloon_ms;
		int64_t res = um_nb_resident();

		if (res < 0) {
			um_nb_st[10]++;
		} else {
			/* the window as before, and what the processes hold themselves or could come to hold (um_hosted.c) */
			const uint64_t win = (uint64_t)res > slack ? (uint64_t)res - slack : 0;
			target = win + um_hosted_nb_want();
			(void)um_hosted_nb_cover(held > win ? held - win : 0);  /* each pass: the window can have grown into it */
			bool all;
			const uint64_t goal = target + um_nb_keep(held, target, &all);  /* only what is given back looks at it */
			if (held < target) {
				uint32_t want = (uint32_t)MIN(target - held, (uint64_t)UM_NB_STEP), got = 0, one, ask;
				do {
					const uint64_t g0 = mach_absolute_time();
					uint64_t ns = 0;
					ask = MIN(want - got, UM_NB_SLICE);
					one = um_nbh_grow(ask);
					absolutetime_to_nanoseconds(mach_absolute_time() - g0, &ns);
					um_nb_st[16] += ns;
					while (um_nb_st[12] > raw) {
						um_nb_punch();
					}
					got += one;
					held += one;
					(void)um_hosted_nb_cover(held > win ? held - win : 0);  /* the waiters go on */
				} while (one == ask && got < want);
				um_nb_st[3] += got;
				if (got < want) {
					um_nb_st[5]++;
					um_hosted_nb_short(target - held);
					ms = 20;
				} else if (held < target) {
					ms = 20;
				}
			} else if (held > goal + UM_NB_HYST) {
				const uint64_t b0 = mach_absolute_time();
				uint64_t ns = 0;
				uint32_t want = (uint32_t)MIN(held - goal, all ? (uint64_t)UINT32_MAX : (uint64_t)UM_NB_STEP);
				const uint64_t less = held - want;
				const uint32_t r = um_hosted_nb_cover(less > win ? less - win : 0) ? um_nbh_shrink(want) : 0;
				held -= r;
				um_nb_st[4] += r;
				if (all) {
					absolutetime_to_nanoseconds(mach_absolute_time() - b0, &ns);
					um_nb_rs[1] += r;
					um_nb_rs[4] = MAX(um_nb_rs[4], ns);
				}
				if (held > goal + UM_NB_HYST) {
					ms = 20;
				}
			}
			if (goal != target) {
				ms = MIN(ms, 100);      /* XNU can become short at any time */
			}
			um_nb_st[1] = target;
			um_nb_st[2] = (uint64_t)res;
			um_nb_st[9] = held < target ? target - held : 0;
			um_nb_st[0] = held;
			um_nb_st[7] = MAX(um_nb_st[7], held);
			um_nb_st[6]++;
		}
		while (quiet && um_nb_st[12] != 0 && os_atomic_load(&um_nb_again, relaxed) == 0) {
			um_nb_punch();
		}
		if (um_nb_st[12] != 0) {
			ms = MIN(ms, 100);
		}
		assert_wait_timeout((event_t)&um_nb_list, THREAD_UNINT, (uint32_t)MAX(ms, 1), NSEC_PER_MSEC);
		if (os_atomic_load(&um_nb_again, seq_cst) != 0) {       /* asked while the pass ran, when nobody waited here to be woken */
			clear_wait(current_thread(), THREAD_AWAKENED);
			um_nb_st[15]++;
		}
		quiet = thread_block(THREAD_CONTINUE_NULL) == THREAD_TIMED_OUT && ms > 20;
	}
}

static void
um_nb_thread(void *arg __unused, wait_result_t wr __unused)
{
	const uint64_t slack = atop_64((uint64_t)um_native_slack_mb << 20);

	for (;;) {
		uint64_t held = um_nb_st[0], target, ms = um_native_balloon_ms;
		int64_t res = um_nb_resident();

		if (res < 0) {
			um_nb_st[10]++;
		} else {
			target = (uint64_t)res > slack ? (uint64_t)res - slack : 0;
			if (held < target) {
				uint32_t want = (uint32_t)MIN(target - held, (uint64_t)UM_NB_STEP), got = um_nb_grow(want);
				held += got;
				um_nb_st[3] += got;
				if (got < want) {
					um_nb_st[5]++;
				} else if (held < target) {
					ms = 20;
				}
			} else if (held > target + UM_NB_HYST) {
				uint32_t want = (uint32_t)MIN(held - target, (uint64_t)UM_NB_STEP), r = um_nb_shrink(want);
				held -= r;
				um_nb_st[4] += r;
				if (held > target + UM_NB_HYST) {
					ms = 20;
				}
			}
			um_nb_st[1] = target;
			um_nb_st[2] = (uint64_t)res;
			um_nb_st[9] = held < target ? target - held : 0;
			um_nb_st[0] = held;
			um_nb_st[7] = MAX(um_nb_st[7], held);
			um_nb_st[6]++;
		}
		assert_wait_timeout((event_t)&um_nb_list, THREAD_UNINT, (uint32_t)MAX(ms, 1), NSEC_PER_MSEC);
		thread_block(THREAD_CONTINUE_NULL);
	}
}

static void
um_nb_start(void)
{
	static bool started;
	thread_t th;

	if (os_atomic_xchg(&started, true, relaxed)) {
		return;                 /* um_native_start for host-owned memory, then um_native_use for um_shm.c */
	}
	if (!um_native_balloon) {
		printf("xnu-um native: balloon off (um_native_balloon=0)\n");
		return;
	}
	const thread_continue_t body = um_hosted_arg && um_hosted_exact != 0 ? (thread_continue_t)um_nbh_thread : um_nb_thread;
	if (kernel_thread_start_priority(body, NULL, MINPRI_KERNEL, &th) == KERN_SUCCESS) {
		thread_set_thread_name(th, "um_native_balloon");
		thread_deallocate(th);
		printf("xnu-um native: balloon on, slack %u MiB, every %u ms\n", um_native_slack_mb, um_native_balloon_ms);
	}
}

/* um_shm.c, once, at its start: may it use the window? The balloon counts all of it, whoever has the ranges */
bool um_native_use(void);
bool
um_native_use(void)
{
	if (um_nat_ops && !um_native_on) {
		um_nb_start();
	}
	return um_nat_ops;
}

/* machdep.um.anoncensus (um_sysctl.c) */
int um_anon_census_report(char *buf, size_t len);
int
um_anon_census_report(char *buf, size_t len)
{
	int n = scnprintf(buf, len, "%s", um_anon_census ? "on" : "off (um_anon_census=0)");

	for (uint32_t t = 0; t < 256; t++) {
		for (uint32_t c = 0; c < UM_AC_CLASSES && n < (int)len - 48; c++) {
			if (um_ac_n[t][c] != 0) {
				n += scnprintf(buf + n, len - (size_t)n, " %u/%u:%llu:%llu", t, c, um_ac_n[t][c], um_ac_kb[t][c]);
			}
		}
	}
	return n;
}
