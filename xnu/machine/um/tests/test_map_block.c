/*
 * Host unit test: pmap_map_block over a range (x86_64/um_pmap.c), old against new.
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 *
 * The functions are the kernel's own text (cut_src.py), on the real page table and pv lists (um_pmap_core.c). Two
 * worlds get the same calls: in one a block goes in page by page, in the other through pmap_map_block. After each
 * call both must have the same page table entries, counts, pv lists, page bits and host pages. The calls: blocks with
 * unaligned start and end, over what is there already, with other rights and cache attributes, across the end of a
 * window and over pieces of different host files; removes and protects of a part. For the kernel without and with lazy
 * chunks, and for a program. At the end 891 MiB with real host mappings, with the time of both.
 *
 * CUT: um_pa_is_ram um_pa_mirror_win um_pa_range_one_win um_pa_is_mirrorable um_pcimem_clip
 * CUT: um_pa_user_mirrorable um_pcimem_user_hw um_vmprot_to_ump um_user_host_update_locked um_klazy_map
 * CUT: um_klazy_va_ok um_klazy_pa_ok um_klazy_marker struct um_klz_run um_klazy_install_flush
 * CUT: um_klazy_enter_locked um_klazy_relazy_locked um_klazy_hole_if_empty_locked um_desired_hw
 * CUT: struct um_kunmap_run um_krun_flush um_krun_add um_drop_mapping_locked struct um_remove_ctx um_remove_cb
 * CUT: um_enter_locked um_enter_user_sh um_enter_cache um_enter_prot pmap_enter_options pmap_enter
 * CUT: #UM_BLOCK_PIECE um_block_pages um_enter_block pmap_map_block struct um_protect_ctx um_kprot_flush
 * CUT: um_protect_cb
 */
#define _GNU_SOURCE
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>
#include "um_pmap_core.h"
#include "um_pmap_x86.h"

static int fails;
#define CHECK(c) do { \
	if (!(c) && fails++ < 20) { \
		printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c); \
	} \
} while (0)

/* ---- what the cut text needs ---- */
#define PAGE_SHIFT 12
#define PAGE_SIZE 4096ull
#define PAGE_MASK 4095ull
#define I386_LPGBYTES (2ull << 20)
#define I386_LPGMASK (I386_LPGBYTES - 1)
#define atop_64(a) ((a) >> PAGE_SHIFT)
#define ptoa_64(a) ((uint64_t)(a) << PAGE_SHIFT)
#define MIN(a, b) ((a) < (b) ? (a) : (b))
#define __improbable(x) (x)
#define __probable(x) (x)
#define __unused __attribute__((unused))
#define TRUE 1
#define PMAP_NULL NULL
#define assert(c) CHECK(c)
#define backtrace(bt, n, a, b) ((void)(bt), 0u)
#define os_atomic_inc(p, o) ((void)++*(p))
#define KERN_SUCCESS 0
#define KERN_INVALID_ARGUMENT 4
#define KERN_RESOURCE_SHORTAGE 6
#define VM_PROT_NONE 0
#define VM_PROT_READ 1
#define VM_PROT_WRITE 2
#define VM_PROT_EXECUTE 4
#define VM_WIMG_MASK 0xffu
#define VM_WIMG_WTHRU 0x0bu
#define VM_WIMG_WCOMB 0x06u
#define VM_WIMG_IO 0x07u
#define VM_MEM_SUPERPAGE 0x100
#define PMAP_OPTIONS_NOWAIT 0x1u
#define PMAP_OPTIONS_NOENTER 0x2u
#define PMAP_OPTIONS_INTERNAL 0x4u
#define PMAP_OPTIONS_REUSABLE 0x8u
#define PMAP_OPTIONS_ALT_ACCT 0x10u
#define PMAP_EXPAND_OPTIONS_NONE 0u
#define PMAP_MAPPING_TYPE_INFER 0
#define vm_page_guard_addr 0xfffffffeu
#define vm_page_fictitious_addr 0xffffffffu
#define UM_GPU_HOST_MAX (64ull << 20)
#define UM_A64RUN_BASE (~0ull)
#define current_map() NULL
#define vm_map_pmap(m) NULL
#define um_a64_map_marked(m) false
#define um_hf_bad(w, va, pa) abort()
/* the heap file: HEAPP pages at the end of the kernel's addresses, each with its own place in a window */
#define HEAPP 64u
#define HEAPPA 0xa00000000ull
#define um_hf_size (HEAPP * PAGE_SIZE)
#define um_hf_at(va) ((va) - (KVA + ptoa_64(SPAN)) < um_hf_size ? 1u : 0u)
#define um_hf_va(va) (um_hf_at(va) != 0)
#define um_hf_va_pa(at, va) ((void)(at), (va) - (KVA + ptoa_64(SPAN)) + HEAPPA)
#define um_hf_is_pa(pa) ((pa) - HEAPPA < um_hf_size)
#define um_hf_cf_pa(pa) ((void)(pa), false)
#define um_khist_on false
#define um_khist_rec(k, va, o, n) ((void)0)
#define um_lkw_set(w, v) ((void)0)
#define um_lkw_clr() ((void)0)
#define um_phystokv(pa) ((uintptr_t)(pa))

