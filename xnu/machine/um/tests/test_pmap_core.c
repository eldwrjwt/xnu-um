/*
 * Host unit test for um_pmap_core (software page tables, pv lists, ref/mod state machine).
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../um_pmap_core.h"

static int failures;
#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); failures++; } } while (0)

static unsigned g_shift;
static long g_live_tables;
static int g_fail_after = -1;

static void *
t_alloc(void *ctx)
{
	(void)ctx;
	if (g_fail_after == 0) {
		return NULL;
	}
	if (g_fail_after > 0) {
		g_fail_after--;
	}
	void *p = aligned_alloc(1ul << g_shift, 1ul << g_shift);
	if (p) {
		memset(p, 0, 1ul << g_shift);
		g_live_tables++;
	}
	return p;
}

static void
t_free(void *ctx, void *t)
{
	(void)ctx;
	g_live_tables--;
	free(t);
}

static const struct umpt_alloc A = { t_alloc, t_free, NULL };

struct collect { uint64_t va[64]; int n; };

static int
collect_cb(void *ctx, uint64_t va, umpt_entry_t *slot)
{
	struct collect *c = ctx;
	(void)slot;
	if (c->n < 64) {
		c->va[c->n++] = va;
	}
	return 0;
}

static int
clear_cb(void *ctx, uint64_t va, umpt_entry_t *slot)
{
	struct umpt *pt = ctx;
	(void)va;
	umpt_account(pt, *slot, 0);
	*slot = 0;
	return 0;
}

static void
test_radix(unsigned shift)
{
	struct umpt pt;
	uint64_t pg = 1ull << shift;
	uint64_t vas[] = { 0, pg, 0x7fffffe00000ull, 0x100000000ull, 0x7ffffffff000ull & ~(pg - 1),
		           0x0000600000000000ull, 0x1000ull * 0 + 5 * pg };
	const int nv = (int)(sizeof(vas) / sizeof(vas[0]));

	g_shift = shift;
	g_live_tables = 0;
	CHECK(umpt_init(&pt, shift, &A) == 0);
	CHECK(pt.levels == 4);
	CHECK(pt.ntables == 1);

	for (int i = 0; i < nv; i++) {
		umpt_entry_t *s = umpt_slot(&pt, vas[i], true);
		CHECK(s != NULL);
		if (!s) {
			continue;
		}
		umpt_entry_t e = umpt_make(0x800000000ull + (uint64_t)i * pg, UMP_R | UMP_W, UMP_R, i == 2, 1);
		umpt_account(&pt, *s, e);
		*s = e;
	}
	CHECK(pt.nvalid == (uint64_t)nv);
	CHECK(pt.nwired == 1);
	for (int i = 0; i < nv; i++) {
		umpt_entry_t e = umpt_get(&pt, vas[i]);
		CHECK(e & UMPT_VALID);
		CHECK(umpt_pa(e) == 0x800000000ull + (uint64_t)i * pg);
		CHECK(umpt_prot(e) == (UMP_R | UMP_W));
		CHECK(umpt_hwprot(e) == UMP_R);
		CHECK(((e >> UMPT_CACHE_SHIFT) & 3) == 1);
	}
	CHECK(umpt_get(&pt, 2 * pg) == 0);
	CHECK(umpt_slot(&pt, 1ull << 48, true) == NULL);       /* beyond 48-bit VA */
	CHECK(umpt_slot(&pt, 0x3000000000ull, false) == NULL); /* no table there, no create */

	/* ordered visit of a sub-range */
	struct collect c = { .n = 0 };
	umpt_visit(&pt, pg, 0x7fffffe00000ull + 1, collect_cb, &c);
	CHECK(c.n == 5);
	if (c.n == 5) {
		CHECK(c.va[0] == pg);
		CHECK(c.va[1] == 5 * pg);
		CHECK(c.va[2] == 0x100000000ull);
		CHECK(c.va[3] == 0x0000600000000000ull);
		CHECK(c.va[4] == 0x7fffffe00000ull);
	}
	/* full visit */
	c.n = 0;
	umpt_visit(&pt, 0, ~0ull, collect_cb, &c);
	CHECK(c.n == nv);
	for (int i = 1; i < c.n; i++) {
		CHECK(c.va[i - 1] < c.va[i]);
	}

	/* hwprot update helpers */
	umpt_entry_t e = umpt_get(&pt, pg);
	e = umpt_set_hwprot(e, UMP_R | UMP_W);
	CHECK(umpt_hwprot(e) == (UMP_R | UMP_W) && umpt_prot(e) == (UMP_R | UMP_W));
	e = umpt_set_prot(e, UMP_R);
	CHECK(umpt_prot(e) == UMP_R && umpt_pa(e) == 0x800000000ull + pg);

	/* clear + prune frees intermediate tables */
	long before = g_live_tables;
	umpt_visit(&pt, 0x100000000ull, 0x100000000ull + pg, clear_cb, &pt);
	umpt_prune(&pt, 0x100000000ull, 0x100000000ull + pg);
	CHECK(g_live_tables < before);
	CHECK(pt.nvalid == (uint64_t)nv - 1);
	CHECK(umpt_get(&pt, 0x100000000ull) == 0);
	CHECK(umpt_get(&pt, 0x7fffffe00000ull) & UMPT_VALID); /* neighbours untouched */
	CHECK((long)pt.ntables == g_live_tables);

	umpt_destroy(&pt);
	CHECK(g_live_tables == 0);

	/* OOM while creating intermediate tables */
	g_fail_after = 1;
	CHECK(umpt_init(&pt, shift, &A) == 0);
	CHECK(umpt_slot(&pt, 0x123456000ull & ~(pg - 1), true) == NULL);
	g_fail_after = -1;
	umpt_destroy(&pt);
	CHECK(g_live_tables == 0);
}

