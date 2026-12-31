/*
 * xnu-um: architecture-neutral core of pmap_um.
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 *
 * Pure data-structure logic, no XNU or host dependencies, so it is compiled both into the
 * kernel (from um_pmap_core.c) and into host unit tests (tests/test_pmap_core.c):
 *
 *  - umpt: a software page table (radix tree over a 48-bit VA, one leaf entry per kernel page).
 *    It is the authoritative record of every mapping a pmap has; the host address space
 *    (stub process via as_map/as_unmap/as_protect, or kmem_map_phys for the kernel pmap) is a
 *    mirror of it, exactly like a hardware TLB mirrors page tables.
 *  - umpv: per-physical-page head (pv list of (pmap, va) mappings + attribute bits) and the
 *    software reference/modify state machine: pages are mapped in the host with no access until
 *    referenced and read-only until modified; the first access faults and the fault is resolved
 *    by umpv_fast_fault() without entering vm_fault (the role ARM's AF / x86's A/D bits play).
 *
 * Locking is the caller's job (the kernel wraps every call in the pmap_um lock).
 */
#ifndef UM_PMAP_CORE_H
#define UM_PMAP_CORE_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

/* ---------------- protections (same values as UM_PROT_* in hostops.h) ---------------- */
#define UMP_R 1u
#define UMP_W 2u
#define UMP_X 4u
#define UMP_RWX (UMP_R | UMP_W | UMP_X)

/* ---------------- leaf entry ----------------
 * bits 63..12 : physical address (page aligned; pages are >= 4 KiB)
 * bits 11..0  : flags below
 */
typedef uint64_t umpt_entry_t;

#define UMPT_VALID      (1ull << 0)   /* entry maps pa */
#define UMPT_PROT_SHIFT 1             /* bits 1..3: protection allowed by the VM layer (UMP_*) */
#define UMPT_HW_SHIFT   4             /* bits 4..6: protection currently granted in the host mirror */
#define UMPT_WIRED      (1ull << 7)
#define UMPT_CACHE_SHIFT 8            /* bits 8..9: cache attribute (0 default, 1 nocache, 2 wthru, 3 wcomb) */
#define UMPT_COMPRESSED (1ull << 10)  /* !VALID: page is in the compressor (accounting only) */
#define UMPT_ALTACCT    (1ull << 11)  /* VALID: "alternate accounting" (IOKit) / !VALID+COMPRESSED: alt-acct compressed */
#define UMPT_FLAGS_MASK 0xfffull
/* kernel pmap only (P-M11): the host VA is inside a lazy (userfaultfd) range whose page is pa. VALID: present;
   !VALID: absent (faults), the entry keeps pa and the host range's protection in the HW bits. */
#define UMPT_LAZY       (1ull << 63)
/* user pmaps, VALID (P-PERF20 2c): the task-ledger category this leaf was credited as (0 none, 1 external,
   2 internal, 3 reusable), so that its debit is exactly that credit whatever the page's attributes do later */
#define UMPT_ACCT_SHIFT 61
#define UMPT_ACCT_MASK  (3ull << UMPT_ACCT_SHIFT)
#define UMPT_PA_MASK    (~(UMPT_FLAGS_MASK | UMPT_LAZY | UMPT_ACCT_MASK))

static inline uint64_t umpt_pa(umpt_entry_t e)        { return e & UMPT_PA_MASK; }
static inline uint32_t umpt_prot(umpt_entry_t e)      { return (uint32_t)(e >> UMPT_PROT_SHIFT) & UMP_RWX; }
static inline uint32_t umpt_hwprot(umpt_entry_t e)    { return (uint32_t)(e >> UMPT_HW_SHIFT) & UMP_RWX; }
static inline umpt_entry_t umpt_set_hwprot(umpt_entry_t e, uint32_t p)
{
	return (e & ~((umpt_entry_t)UMP_RWX << UMPT_HW_SHIFT)) | ((umpt_entry_t)(p & UMP_RWX) << UMPT_HW_SHIFT);
}
static inline umpt_entry_t umpt_set_prot(umpt_entry_t e, uint32_t p)
{
	return (e & ~((umpt_entry_t)UMP_RWX << UMPT_PROT_SHIFT)) | ((umpt_entry_t)(p & UMP_RWX) << UMPT_PROT_SHIFT);
}
static inline umpt_entry_t umpt_make(uint64_t pa, uint32_t prot, uint32_t hwprot, bool wired, uint32_t cache)
{
	return (pa & UMPT_PA_MASK) | UMPT_VALID |
	       ((umpt_entry_t)(prot & UMP_RWX) << UMPT_PROT_SHIFT) |
	       ((umpt_entry_t)(hwprot & UMP_RWX) << UMPT_HW_SHIFT) |
	       (wired ? UMPT_WIRED : 0) |
	       ((umpt_entry_t)(cache & 3u) << UMPT_CACHE_SHIFT);
}

/* ---------------- radix table ---------------- */
struct umpt_alloc {
	/* returns a zeroed, (1 << page_shift)-byte, naturally aligned table, or NULL */
	void *(*alloc_table)(void *ctx);
	void  (*free_table)(void *ctx, void *table);
	void  *ctx;
};

#define UMPT_VA_BITS 48u
#define UMPT_MAX_LEVELS 5u

struct umpt {
	void     *root;
	uint8_t  page_shift;     /* 12 (x86_64, 4 KiB) or 14 (arm64, 16 KiB) */
	uint8_t  idx_bits;       /* page_shift - 3 */
	uint8_t  levels;
	uint8_t  _pad;
	uint64_t nvalid;         /* number of VALID leaves */
	uint64_t nwired;
	uint64_t ntables;        /* number of table pages allocated (incl. root) */
	const struct umpt_alloc *a;
};