/* the kernel's formats take its own uint64_t, so they are not checked here */
static void
panic(const char *f, ...)
{
	printf("FAIL panic: %s\n", f);
	abort();
}

static void
kprintf(const char *f, ...)
{
	(void)f;
}
typedef int kern_return_t, vm_prot_t, boolean_t, pmap_mapping_type_t;
typedef uint64_t addr64_t, vm_map_offset_t;
typedef uint32_t ppnum_t;
enum { UM_KLZ_CHUNKS, UM_KLZ_INSTALL, UM_KLZ_ZAP, UM_KLZ_RELAZY, UM_KLZ_FOREIGN, UM_KLZ_REFAULT, UM_KLZ_FAIL,
       UM_KLZ_REPROT, UM_KLZ_HOLES };

/* guest-physical memory: RAM, then right behind it a window of file pieces, and the memory BAR far up */
#define RAMP    6000u
#define FILEP   2000u
#define PHYS    0x100000000ull
#define FILEPA  (PHYS + RAMP * PAGE_SIZE)
#define BARPA   0x800000000ull
#define BARSZ   (1ull << 30)
#define PIECEP  37u                     /* pages of one piece of the file window */
#define REGPA   0x900000000ull          /* register BAR: not mirrorable */
static const struct {
	uint64_t phys_base, phys_size;
} um_bi = { PHYS, RAMP * PAGE_SIZE };
static const uint64_t um_dax_base = FILEPA, um_dax_size = FILEP * PAGE_SIZE, um_slide_base = 1, um_slide_size = 0;
static const uint64_t um_nat_base = 1, um_nat_size = 0, um_gpumem_base = 1, um_gpumem_size = 0;
static const uint64_t um_pcimem_base = BARPA, um_pcimem_size = BARSZ;
static const bool um_pcimem_ip = false, pmap_initialized = true, um_pmlock_split = true;
static bool um_vm_ready = true;
static uint32_t um_klazy_log;
static uint64_t um_klazy_size, um_klz_st[9], um_a64sr_rw, um_add_st[4];
static const uint32_t um_a64sr_on, um_a64exec_on, um_as_add;
static const bool um_os27;
static uint32_t um_tfree_n, um_pvfree_n;

#define SPAN 9000u                      /* pages of addresses */
#define KVA  0x10000000000ull
#define UVA  0x200000000ull
static uint64_t um_kheap_base = KVA, um_kheap_size = SPAN * PAGE_SIZE, um_kbasement_base = 1, um_kbasement_size;

