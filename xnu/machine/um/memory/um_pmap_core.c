/*
 * xnu-um: architecture-neutral core of pmap_um (software page tables, pv lists, ref/mod).
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 *
 * See um_pmap_core.h. No XNU headers: this file is also built into host unit tests.
 */
#include "um_pmap_core.h"

/* ---------------- radix table ---------------- */

static inline unsigned
umpt_level_shift(const struct umpt *pt, unsigned level)
{
	/* level 0 is the root; level (levels-1) holds leaves */
	return pt->page_shift + (unsigned)pt->idx_bits * (pt->levels - 1u - level);
}

static inline uint64_t
umpt_index(const struct umpt *pt, uint64_t va, unsigned level)
{
	return (va >> umpt_level_shift(pt, level)) & ((1ull << pt->idx_bits) - 1u);
}

int
umpt_init(struct umpt *pt, unsigned page_shift, const struct umpt_alloc *a)
{
	unsigned span;

	pt->page_shift = (uint8_t)page_shift;
	pt->idx_bits = (uint8_t)(page_shift - 3u);
	span = UMPT_VA_BITS - page_shift;
	pt->levels = (uint8_t)((span + pt->idx_bits - 1u) / pt->idx_bits);
	pt->nvalid = 0;
	pt->nwired = 0;
	pt->ntables = 0;
	pt->a = a;
	pt->root = a->alloc_table(a->ctx);
	if (pt->root == NULL) {
		return -1;
	}
	pt->ntables = 1;
	return 0;
}

static void
umpt_free_level(struct umpt *pt, void **table, unsigned level)
{
	if (level + 1u < pt->levels) {
		uint64_t n = 1ull << pt->idx_bits;
		for (uint64_t i = 0; i < n; i++) {
			if (table[i] != NULL) {
				umpt_free_level(pt, (void **)table[i], level + 1u);
			}
		}
	}
	pt->a->free_table(pt->a->ctx, table);
	pt->ntables--;
}

void
umpt_destroy(struct umpt *pt)
{
	if (pt->root != NULL) {
		umpt_free_level(pt, (void **)pt->root, 0);
		pt->root = NULL;
	}
	pt->nvalid = 0;
	pt->nwired = 0;
}

umpt_entry_t *
umpt_slot(struct umpt *pt, uint64_t va, bool create)
{
	void **table = (void **)pt->root;

	if (table == NULL || (va >> UMPT_VA_BITS) != 0) {
		return NULL;
	}
	for (unsigned level = 0; level + 1u < pt->levels; level++) {
		uint64_t i = umpt_index(pt, va, level);
		if (table[i] == NULL) {
			void *n;
			if (!create) {
				return NULL;
			}
			n = pt->a->alloc_table(pt->a->ctx);
			if (n == NULL) {
				return NULL;
			}
			pt->ntables++;
			table[i] = n;
		}
		table = (void **)table[i];
	}
	return &((umpt_entry_t *)(void *)table)[umpt_index(pt, va, (unsigned)pt->levels - 1u)];
}

umpt_entry_t
umpt_get(const struct umpt *pt, uint64_t va)
{
	umpt_entry_t *s = umpt_slot((struct umpt *)(uintptr_t)pt, va, false);
	return s ? *s : 0;
}

void
umpt_account(struct umpt *pt, umpt_entry_t old, umpt_entry_t new_e)
{
	if ((old & UMPT_VALID) && !(new_e & UMPT_VALID)) {
		pt->nvalid--;
	} else if (!(old & UMPT_VALID) && (new_e & UMPT_VALID)) {
		pt->nvalid++;
	}
	if ((old & (UMPT_VALID | UMPT_WIRED)) == (UMPT_VALID | UMPT_WIRED)) {
		pt->nwired--;
	}
	if ((new_e & (UMPT_VALID | UMPT_WIRED)) == (UMPT_VALID | UMPT_WIRED)) {
		pt->nwired++;
	}
}

static int
umpt_visit_level(struct umpt *pt, void **table, unsigned level, uint64_t base,
    uint64_t start, uint64_t end, umpt_visit_t cb, void *ctx)
{
	unsigned shift = umpt_level_shift(pt, level);
	uint64_t n = 1ull << pt->idx_bits;
	uint64_t span = 1ull << shift;
	uint64_t i0 = 0;

	if (start > base) {
		i0 = (start - base) >> shift;
	}
	for (uint64_t i = i0; i < n; i++) {
		uint64_t va = base + i * span;
		int r;
		if (va >= end) {
			break;
		}
		if (level + 1u == pt->levels) {
			umpt_entry_t *slot = &((umpt_entry_t *)(void *)table)[i];
			if (*slot == 0 || va < start) {
				continue;
			}
			r = cb(ctx, va, slot);
		} else {
			if (table[i] == NULL) {
				continue;
			}
			r = umpt_visit_level(pt, (void **)table[i], level + 1u, va, start, end, cb, ctx);
		}
		if (r != 0) {
			return r;
		}
	}
	return 0;
}