static void
test_pv(void)
{
	struct umpv_head h = { 0 };
	struct umpv_entry e[3];
	int pm1, pm2;

	umpv_insert(&h, &e[0], &pm1, 0x1000);
	umpv_insert(&h, &e[1], &pm2, 0x1000);
	umpv_insert(&h, &e[2], &pm1, 0x5000);
	CHECK(h.nmap == 3);
	CHECK(umpv_contains(&h, &pm1, 0x5000));
	CHECK(!umpv_contains(&h, &pm2, 0x5000));
	CHECK(umpv_remove(&h, &pm2, 0x5000) == NULL);
	CHECK(umpv_remove(&h, &pm1, 0x1000) == &e[0]);
	CHECK(h.nmap == 2);
	CHECK(!umpv_contains(&h, &pm1, 0x1000));
	CHECK(umpv_remove(&h, &pm1, 0x5000) == &e[2]);
	CHECK(umpv_remove(&h, &pm2, 0x1000) == &e[1]);
	CHECK(h.first == NULL && h.nmap == 0);
}

static void
test_refmod(void)
{
	uint32_t attrs = 0, hw = 99;

	/* kernel mappings are never emulated */
	CHECK(umpv_host_prot(UMP_R | UMP_W, 0, false) == (UMP_R | UMP_W));
	/* unreferenced user page: no host access at all */
	CHECK(umpv_host_prot(UMP_R | UMP_W, 0, true) == 0);
	/* referenced, clean: read-only */
	CHECK(umpv_host_prot(UMP_R | UMP_W, UMPV_REF, true) == UMP_R);
	/* referenced, dirty: full */
	CHECK(umpv_host_prot(UMP_R | UMP_W, UMPV_REF | UMPV_MOD, true) == (UMP_R | UMP_W));
	/* execute-only request still readable in host */
	CHECK(umpv_host_prot(UMP_X, UMPV_REF, true) == (UMP_R | UMP_X));

	/* read fault on RW page: REF set, host RO */
	CHECK(umpv_fast_fault(UMP_R, UMP_R | UMP_W, &attrs, &hw));
	CHECK(attrs == UMPV_REF && hw == UMP_R);
	/* subsequent write fault: MOD set, host RW */
	CHECK(umpv_fast_fault(UMP_W, UMP_R | UMP_W, &attrs, &hw));
	CHECK(attrs == (UMPV_REF | UMPV_MOD) && hw == (UMP_R | UMP_W));
	/* write to read-only mapping: real fault (COW) */
	attrs = UMPV_REF;
	CHECK(!umpv_fast_fault(UMP_W, UMP_R, &attrs, &hw));
	CHECK(attrs == UMPV_REF);
	/* exec on non-exec mapping: real fault */
	CHECK(!umpv_fast_fault(UMP_X, UMP_R | UMP_W, &attrs, &hw));
	/* no access mapping */
	CHECK(!umpv_fast_fault(UMP_R, 0, &attrs, &hw));
	/* first-touch write on unreferenced page sets both */
	attrs = 0;
	CHECK(umpv_fast_fault(UMP_W, UMP_R | UMP_W, &attrs, &hw));
	CHECK(attrs == (UMPV_REF | UMPV_MOD) && hw == (UMP_R | UMP_W));
	/* clear_modify -> next host prot RO; clear_reference -> none */
	attrs &= ~UMPV_MOD;
	CHECK(umpv_host_prot(UMP_R | UMP_W, attrs, true) == UMP_R);
	attrs &= ~UMPV_REF;
	CHECK(umpv_host_prot(UMP_R | UMP_W, attrs, true) == 0);

	/* pmap_enter attribute recording */
	CHECK(umpv_enter_attrs(0, UMP_R | UMP_W, 0, false) == 0);
	CHECK(umpv_enter_attrs(0, UMP_R | UMP_W, UMP_R, false) == UMPV_REF);
	CHECK(umpv_enter_attrs(0, UMP_R | UMP_W, UMP_W, false) == (UMPV_REF | UMPV_MOD));
	CHECK(umpv_enter_attrs(0, UMP_R | UMP_W, 0, true) == (UMPV_REF | UMPV_MOD));
	CHECK(umpv_enter_attrs(0, UMP_R, 0, true) == UMPV_REF);
	CHECK(umpv_enter_attrs(UMPV_INTERNAL, UMP_R, 0, false) == UMPV_INTERNAL);
}

int
main(void)
{
	test_radix(12);  /* x86_64: 4 KiB pages */
	test_radix(14);  /* arm64:  16 KiB pages */
	test_pv();
	test_refmod();
	if (failures) {
		printf("test_pmap_core: %d FAILURES\n", failures);
		return 1;
	}
	printf("test_pmap_core: all passed\n");
	return 0;
}