struct um_pmap_ext {
	struct umpt          pt;
	bool                 is_kernel;
	void                *grands;
	uint32_t             nnest;
	struct umnest_range *nest;
	struct {
		uint32_t n;
	} nr;
};
struct pmap {
	struct um_pmap_ext x;
	bool               nx_enabled;
};
typedef struct pmap *pmap_t;
/* what the host shows at a page: 1 own mapping, 2 lazy and absent, 3 lazy and present */
struct hostpage {
	uint64_t pa;
	uint8_t  kind, prot;
};
struct world {
	struct pmap     k, u;
	struct umpv_head h[RAMP + FILEP];
	struct hostpage kh[SPAN + HEAPP], uh[SPAN];
	uint64_t        filled, waited, rewritten, credits, locks, maps;
};
static struct world *W;
#define kernel_pmap (&W->k)
#define um_ext(p) (&(p)->x)

static bool real;                       /* the last part: real mappings, no table of pages */
static int bar_fd = -1;
static uint64_t lock_t, lock_max;
static uint32_t short_of;               /* this many tries find no table page */

static uint64_t
now(void)
{
	struct timespec t;

	(void)clock_gettime(CLOCK_MONOTONIC, &t);
	return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
}

static void
lock(void)
{
	W->locks++;
	lock_t = now();
}

static void
unlock(void)
{
	const uint64_t d = now() - lock_t;

	lock_max = d > lock_max ? d : lock_max;
}
#define UM_LOCK() lock()
#define UM_UNLOCK() unlock()
#define UM_LOCK_SH(x) lock()
#define UM_UNLOCK_SH(x) unlock()
#define um_spin_take(l) ((void)(l))
#define um_spin_drop(l) ((void)(l))
static volatile uint32_t pvlk;
#define um_pvlk_of(pn) ((void)(pn), &pvlk)
#define um_nr_room(x, w) ((void)(x), true)
#define um_nr_enter_locked(x, s, e) ((void)0)
#define um_dax_nohead_note(pa, va) ((void)0)
#define um_pcimem_gone() false
#define um_pa_is_dax(pa) ((pa) - um_dax_base < um_dax_size)
#define pmap_valid_page(pn) (ptoa_64(pn) - PHYS < (RAMP + FILEP) * PAGE_SIZE)
#define um_dax_left_code(pn) ((void)(W->rewritten += (pn)))
#define um_sidt_rewrite_page(p) ((void)(W->rewritten += (uintptr_t)(p)))

static struct umpv_head *
um_pvhead(ppnum_t pn)
{
	const uint64_t i = pn - atop_64(PHYS);

	return pn >= atop_64(PHYS) && i < RAMP + FILEP ? &W->h[i] : NULL;
}

static struct umpv_entry *
um_pv_alloc(void)
{
	struct umpv_entry *e = calloc(1, sizeof(*e));

	if (e == NULL || um_pvfree_n-- == 0) {
		abort();                /* the callers looked before */
	}
	return e;
}
#define um_pv_free(e) free(e)

/* as the kernel's: afterwards so much is there, if nobody else takes it */
static bool
um_reserve(uint32_t ntbl, uint32_t npv, bool canwait)
{
	(void)canwait;
	um_tfree_n = short_of != 0 ? ntbl - 1 : ntbl;
	short_of -= short_of != 0;
	um_pvfree_n = npv;
	return true;
}

static void *
table_alloc(void *ctx)
{
	void *p = aligned_alloc(4096, 4096);

	(void)ctx;
	if (p == NULL) {
		abort();
	}
	return memset(p, 0, 4096);
}

static void
table_free(void *ctx, void *t)
{
	(void)ctx;
	free(t);
}
static const struct umpt_alloc um_tbl_allocator = { table_alloc, table_free, NULL };

static umpt_entry_t
um_account(struct um_pmap_ext *x, umpt_entry_t old, umpt_entry_t ne)
{
	umpt_account(&x->pt, old, ne);
	if (!x->is_kernel) {
		W->credits += (uint64_t)((ne & UMPT_VALID) != 0) - (uint64_t)((old & UMPT_VALID) != 0);
	}
	return ne;
}