int
umpt_visit(struct umpt *pt, uint64_t start, uint64_t end, umpt_visit_t cb, void *ctx)
{
	if (pt->root == NULL || start >= end) {
		return 0;
	}
	if (end > (1ull << UMPT_VA_BITS)) {
		end = 1ull << UMPT_VA_BITS;
	}
	return umpt_visit_level(pt, (void **)pt->root, 0, 0, start, end, cb, ctx);
}

/* returns true if the table is now empty */
static bool
umpt_prune_level(struct umpt *pt, void **table, unsigned level, uint64_t base, uint64_t start, uint64_t end)
{
	unsigned shift = umpt_level_shift(pt, level);
	uint64_t n = 1ull << pt->idx_bits;
	uint64_t span = 1ull << shift;
	bool empty = true;

	for (uint64_t i = 0; i < n; i++) {
		uint64_t va = base + i * span;
		if (level + 1u == pt->levels) {
			if (((umpt_entry_t *)(void *)table)[i] != 0) {
				empty = false;
			}
			continue;
		}
		if (table[i] == NULL) {
			continue;
		}
		if (va + span > start && va < end) {
			if (umpt_prune_level(pt, (void **)table[i], level + 1u, va, start, end)) {
				pt->a->free_table(pt->a->ctx, table[i]);
				pt->ntables--;
				table[i] = NULL;
				continue;
			}
		}
		empty = false;
	}
	return empty;
}

void
umpt_prune(struct umpt *pt, uint64_t start, uint64_t end)
{
	if (pt->root == NULL || pt->levels < 2) {
		return;
	}
	(void)umpt_prune_level(pt, (void **)pt->root, 0, 0, start, end);
}

/* ---------------- pv lists ---------------- */

void
umpv_insert(struct umpv_head *h, struct umpv_entry *e, void *pmap, uint64_t va)
{
	e->pmap = pmap;
	e->va = va;
	e->next = h->first;
	h->first = e;
	h->nmap++;
}

struct umpv_entry *
umpv_remove(struct umpv_head *h, void *pmap, uint64_t va)
{
	struct umpv_entry **pp = &h->first;

	while (*pp != NULL) {
		struct umpv_entry *e = *pp;
		if (e->pmap == pmap && e->va == va) {
			*pp = e->next;
			e->next = NULL;
			h->nmap--;
			return e;
		}
		pp = &e->next;
	}
	return NULL;
}

bool
umpv_contains(const struct umpv_head *h, const void *pmap, uint64_t va)
{
	for (const struct umpv_entry *e = h->first; e != NULL; e = e->next) {
		if (e->pmap == pmap && e->va == va) {
			return true;
		}
	}
	return false;
}

/* ---------------- ref/mod emulation ---------------- */

uint32_t
umpv_host_prot(uint32_t allowed, uint32_t attrs, bool emulate)
{
	uint32_t p = allowed & UMP_RWX;

	if (!emulate) {
		return p;
	}
	if (!(attrs & UMPV_REF)) {
		return 0;
	}
	if ((p & UMP_W) && !(attrs & UMPV_MOD)) {
		p &= ~UMP_W;
	}
	/* a writable or executable mapping is always readable in the host (x86 and arm64 both) */
	if (p != 0) {
		p |= UMP_R;
	}
	return p;
}

bool
umpv_fast_fault(uint32_t access, uint32_t allowed, uint32_t *attrs, uint32_t *new_hw)
{
	uint32_t eff = allowed & UMP_RWX;

	access &= UMP_RWX;
	if (eff & (UMP_W | UMP_X)) {
		eff |= UMP_R;
	}
	if ((access & ~eff) != 0 || eff == 0) {
		return false;
	}
	*attrs |= UMPV_REF;
	if (access & UMP_W) {
		*attrs |= UMPV_MOD;
	}
	*new_hw = umpv_host_prot(allowed, *attrs, true);
	return true;
}

uint32_t
umpv_enter_attrs(uint32_t attrs, uint32_t prot, uint32_t fault_type, bool wired)
{
	if (fault_type & UMP_RWX) {
		attrs |= UMPV_REF;
	}
	if (fault_type & UMP_W) {
		attrs |= UMPV_MOD;
	}
	if (wired) {
		attrs |= UMPV_REF;
		if (prot & UMP_W) {
			attrs |= UMPV_MOD;
		}
	}
	return attrs;
}