/* 0 on success, -1 if the root table cannot be allocated */
int  umpt_init(struct umpt *pt, unsigned page_shift, const struct umpt_alloc *a);
/* frees every table; leaves are discarded (caller must have emptied pv lists first) */
void umpt_destroy(struct umpt *pt);
/* returns the leaf slot for va, allocating intermediate tables if create; NULL if absent / OOM */
umpt_entry_t *umpt_slot(struct umpt *pt, uint64_t va, bool create);
/* value of the leaf (0 if absent) */
umpt_entry_t umpt_get(const struct umpt *pt, uint64_t va);

/*
 * Visit every non-zero leaf in [start, end) in increasing VA order. The callback may modify
 * *slot (including clearing it). Return non-zero from cb to stop. Empty subtrees are skipped,
 * so a sparse 128 TiB range costs only the tables that exist.
 */
typedef int (*umpt_visit_t)(void *ctx, uint64_t va, umpt_entry_t *slot);
int  umpt_visit(struct umpt *pt, uint64_t start, uint64_t end, umpt_visit_t cb, void *ctx);

/* frees intermediate tables in [start, end) that became completely empty */
void umpt_prune(struct umpt *pt, uint64_t start, uint64_t end);

/* keep counters coherent when the caller writes a slot directly */
void umpt_account(struct umpt *pt, umpt_entry_t old, umpt_entry_t new_e);

/* ---------------- physical page database ---------------- */
struct umpv_entry {
	struct umpv_entry *next;
	void              *pmap;      /* opaque owner */
	uint64_t           va;
};

/* attribute bits kept per physical page */
#define UMPV_REF        0x0001u   /* referenced since last clear */
#define UMPV_MOD        0x0002u   /* modified since last clear */
#define UMPV_INTERNAL   0x0004u   /* page belongs to an internal (anonymous) object */
#define UMPV_REUSABLE   0x0008u
#define UMPV_NOENCRYPT  0x0010u
#define UMPV_MANAGED    0x0020u   /* page is inside the managed RAM range */
#define UMPV_SHADOWED   0x0040u   /* arm64: an instruction-rewritten shadow copy exists */
#define UMPV_DISCARDED  0x0080u   /* free-page reporting: the host copy was discarded while the page was free
                                     (um_freerep.c); cleared by pmap_recycle_page when the page is freed again, so a
                                     page is reported once per free. It stays set while the page is in use (there is
                                     no grab hook), so zeroing may be skipped only for a page just taken off the
                                     free queue, and only through um_pmap_zero_ok() */
#define UMPV_CACHE_SHIFT 8u       /* bits 8..15: cache attributes (VM_WIMG_*) */
#define UMPV_CACHE_MASK  (0xffu << UMPV_CACHE_SHIFT)

struct umpv_head {
	struct umpv_entry *first;
	uint32_t           attrs;
	uint32_t           nmap;      /* length of the pv list */
};
/* P-PERF20 2b: 16 bytes (was 24 with an arm64 shadow_pa nothing used); every RAM, DAX and slide page has one */
_Static_assert(sizeof(struct umpv_head) == 16, "umpv_head layout");

/*
 * P-PERF20 2b: DAX window pv heads, two levels. One umpv_dchunk per 2 MiB of window (made when an extent first needs
 * it); its sub-chunks of UMPV_DSUB heads (64 pages, 1 KiB) are made only when a page of theirs is filled, and all
 * go together when the chunk retires. A NULL sub means no page in it was ever entered.
 */
#define UMPV_DSUB_SHIFT 6u
#define UMPV_DSUB       (1u << UMPV_DSUB_SHIFT)
#define UMPV_DCHUNK_SUBS 8u
struct umpv_dchunk {
	struct umpv_head *sub[UMPV_DCHUNK_SUBS];
};

void               umpv_insert(struct umpv_head *h, struct umpv_entry *e, void *pmap, uint64_t va);
/* unlinks and returns the entry for (pmap, va), or NULL */
struct umpv_entry *umpv_remove(struct umpv_head *h, void *pmap, uint64_t va);
bool               umpv_contains(const struct umpv_head *h, const void *pmap, uint64_t va);

/*
 * Host protection a mapping with VM protection 'allowed' gets, given the page attributes.
 * User mappings emulate ref/mod: no access until referenced, no write until modified.
 * Kernel mappings ('emulate' false) always get 'allowed'.
 */
uint32_t umpv_host_prot(uint32_t allowed, uint32_t attrs, bool emulate);

/*
 * A host fault with 'access' (UMP_*) hit a mapping with VM protection 'allowed'.
 * Returns true if this is a pure ref/mod emulation fault: *attrs is updated (REF, plus MOD for a
 * write) and *new_hw is the host protection to install. Returns false if the access is not
 * permitted by 'allowed' (a real fault: go to vm_fault).
 */
bool umpv_fast_fault(uint32_t access, uint32_t allowed, uint32_t *attrs, uint32_t *new_hw);

/*
 * Attributes to record when the VM layer enters a mapping (pmap_enter): a fault-driven enter
 * marks the page referenced (and modified for write faults); wired mappings are treated as
 * referenced and, if writable, modified, because no fault will ever tell us about them.
 */
uint32_t umpv_enter_attrs(uint32_t attrs, uint32_t prot, uint32_t fault_type, bool wired);

#endif /* UM_PMAP_CORE_H */