/* ---- the host ---- */
static struct hostpage *
hp(uint64_t va)
{
	const uint64_t i = atop_64(va - KVA);

	if (i >= SPAN + HEAPP) {
		printf("FAIL host call at %#llx\n", (unsigned long long)va);
		abort();
	}
	return &W->kh[i];
}

static void
um_kernel_host_map(uint64_t va, uint64_t pa, uint64_t size, uint32_t prot)
{
	W->maps++;
	if (real) {
		const int p = PROT_READ | ((prot & UMP_W) ? PROT_WRITE : 0);

		if (mmap((void *)(uintptr_t)va, size, p, MAP_SHARED | MAP_FIXED, bar_fd, (off_t)(pa - BARPA)) ==
		    MAP_FAILED) {
			perror("mmap");
			abort();
		}
		return;
	}
	/* as the host: the whole run in one window; runs over several files it can do */
	CHECK((pa - PHYS < RAMP * PAGE_SIZE && size <= RAMP * PAGE_SIZE - (pa - PHYS)) ||
	    (pa - FILEPA < FILEP * PAGE_SIZE && size <= FILEP * PAGE_SIZE - (pa - FILEPA)) ||
	    (pa - BARPA < BARSZ && size <= BARSZ - (pa - BARPA)));
	for (uint64_t o = 0; o < size; o += PAGE_SIZE) {
		const uint64_t a = pa + o, f = atop_64(a - FILEPA);

		/* a page of the file window: which file, and where in it */
		const uint64_t at = f < FILEP ? (f / PIECEP + 1) << 40 | f % PIECEP : a;

		*hp(va + o) = (struct hostpage){ at, 1, (uint8_t)prot };
	}
}

static kern_return_t
um_hf_fill(unsigned hf, uint64_t va, uint64_t pa, uint64_t size, uint32_t prot, bool wait)
{
	CHECK(hf == 1 && pa == um_hf_va_pa(hf, va) && wait);
	for (uint64_t o = 0; o < size; o += PAGE_SIZE) {
		*hp(va + o) = (struct hostpage){ pa + o, 1, (uint8_t)prot };
	}
	W->filled += size;
	return KERN_SUCCESS;
}

static void
um_kernel_host_unmap(uint64_t va, uint64_t size)
{
	for (uint64_t o = 0; o < size; o += PAGE_SIZE) {
		*hp(va + o) = (struct hostpage){ 0 };
	}
}

static void
um_kernel_host_protect(uint64_t va, uint64_t size, uint32_t prot)
{
	for (uint64_t o = 0; o < size; o += PAGE_SIZE) {
		CHECK(hp(va + o)->kind != 0);
		hp(va + o)->prot = (uint8_t)prot;
	}
}

static int64_t
map_lazy(void *p, uint64_t pa, uint64_t size, uint32_t prot)
{
	for (uint64_t o = 0; o < size; o += PAGE_SIZE) {
		*hp((uintptr_t)p + o) = (struct hostpage){ pa + o, 2, (uint8_t)prot };
	}
	return 0;
}

static int64_t
pte_install(void *p, uint64_t size)
{
	for (uint64_t o = 0; o < size; o += PAGE_SIZE) {
		CHECK(hp((uintptr_t)p + o)->kind >= 2);
		hp((uintptr_t)p + o)->kind = 3;
	}
	return 0;
}

static int64_t
pte_zap(void *p, uint64_t size)
{
	for (uint64_t o = 0; o < size; o += PAGE_SIZE) {
		CHECK(hp((uintptr_t)p + o)->kind == 3);
		hp((uintptr_t)p + o)->kind = 2;
	}
	return 0;
}
static const struct {
	int64_t (*kmem_map_lazy)(void *, uint64_t, uint64_t, uint32_t);
	int64_t (*kmem_pte_install)(void *, uint64_t);
	int64_t (*kmem_pte_zap)(void *, uint64_t);
} ops = { map_lazy, pte_install, pte_zap }, *um_ops = &ops;
static int (*const um_ip_unmap_lazy)(void *va, uint64_t size) = NULL;

static void
map_wait(uint64_t va, uint64_t size)
{
	(void)va;
	W->waited += size;
}
static void (*um_ip_map_wait)(uint64_t va, uint64_t size);

/* the queue of a program's address space, done at once */
static void
um_host_op2_locked(struct um_pmap_ext *x, uint32_t op, uint64_t va, uint64_t pa, uint32_t prot, uint32_t gop)
{
	struct hostpage *h = &W->uh[atop_64(va - UVA)];

	(void)x;
	(void)gop;
	if ((op & UMQ_OP_MASK) == UMQ_OP_MAP) {
		*h = (struct hostpage){ pa, 1, (uint8_t)prot };
	} else if ((op & UMQ_OP_MASK) == UMQ_OP_PROTECT) {
		CHECK(h->kind == 1);
		h->prot = (uint8_t)prot;
	} else {
		*h = (struct hostpage){ 0 };
	}
}
#define um_host_op_locked(x, op, va, pa, prot) um_host_op2_locked(x, op, va, pa, prot, 0)

struct um_kunmap_run;
static void um_krun_flush(struct um_kunmap_run *r);
kern_return_t pmap_enter_options(pmap_t pmap, vm_map_offset_t vaddr, ppnum_t pn, vm_prot_t prot, vm_prot_t fault_type,
    unsigned int flags, boolean_t wired, unsigned int options, void *arg, pmap_mapping_type_t mapping_type);
kern_return_t pmap_enter(pmap_t pmap, vm_map_offset_t vaddr, ppnum_t pn, vm_prot_t prot, vm_prot_t fault_type,
    unsigned int flags, boolean_t wired, pmap_mapping_type_t mapping_type);
kern_return_t pmap_map_block(pmap_t pmap, addr64_t va, ppnum_t pa, uint32_t size, vm_prot_t prot, int attr,
    unsigned int flags);
#include "test_map_block.inc"

/* ---- the test ---- */
/* pmap_map_block as it was */
static void
old_map_block(pmap_t pmap, addr64_t va, ppnum_t pa, uint32_t size, vm_prot_t prot, int attr)
{
	const uint32_t step = (attr & VM_MEM_SUPERPAGE) ? (uint32_t)(I386_LPGBYTES / PAGE_SIZE) : 1;

	for (uint32_t page = 0; page < size; page += step) {
		CHECK(pmap_enter(pmap, va, pa, prot, VM_PROT_NONE, (unsigned int)attr, TRUE, PMAP_MAPPING_TYPE_INFER) ==
		    KERN_SUCCESS);
		va += ptoa_64(step);
		pa += step;
	}
}

static struct world *w[2];

static void
worlds(void)
{
	for (int i = 0; i < 2; i++) {
		w[i] = calloc(1, sizeof(*w[i]));
		if (w[i] == NULL || umpt_init(&w[i]->k.x.pt, PAGE_SHIFT, &um_tbl_allocator) != 0 ||
		    umpt_init(&w[i]->u.x.pt, PAGE_SHIFT, &um_tbl_allocator) != 0) {
			abort();
		}
		w[i]->k.x.is_kernel = true;
		w[i]->k.nx_enabled = w[i]->u.nx_enabled = true;
		for (uint32_t k = 0; k < RAMP + FILEP; k++) {
			w[i]->h[k].attrs = k < RAMP ? UMPV_MANAGED : 0;
		}
	}
	memset(um_klz_st, 0, sizeof(um_klz_st));
}

static void
worlds_end(void)
{
	for (int i = 0; i < 2; i++) {
		for (uint32_t k = 0; k < RAMP + FILEP; k++) {
			while (w[i]->h[k].first != NULL) {
				struct umpv_entry *e = w[i]->h[k].first;
				free(umpv_remove(&w[i]->h[k], e->pmap, e->va));
			}
		}
		umpt_destroy(&w[i]->k.x.pt);
		umpt_destroy(&w[i]->u.x.pt);
		free(w[i]);
	}
}

static void
same_pmap(const struct um_pmap_ext *a, const struct um_pmap_ext *b, uint64_t base)
{
	CHECK(a->pt.nvalid == b->pt.nvalid && a->pt.nwired == b->pt.nwired && a->pt.ntables == b->pt.ntables);
	for (uint32_t i = 0; i < SPAN + HEAPP; i++) {
		CHECK(umpt_get(&a->pt, base + ptoa_64(i)) == umpt_get(&b->pt, base + ptoa_64(i)));
	}
}

static void
same(void)
{
	const struct world *a = w[0], *b = w[1];

	same_pmap(&a->k.x, &b->k.x, KVA);
	same_pmap(&a->u.x, &b->u.x, UVA);
	for (uint32_t i = 0; i < SPAN; i++) {
		CHECK(a->kh[i].pa == b->kh[i].pa && a->kh[i].kind == b->kh[i].kind && a->kh[i].prot == b->kh[i].prot);
		CHECK(a->uh[i].pa == b->uh[i].pa && a->uh[i].kind == b->uh[i].kind && a->uh[i].prot == b->uh[i].prot);
	}
	for (uint32_t i = 0; i < RAMP + FILEP; i++) {
		const struct umpv_entry *p = a->h[i].first, *q = b->h[i].first;

		CHECK(a->h[i].attrs == b->h[i].attrs && a->h[i].nmap == b->h[i].nmap);
		/* the order too: each page gets its mappings in the order of the calls */
		for (; p != NULL && q != NULL; p = p->next, q = q->next) {
			CHECK(p->va == q->va && (p->pmap == &a->k.x) == (q->pmap == &b->k.x));
		}
		CHECK(p == NULL && q == NULL);
	}
	CHECK(a->waited == b->waited && a->filled == b->filled);
	CHECK(a->rewritten == b->rewritten && a->credits == b->credits);
}

static void
block(bool user, uint32_t at, uint64_t pa, uint32_t pages, vm_prot_t prot, int attr)
{
	const uint64_t va = (user ? UVA : KVA) + ptoa_64(at);
	const uint32_t s = short_of;

	W = w[0];
	old_map_block(user ? &W->u : &W->k, va, (ppnum_t)atop_64(pa), pages, prot, attr);
	short_of = s;
	W = w[1];
	CHECK(pmap_map_block(user ? &W->u : &W->k, va, (ppnum_t)atop_64(pa), pages, prot, attr, 0) == KERN_SUCCESS);
	short_of = 0;
}

static void
part(bool user, uint32_t at, uint32_t pages, bool take, uint32_t mask)
{
	const uint64_t va = (user ? UVA : KVA) + ptoa_64(at), end = va + ptoa_64(pages);

	for (int i = 0; i < 2; i++) {
		W = w[i];
		struct um_pmap_ext *x = user ? &W->u.x : &W->k.x;
		if (take) {
			struct um_remove_ctx c = { .x = x };
			(void)umpt_visit(&x->pt, va, end, um_remove_cb, &c);
			um_krun_flush(&c.krun);
		} else {
			struct um_protect_ctx c = { .x = x, .mask = mask };
			(void)umpt_visit(&x->pt, va, end, um_protect_cb, &c);
			um_kprot_flush(&c);
		}
	}
}

/* single cases, so that a fault is easy to see */
static void
cases(bool user)
{
	const int rw = VM_PROT_READ | VM_PROT_WRITE;

	worlds();
	const struct hostpage *h = user ? w[1]->uh : w[1]->kh;
	block(user, 0, BARPA, 1, rw, VM_WIMG_WCOMB);
	same();
	CHECK(w[1]->locks == 1 && (user || w[1]->maps == 1));
	block(user, 512, BARPA + ptoa_64(512), 1536, rw, 0);                    /* three pieces */
	same();
	CHECK(w[1]->locks == 4 && (user || w[1]->maps == 4));
	block(user, 700, BARPA + ptoa_64(9000), 1000, rw, VM_WIMG_IO);          /* unaligned, over it */
	same();
	block(user, 700, BARPA + ptoa_64(9000), 1000, VM_PROT_READ, VM_WIMG_WTHRU); /* the same pages */
	same();
	part(user, 900, 300, true, 0);
	same();
	CHECK(h[899].kind == 1 && h[900].kind == 0);
	CHECK(h[1199].kind == 0 && h[1200].kind == 1);
	part(user, 1000, 900, false, UMP_R);
	same();
	CHECK(h[1899].prot == UMP_R && h[1900].prot == (UMP_R | UMP_W));
	block(user, 3001, FILEPA + ptoa_64(5), 700, VM_PROT_READ, 0);           /* many host files */
	same();
	block(user, 4001, FILEPA - ptoa_64(300), 600, VM_PROT_READ, 0);         /* from RAM into the next window */
	same();
	block(user, 5001, REGPA, 600, rw, VM_WIMG_IO);                          /* never on the host */
	same();
	CHECK(h[5100].kind == 0);
	block(user, 6001, PHYS, 600, rw | VM_PROT_EXECUTE, 0);                  /* a program's code may be rewritten */
	same();
	CHECK((w[1]->rewritten != 0) == user);
	block(user, 7000, PHYS + ptoa_64(2048), 1024, rw, VM_MEM_SUPERPAGE);
	same();
	if (!user) {
		block(false, SPAN, HEAPPA, HEAPP, rw, 0);       /* each page made to exist first */
		same();
		CHECK(w[1]->filled == HEAPP * PAGE_SIZE && h[SPAN + 9].kind == 1);
	}
	short_of = 3;                                                           /* three tries find no table page */
	block(user, 8100, PHYS + ptoa_64(40), 800, rw, 0);
	same();
	um_vm_ready = false;
	const uint64_t l = w[1]->locks;
	block(user, 2048, BARPA, 600, rw, 0);
	same();
	CHECK(w[1]->locks == l + 600);
	um_vm_ready = true;
	worlds_end();
}

static uint32_t
rnd(void)
{
	static uint32_t s = 5;

	s = s * 1664525u + 1013904223u;
	return s >> 8;
}

static void
mixed(void)
{
	static const int attr[] = { 0, VM_WIMG_IO, VM_WIMG_WTHRU, VM_WIMG_WCOMB };

	worlds();
	for (uint32_t r = 0; r < 400; r++) {
		const bool user = (rnd() & 1) != 0;
		const uint32_t at = rnd() % SPAN, left = SPAN - at, n = rnd() % MIN(left, 1500u) + 1, k = rnd() % 10;

		if (k < 6) {
			const uint64_t pa = k < 3 ? PHYS + ptoa_64(rnd() % (RAMP + FILEP - 1500)) : k < 5 ?
			    BARPA + ptoa_64(rnd() % 20000) : PHYS + ptoa_64(at % 2048); /* k 5: good for lazy chunks */
			/* the file window is read-only */
			const bool ro = pa < BARPA && pa + ptoa_64(n) > FILEPA;
			int prot = VM_PROT_READ | (ro || (rnd() & 3) == 0 ? 0 : VM_PROT_WRITE);

			prot |= (rnd() & 7) == 0 ? VM_PROT_EXECUTE : 0;
			short_of = (rnd() & 7) == 0 ? rnd() % 3 : 0;
			block(user, at, pa, n, prot, attr[rnd() & 3]);
		} else {
			part(user, at, n, k < 8, UMP_R | (rnd() & UMP_X));
		}
		same();
	}
	printf("mixed calls, lazy chunks %s: %llu lock takes page by page, %llu in pieces\n",
	    um_klazy_size != 0 ? "on" : "off", (unsigned long long)w[0]->locks, (unsigned long long)w[1]->locks);
	CHECK(w[1]->locks < w[0]->locks / 5);
	worlds_end();
}

/* mappings of the process inside [va, end) */
static uint32_t
vmas(uint64_t va, uint64_t end)
{
	FILE *f = fopen("/proc/self/maps", "r");
	char l[512];
	uint32_t n = 0;

	while (f != NULL && fgets(l, sizeof(l), f) != NULL) {
		char *p = NULL;
		const uint64_t a = strtoull(l, &p, 16), e = p != NULL ? strtoull(p + 1, NULL, 16) : 0;
		n += a < end && e > va;
	}
	if (f != NULL) {
		(void)fclose(f);
	}
	return n;
}

static void
timing(void)
{
	const uint64_t size = 891ull << 20, room = size + (4ull << 20);
	uint64_t t[2];

	bar_fd = memfd_create("bar", MFD_CLOEXEC);
	if (bar_fd < 0 || ftruncate(bar_fd, (off_t)BARSZ) != 0 || sysconf(_SC_PAGESIZE) != 4096) {
		printf("891 MiB: SKIP, no memfd of that size or no 4 KiB pages\n");
		return;
	}
	worlds();
	real = true;
	for (int i = 0; i < 2; i++) {
		uint8_t *m = mmap(NULL, room, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
		if (m == MAP_FAILED) {
			abort();
		}
		/* as in the kernel: not on a 2 MiB boundary */
		const uint64_t va = (((uint64_t)(uintptr_t)m + I386_LPGMASK) & ~I386_LPGMASK) + 5 * PAGE_SIZE;
		const int rw = VM_PROT_READ | VM_PROT_WRITE;
		const ppnum_t pn = (ppnum_t)atop_64(BARPA);
		const uint32_t n = (uint32_t)atop_64(size);

		W = w[i];
		lock_max = 0;
		const uint64_t t0 = now();
		if (i == 0) {
			old_map_block(&W->k, va, pn, n, rw, 0);
		} else {
			CHECK(pmap_map_block(&W->k, va, pn, n, rw, 0, 0) == KERN_SUCCESS);
		}
		t[i] = now() - t0;
		for (uint64_t o = 0; o < size; o += 97 * PAGE_SIZE) {
			const uint64_t v = o + 7;
			uint64_t g = 0;

			CHECK(pwrite(bar_fd, &v, sizeof(v), (off_t)o) == sizeof(v));
			memcpy(&g, (void *)(uintptr_t)(va + o), sizeof(g));
			CHECK(g == v);
		}
		CHECK(W->k.x.pt.nvalid == n && W->k.x.pt.nwired == n && vmas(va, va + size) == 1);
		printf("891 MiB %s: %.1f ms, %llu lock takes, %llu host maps, longest hold %.0f us\n",
		    i == 0 ? "page by page" : "in pieces   ", (double)t[i] / 1e6, (unsigned long long)W->locks,
		    (unsigned long long)W->maps, (double)lock_max / 1e3);
		(void)munmap(m, room);
	}
	CHECK(w[1]->locks == 446 && w[1]->maps == 446);
	real = false;
	worlds_end();
	(void)close(bar_fd);
}

int
main(void)
{
	cases(false);
	cases(true);
	um_ip_map_wait = map_wait;
	cases(false);
	mixed();
	um_klazy_size = 64 << 10;
	mixed();
	CHECK(um_klz_st[UM_KLZ_CHUNKS] != 0 && um_klz_st[UM_KLZ_INSTALL] != 0 && um_klz_st[UM_KLZ_FOREIGN] != 0);
	um_klazy_size = 0;
	timing();
	printf("test_map_block: %s\n", fails == 0 ? "ok" : "FAILED");
	return fails != 0;
}
