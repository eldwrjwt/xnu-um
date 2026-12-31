/*
 * Host unit test: x86_64 pmap_um helpers (x86_64/um_pmap_x86.h): host-op queue coalescing,
 * nested-range bookkeeping, kernel VA layout, P-G1 native ranges.
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#include <stdio.h>
#include <stddef.h>
#include <string.h>
#include "um_pmap_x86.h"
#include "um/hostops.h"

static int fails;
#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c); fails++; } } while (0)

_Static_assert(sizeof(struct umq_op) == sizeof(struct um_as_op), "layout");
_Static_assert(offsetof(struct umq_op, va) == offsetof(struct um_as_op, va), "layout");
_Static_assert(offsetof(struct umq_op, size) == offsetof(struct um_as_op, size), "layout");
_Static_assert(UMQ_OP_MAP == 1 && UMQ_OP_UNMAP == 2 && UMQ_OP_PROTECT == 3, "op codes (hostops.h)");

#define P 4096ull

static void
test_queue(void)
{
	static struct umq q;
	bool full;

	umq_reset(&q);
	/* contiguous va + pa, same prot: one op */
	CHECK(!umq_push(&q, UMQ_OP_MAP, 0x10000, 0x200000, P, 3));
	CHECK(!umq_push(&q, UMQ_OP_MAP, 0x11000, 0x201000, P, 3));
	CHECK(q.n == 1 && q.ops[0].size == 2 * P && q.ops[0].pa == 0x200000);
	/* pa not contiguous: new op */
	CHECK(!umq_push(&q, UMQ_OP_MAP, 0x12000, 0x900000, P, 3));
	CHECK(q.n == 2);
	/* prot differs: new op */
	CHECK(!umq_push(&q, UMQ_OP_MAP, 0x13000, 0x901000, P, 1));
	CHECK(q.n == 3);
	/* unmaps coalesce on va only; pa/prot are cleared */
	CHECK(!umq_push(&q, UMQ_OP_UNMAP, 0x20000, 0x1234000, P, 7));
	CHECK(!umq_push(&q, UMQ_OP_UNMAP, 0x21000, 0x9999000, P, 5));
	CHECK(q.n == 4 && q.ops[3].size == 2 * P && q.ops[3].pa == 0 && q.ops[3].prot == 0);
	/* protect: same prot + contiguous merges, different prot does not */
	CHECK(!umq_push(&q, UMQ_OP_PROTECT, 0x30000, 0x5000, P, 1));
	CHECK(!umq_push(&q, UMQ_OP_PROTECT, 0x31000, 0, P, 1));
	CHECK(!umq_push(&q, UMQ_OP_PROTECT, 0x32000, 0, P, 3));
	CHECK(q.n == 6 && q.ops[4].size == 2 * P && q.ops[4].pa == 0);
	/* k122u: an unmap drops the unsent plain maps at the queue's end that lie inside its range */
	{
		static struct umq r;
		umq_reset(&r);
		r.mapdrop = 0;
		CHECK(!umq_push(&r, UMQ_OP_PROTECT, 0x70000, 0, P, 1));
		CHECK(!umq_push(&r, UMQ_OP_MAP, 0x80000, 0xa85000000ull, 4 * P, 1));
		CHECK(!umq_push(&r, UMQ_OP_UNMAP, 0x80000, 0, 4 * P, 0));          /* the k119 pair */
		CHECK(r.n == 2 && r.ops[1].op == UMQ_OP_UNMAP && r.ops[1].size == 4 * P && r.mapdrop == 1);
		CHECK(!umq_push(&r, UMQ_OP_MAP, 0x90000, 0x100000, P, 3));
		CHECK(!umq_push(&r, UMQ_OP_MAP, 0x92000, 0x300000, P, 3));
		CHECK(!umq_push(&r, UMQ_OP_UNMAP, 0x90000, 0, 4 * P, 0));          /* two maps inside: both go */
		CHECK(r.n == 3 && r.ops[2].op == UMQ_OP_UNMAP && r.ops[2].va == 0x90000 && r.mapdrop == 3);
		/* k122z5: maps and protects with any flags, anywhere in the queue; partial overlaps cut or split */
		CHECK(!umq_push(&r, UMQ_OP_MAP, 0xa0000, 0x400000, 2 * P, 3));
		CHECK(!umq_push(&r, UMQ_OP_UNMAP, 0xa1000, 0, P, 0));              /* overlaps the map's tail: cut */
		CHECK(r.n == 5 && r.ops[3].op == UMQ_OP_MAP && r.ops[3].va == 0xa0000 && r.ops[3].size == P &&
		    r.ops[3].pa == 0x400000 && r.mapdrop == 4);
		CHECK(!umq_push(&r, UMQ_OP_MAP, 0xa8000, 0x480000, 2 * P, 3));
		CHECK(!umq_push(&r, UMQ_OP_UNMAP, 0xa7000, 0, 2 * P, 0));          /* overlaps its head: keep the tail */
		CHECK(r.n == 7 && r.ops[5].va == 0xa9000 && r.ops[5].size == P && r.ops[5].pa == 0x481000 && r.mapdrop == 5);
		CHECK(!umq_push(&r, UMQ_OP_MAP | UMQ_OP_ADDITIVE, 0xb0000, 0x500000, 4 * P, 3));
		CHECK(!umq_push(&r, UMQ_OP_UNMAP, 0xb1000, 0, P, 0));              /* inside it: split */
		CHECK(r.n == 10 && r.ops[7].op == (UMQ_OP_MAP | UMQ_OP_ADDITIVE) && r.ops[7].va == 0xb0000 &&
		    r.ops[7].size == P && r.ops[7].pa == 0x500000 && r.ops[8].op == (UMQ_OP_MAP | UMQ_OP_ADDITIVE) &&
		    r.ops[8].va == 0xb2000 && r.ops[8].size == 2 * P && r.ops[8].pa == 0x502000 && r.ops[8].prot == 3 &&
		    r.ops[9].op == UMQ_OP_UNMAP && r.mapdrop == 6);
		CHECK(!umq_push(&r, UMQ_OP_MAP | UMQ_OP_ADDITIVE, 0xc0000, 0x600000, P, 3));
		CHECK(!umq_push(&r, UMQ_OP_PROTECT, 0xd0000, 0, P, 1));
		CHECK(!umq_push(&r, UMQ_OP_UNMAP, 0xc0000, 0, P, 0));              /* additive, not at the end: erased */
		CHECK(r.n == 12 && r.ops[10].op == UMQ_OP_PROTECT && r.ops[10].va == 0xd0000 && r.ops[11].op == UMQ_OP_UNMAP &&
		    r.mapdrop == 7);
		CHECK(!umq_push(&r, UMQ_OP_PROTECT | UMQ_OP_ADDITIVE, 0xe0000, 0, P, 3));
		CHECK(!umq_push(&r, UMQ_OP_UNMAP, 0xe0000, 0, P, 0));              /* a protect inside: erased */
		CHECK(r.n == 13 && r.ops[12].op == UMQ_OP_UNMAP && r.ops[12].va == 0xe0000 && r.mapdrop == 8);
		/* runtime g9d-lt-p9-2 (prom9, k122u): op[0] 257 va 0x108e52000 pa 0xa68200000 size 0xf000, op[1] unmap */
		CHECK(!umq_push(&r, UMQ_OP_MAP | UMQ_OP_ADDITIVE, 0x108e52000ull, 0xa68200000ull, 0xf000, 1));
		CHECK(!umq_push(&r, UMQ_OP_UNMAP, 0x108e52000ull, 0, 0xf000, 0));
		CHECK(r.n == 14 && r.ops[13].op == UMQ_OP_UNMAP && r.ops[13].va == 0x108e52000ull && r.mapdrop == 9);
		for (uint32_t i = 0; i < r.n; i++) {
			CHECK(!(r.ops[i].va < 0x108e61000ull && r.ops[i].va + r.ops[i].size > 0x108e52000ull) ||
			    r.ops[i].op == UMQ_OP_UNMAP);
		}
		/* k122y2 lt2 (prom8.1 bak9): op[0] 1 va 0x10ce7c000 pa 0xa98c00000 size 0x2000, op[1] unmap same: a 2-page map,
		   then the unmap page by page (the first overlaps only its head, the second merges into the first unmap) */
		{
			static struct umq u;
			umq_reset(&u);
			CHECK(!umq_push(&u, UMQ_OP_MAP, 0x10ce7c000ull, 0xa98c00000ull, P, 1));
			CHECK(!umq_push(&u, UMQ_OP_MAP, 0x10ce7d000ull, 0xa98c01000ull, P, 1));   /* merges: one 2-page map */
			CHECK(u.n == 1 && u.ops[0].size == 2 * P);
			CHECK(!umq_push(&u, UMQ_OP_UNMAP, 0x10ce7c000ull, 0, P, 0));
			CHECK(u.n == 2 && u.ops[0].va == 0x10ce7d000ull && u.ops[0].pa == 0xa98c01000ull && u.ops[0].size == P);
			CHECK(!umq_push(&u, UMQ_OP_UNMAP, 0x10ce7d000ull, 0, P, 0));
			CHECK(u.n == 1 && u.ops[0].op == UMQ_OP_UNMAP && u.ops[0].va == 0x10ce7c000ull && u.ops[0].size == 2 * P);
		}
		CHECK(!umq_push(&r, UMQ_OP_UNMAP, 0x80000, 0, 4 * P, 0));          /* queued unmaps are kept */
		CHECK(r.n == 15 && r.ops[1].op == UMQ_OP_UNMAP && r.ops[1].va == 0x80000 && r.mapdrop == 9);
		r.n = 0;
		CHECK(!umq_push(&r, UMQ_OP_UNMAP, 0xe0000, 0, P, 0));              /* empty queue */
		CHECK(r.n == 1);
		/* outside every queued map (lo/hi): nothing touched */
		umq_reset(&r);
		CHECK(!umq_push(&r, UMQ_OP_MAP, 0x1000000, 0x700000, P, 3));
		CHECK(!umq_push(&r, UMQ_OP_UNMAP, 0x2000000, 0, P, 0));
		CHECK(r.n == 2 && r.ops[0].op == UMQ_OP_MAP && r.ops[0].size == P && r.mapdrop == 9);
		CHECK(r.lo == 0x1000000 && r.hi == 0x1001000);
		/* a split needs room for the extra op and the unmap: without it the map is left as is */
		umq_reset(&r);
		CHECK(!umq_push(&r, UMQ_OP_MAP, 0x3000000, 0x800000, 4 * P, 3));
		for (uint32_t i = 0; r.n < UMQ_MAX - 1; i++) {
			CHECK(!umq_push(&r, UMQ_OP_PROTECT, 0x4000000 + i * 2 * P, 0, P, 1));
		}
		CHECK(umq_push(&r, UMQ_OP_UNMAP, 0x3001000, 0, P, 0));              /* full now: the caller flushes */
		CHECK(r.n == UMQ_MAX && r.ops[0].size == 4 * P && r.ops[UMQ_MAX - 1].op == UMQ_OP_UNMAP && r.mapdrop == 9);
		/* with room: split, and the cut ops still merge-check against the new tail correctly */
		umq_reset(&r);
		CHECK(!umq_push(&r, UMQ_OP_MAP, 0x3000000, 0x800000, 4 * P, 3));
		CHECK(!umq_push(&r, UMQ_OP_UNMAP, 0x3001000, 0, 2 * P, 0));
		CHECK(r.n == 3 && r.ops[0].size == P && r.ops[1].va == 0x3003000 && r.ops[1].size == P &&
		    r.ops[1].pa == 0x803000 && r.ops[2].op == UMQ_OP_UNMAP && r.ops[2].size == 2 * P && r.mapdrop == 10);
	}
	/* op order is preserved: map after unmap of the same va never merges backwards */
	CHECK(!umq_push(&q, UMQ_OP_UNMAP, 0x40000, 0, P, 0));
	CHECK(!umq_push(&q, UMQ_OP_MAP, 0x40000, 0x300000, P, 3));
	CHECK(q.n == 8 && q.ops[6].op == UMQ_OP_UNMAP && q.ops[7].op == UMQ_OP_MAP);
	/* P-AS1b: an additive map keeps its pa, merges with additive maps only, and never into a plain one */
	CHECK(!umq_push(&q, UMQ_OP_MAP | UMQ_OP_ADDITIVE, 0x41000, 0x301000, P, 3));
	CHECK(q.n == 9 && q.ops[8].pa == 0x301000 && q.ops[8].op == (UMQ_OP_MAP | UMQ_OP_ADDITIVE));
	CHECK(!umq_push(&q, UMQ_OP_MAP | UMQ_OP_ADDITIVE, 0x42000, 0x302000, P, 3));
	CHECK(q.n == 9 && q.ops[8].size == 2 * P);
	CHECK(!umq_push(&q, UMQ_OP_MAP, 0x43000, 0x303000, P, 3));
	CHECK(q.n == 10);
	/* an additive protect clears pa like a plain one, and does not merge with it */
	CHECK(!umq_push(&q, UMQ_OP_PROTECT | UMQ_OP_ADDITIVE, 0x50000, 0x7000, P, 3));
	CHECK(!umq_push(&q, UMQ_OP_PROTECT, 0x51000, 0, P, 3));
	CHECK(q.n == 12 && q.ops[10].pa == 0 && (q.ops[10].op & UMQ_OP_MASK) == UMQ_OP_PROTECT);

	/* full signal exactly at UMQ_MAX ops */
	umq_reset(&q);
	full = false;
	for (unsigned i = 0; i < UMQ_MAX; i++) {
		full = umq_push(&q, UMQ_OP_MAP, 0x100000 + i * 2 * P, 0x500000 + i * 2 * P, P, 3);
		CHECK(full == (i == UMQ_MAX - 1));
	}
	CHECK(q.n == UMQ_MAX);
	/* a merge into the last op of a full queue still reports full */
	CHECK(umq_push(&q, UMQ_OP_MAP, 0x100000 + (UMQ_MAX - 1) * 2 * P + P, 0x500000 + (UMQ_MAX - 1) * 2 * P + P, P, 3));
	CHECK(q.n == UMQ_MAX);
}

/* many fragments (k39 "too many nested fragments"): 256 holes in one range, plus the per-subord filter */
static void
test_nest_many(void)
{
	static struct umnest_range r[600];
	uint32_t n = 0;
	int a = 1, b = 2;
	const uint64_t M2 = 0x200000, base = 0x7ff800000000ull;

	CHECK(umnest_add(r, &n, 600, base, base + 512 * M2, &a) == 0);
	CHECK(umnest_add(r, &n, 600, 0x1000000, 0x1000000 + 4 * M2, &b) == 0);
	for (uint64_t i = 1; i < 512; i += 2) {
		CHECK(umnest_remove(r, &n, 600, base + i * M2, base + (i + 1) * M2) == 1);
	}
	CHECK(n == 257);
	for (uint64_t i = 0; i < 512; i++) {
		int k = umnest_find(r, n, base + i * M2 + 0x1000);
		CHECK((k >= 0) == ((i & 1) == 0));
	}
	/* full table: the next split fails and changes nothing */
	CHECK(umnest_remove(r, &n, 257, base + 2 * M2 + 0x100000 - 0x100000 / 2, base + 2 * M2 + 0x100000) == -1);
	/* the subord filter leaves other subords alone */
	CHECK(umnest_remove_sub(r, &n, 600, 0, ~0ull, &b) == 1 && n == 256);
	CHECK(umnest_find(r, n, 0x1000000) == -1 && umnest_find(r, n, base) >= 0);
	CHECK(umnest_remove_sub(r, &n, 600, 0, ~0ull, &b) == 0 && n == 256);
	CHECK(umnest_remove_sub(r, &n, 600, 0, ~0ull, &a) == 256 && n == 0);
}

static void
test_nest(void)
{
	struct umnest_range r[4];
	uint32_t n = 0;
	int a = 1, b = 2;
	const uint64_t M2 = 0x200000;

	CHECK(umnest_add(r, &n, 4, 0x7ff800000000ull, 0x7ff800000000ull + 64 * M2, &a) == 0);
	CHECK(umnest_add(r, &n, 4, 0x7ff800000000ull + 32 * M2, 0x7ff800000000ull + 80 * M2, &b) == -1); /* overlap */
	CHECK(umnest_add(r, &n, 4, 0x10, 0x10, &b) == -1);                                              /* empty */
	CHECK(umnest_add(r, &n, 4, 0x1000000, 0x1000000 + M2, &b) == 0);
	CHECK(n == 2);
	CHECK(umnest_find(r, n, 0x7ff800000000ull) == 0);
	CHECK(umnest_find(r, n, 0x7ff800000000ull + 64 * M2 - 1) == 0);
	CHECK(umnest_find(r, n, 0x7ff800000000ull + 64 * M2) == -1);
	CHECK(umnest_find(r, n, 0x1000000 + 5) == 1 && r[1].subord == &b);

	/* split the big range: hole of 2 MiB in the middle */
	uint64_t s = 0x7ff800000000ull + 10 * M2;
	CHECK(umnest_remove(r, &n, 4, s, s + M2) == 1);
	CHECK(n == 3);
	CHECK(umnest_find(r, n, s) == -1);
	CHECK(umnest_find(r, n, s - 1) >= 0 && umnest_find(r, n, s + M2) >= 0);
	CHECK(r[umnest_find(r, n, s + M2)].subord == &a);
	/* trim front and back */
	CHECK(umnest_remove(r, &n, 4, 0x7ff800000000ull, 0x7ff800000000ull + M2) == 1);
	CHECK(umnest_find(r, n, 0x7ff800000000ull) == -1 && umnest_find(r, n, 0x7ff800000000ull + M2) >= 0);
	CHECK(umnest_remove(r, &n, 4, 0x7ff800000000ull + 63 * M2, 0x7ff800000000ull + 70 * M2) == 1);
	CHECK(umnest_find(r, n, 0x7ff800000000ull + 63 * M2) == -1 && umnest_find(r, n, 0x7ff800000000ull + 62 * M2) >= 0);
	/* drop fully covered */
	CHECK(umnest_remove(r, &n, 4, 0, 0x2000000) == 1);
	CHECK(n == 2 && umnest_find(r, n, 0x1000000) == -1);
	/* a split that needs a slot when full fails and changes nothing */
	CHECK(umnest_add(r, &n, 4, 0x4000000, 0x4000000 + 4 * M2, &b) == 0);
	CHECK(umnest_add(r, &n, 4, 0x9000000, 0x9000000 + 4 * M2, &b) == 0);
	CHECK(n == 4);
	struct umnest_range before[4];
	memcpy(before, r, sizeof(before));
	CHECK(umnest_remove(r, &n, 4, 0x4000000 + M2, 0x4000000 + 2 * M2) == -1);
	CHECK(n == 4 && memcmp(before, r, sizeof(before)) == 0);
	/* removing an untouched range */
	CHECK(umnest_remove(r, &n, 4, 0x100, 0x200) == 0);
	/* remove everything */
	CHECK(umnest_remove(r, &n, 4, 0, ~0ull) == 4 && n == 0);
}

static void
test_layout(void)
{
	struct umk_layout l;
	const uint64_t G = 1ull << 30, M2 = 2ull << 20;

	/* current window, patched VM_MIN_KERNEL_AND_KEXT_ADDRESS == window base: no basement */
	umk_layout_compute(&l, UM_KIMAGE_BASE, UM_KWIN_END, UM_KIMAGE_BASE, UM_KIMAGE_BASE, 0x1653000, M2);
	CHECK(l.basement_size == 0);
	CHECK(l.heap_hint == UM_KIMAGE_BASE + 0x1800000);
	CHECK(l.heap_size_max == UM_KWIN_END - l.heap_hint && (l.heap_size_max & (M2 - 1)) == 0);
	/* P-M5: the host window starts exactly at the 2 GiB kext basement below the image */
	CHECK(UM_KWIN_BASE == UM_KIMAGE_BASE - 2 * G);
	/* stock relation VM_MIN_KERNEL_AND_KEXT = VM_MIN_KERNEL - 2 GiB: 2 GiB basement below the image */
	umk_layout_compute(&l, UM_KIMAGE_BASE - 2 * G, UM_KWIN_END, UM_KIMAGE_BASE - 2 * G, UM_KIMAGE_BASE, 0x1653000, M2);
	CHECK(l.basement_start == UM_KIMAGE_BASE - 2 * G && l.basement_size == 2 * G);
	CHECK(l.heap_hint == UM_KIMAGE_BASE + 0x1800000);
	/* window smaller than the image: no heap */
	umk_layout_compute(&l, UM_KIMAGE_BASE, UM_KIMAGE_BASE + 0x1000000, UM_KIMAGE_BASE, UM_KIMAGE_BASE, 0x1653000, M2);
	CHECK(l.heap_size_max == 0);
}

/* P-G1 native ranges (umnr_*): a page-level model of the host AS checks every op sequence */
#define NR_PAGES 64
static uint32_t nr_host[NR_PAGES];      /* 0 unmapped, else prot | 0x100 */
static uint64_t nr_hostpa[NR_PAGES];
static int nr_bad;

static void
nr_op(void *ctx, uint32_t op, uint64_t va, uint64_t pa, uint64_t size, uint32_t prot)
{
	(void)ctx;
	for (uint64_t o = 0; o < size; o += P) {
		uint64_t i = (va + o) / P;
		if (i >= NR_PAGES) {
			nr_bad++;
			continue;
		}
		if (op == UMQ_OP_MAP) {
			nr_host[i] = prot | 0x100;
			nr_hostpa[i] = pa + o;
		} else if (op == UMQ_OP_UNMAP) {
			nr_host[i] = 0;
		} else {
			if (nr_host[i] == 0) {
				nr_bad++;       /* host mprotect of a hole fails */
			}
			nr_host[i] = prot | 0x100;
		}
	}
}

/* the set matches the host model: sorted, disjoint, no holes, pa continuous, and nothing mapped outside it */
static bool
nr_consistent(const struct umnr_set *s)
{
	uint32_t want[NR_PAGES] = { 0 };
	uint64_t wpa[NR_PAGES] = { 0 };
	uint32_t nh = 0;
	for (uint32_t k = 0; k < s->n; k++) {
		const struct umnr *r = &s->r[k];
		nh += (r->flags & UMNR_HOSTED) != 0;
		if (r->va >= r->end || (k > 0 && s->r[k - 1].end > r->va)) {
			return false;
		}
		for (uint64_t v = r->va; v < r->end; v += P) {
			want[v / P] = r->hw | 0x100;
			wpa[v / P] = r->pa + (v - r->va);
		}
	}
	for (int i = 0; i < NR_PAGES; i++) {
		if (want[i] != nr_host[i] || (want[i] != 0 && wpa[i] != nr_hostpa[i])) {
			return false;
		}
	}
	return nr_bad == 0 && nh == s->nh;     /* the count of host-owned ranges follows every insert and drop */
}

static void
test_nrange(void)
{
	static struct umnr buf[4];
	struct umnr_set s = { .n = 0, .cap = 4, .r = buf };
	uint64_t st[4] = { 0 };
	const uint64_t PA = 0x40000000ull;

	memset(nr_host, 0, sizeof(nr_host));
	CHECK(umnr_add(&s, 8 * P, 40 * P, PA, 3, nr_op, NULL, st) == 0);
	CHECK(s.n == 1 && nr_consistent(&s));
	CHECK(umnr_add(&s, 30 * P, 50 * P, PA, 3, nr_op, NULL, st) == -1);     /* overlap */
	/* leaf takes page 20: split */
	umnr_clip(&s, 20 * P, 21 * P, nr_op, NULL, st);
	CHECK(s.n == 2 && nr_consistent(&s) && s.r[1].pa == PA + 13 * P);
	/* protect [10, 30) read-only: [8,10) rw [10,20) r | [21,30) r [30,40) rw */
	umnr_protect(&s, 10 * P, 30 * P, 1, nr_op, NULL, st);
	CHECK(s.n == 4 && nr_consistent(&s));
	CHECK(s.r[0].hw == 3 && s.r[1].hw == 1 && s.r[2].hw == 1 && s.r[3].hw == 3);
	/* full: a split now drops the right piece */
	umnr_clip(&s, 32 * P, 33 * P, nr_op, NULL, st);
	CHECK(s.n == 4 && st[3] == 1 && nr_consistent(&s) && s.r[3].end == 32 * P);
	/* protect inside a full set: the middle is dropped (no room for the split) */
	umnr_protect(&s, 9 * P, 10 * P, 1, nr_op, NULL, st);
	CHECK(nr_consistent(&s) && st[3] >= 2);
	/* remove a span over several ranges, then everything */
	umnr_clip(&s, 15 * P, 31 * P, nr_op, NULL, st);
	CHECK(nr_consistent(&s));
	umnr_clip(&s, 0, ~0ull & ~(P - 1), nr_op, NULL, st);
	CHECK(s.n == 0 && nr_consistent(&s));
	/* protect to nothing clips; protect that changes nothing pushes nothing */
	CHECK(umnr_add(&s, 0, 16 * P, PA, 1, nr_op, NULL, st) == 0);
	umnr_protect(&s, 0, 16 * P, 1 | 4, nr_op, NULL, st);
	CHECK(s.n == 1 && nr_consistent(&s));
	umnr_protect(&s, 4 * P, 8 * P, 0, nr_op, NULL, st);
	CHECK(s.n == 2 && nr_consistent(&s));
	/* replay onto an empty host gives the same picture */
	memset(nr_host, 0, sizeof(nr_host));
	umnr_replay(&s, nr_op, NULL);
	CHECK(nr_consistent(&s));
	/* pseudo-random clip/protect sequences on a larger array */
	static struct umnr big[64];
	uint32_t seed = 12345;
	for (int round = 0; round < 200; round++) {
		struct umnr_set t = { .n = 0, .cap = (uint32_t)(2 + round % 7), .r = big };
		memset(nr_host, 0, sizeof(nr_host));
		CHECK(umnr_add(&t, 0, NR_PAGES * P, PA, 7, nr_op, NULL, st) == 0);
		for (int k = 0; k < 30; k++) {
			seed = seed * 1103515245u + 12345u;
			uint64_t a = (seed >> 8) % NR_PAGES, b = a + 1 + (seed >> 20) % 8;
			if (b > NR_PAGES) {
				b = NR_PAGES;
			}
			if ((seed >> 4) & 1) {
				umnr_clip(&t, a * P, b * P, nr_op, NULL, st);
			} else {
				umnr_protect(&t, a * P, b * P, (seed >> 12) & 7, nr_op, NULL, st);
			}
			if (!nr_consistent(&t)) {
				CHECK(!"nrange random sequence consistent");
				break;
			}
		}
	}
}

/*
 * Host-owned ranges next to native ones: a page model of which data must still exist. A host-owned page may lose its host
 * mapping only in a delete or a take; every other sequence keeps it, whatever the room; rights only go down.
 */
static void
test_hosted(void)
{
	static struct umnr big[64];
	const uint64_t PA = 0x40000000ull, HPA = 1ull << 51;
	uint32_t seed = 4711;
	uint64_t splits = 0, lowall = 0, refused = 0, st[UMNR_ST] = { 0 };

	for (int round = 0; round < 4000; round++) {
		struct umnr_set t = { .n = 0, .cap = (uint32_t)(3 + round % 9), .r = big };
		bool own[NR_PAGES] = { false };
		memset(nr_host, 0, sizeof(nr_host));
		/* native [0, 16), host-owned [16, 40), native [40, 64) */
		CHECK(umnr_add(&t, 0, 16 * P, PA, 7, nr_op, NULL, st) == 0);
		CHECK(umnr_add_fl(&t, 16 * P, 40 * P, HPA + 5 * P, 3, UMNR_HOSTED, nr_op, NULL, st) == 0);
		CHECK(umnr_add(&t, 40 * P, 64 * P, PA + 40 * P, 7, nr_op, NULL, st) == 0);
		for (int i = 16; i < 40; i++) {
			own[i] = true;
		}
		for (int k = 0; k < 40; k++) {
			uint32_t before[NR_PAGES], n0 = t.n;
			memcpy(before, nr_host, sizeof(before));
			seed = seed * 1103515245u + 12345u;
			uint64_t a = (seed >> 8) % NR_PAGES, b = a + 1 + (seed >> 20) % 12;
			b = b > NR_PAGES ? NR_PAGES : b;
			uint32_t what = (seed >> 4) % 5;
			if (what == 0) {                        /* a real unmap */
				if (umnr_hneed(&t, a * P, b * P) && t.n >= t.cap) {
					CHECK(!umnr_clip2(&t, a * P, b * P, true, nr_op, NULL, st));
					CHECK(t.n == n0 && memcmp(before, nr_host, sizeof(before)) == 0);
					refused++;
				} else {
					CHECK(umnr_clip2(&t, a * P, b * P, true, nr_op, NULL, st));
					for (uint64_t i = a; i < b; i++) {
						own[i] = false;
						CHECK(nr_host[i] == 0);
					}
				}
			} else if (what == 1) {                 /* remove without the delete signal */
				umnr_clip(&t, a * P, b * P, nr_op, NULL, st);
				for (uint64_t i = a; i < b; i++) {
					CHECK(nr_host[i] == (own[i] ? 0x100 : 0));
				}
			} else if (what == 2) {                 /* take: one piece, no host op from the table */
				uint32_t i = umnr_first(&t, a * P);
				if (i < t.n && (t.r[i].flags & UMNR_HOSTED) && t.r[i].va <= a * P) {
					uint64_t e = t.r[i].end < b * P ? t.r[i].end : b * P;
					bool full = umnr_hneed(&t, a * P, e) && t.n >= t.cap;
					CHECK(umnr_hcut(&t, i, a * P, e) == !full);
					CHECK(memcmp(before, nr_host, sizeof(before)) == 0);
					for (uint64_t v = a; !full && v < e / P; v++) {
						own[v] = false;
						nr_host[v] = 0;         /* the host moved it away */
					}
					refused += full;
				}
			} else {
				umnr_protect(&t, a * P, b * P, (seed >> 12) & 3, nr_op, NULL, st);
			}
			for (int i = 0; i < NR_PAGES; i++) {
				if (own[i]) {
					CHECK(nr_host[i] != 0);         /* the data is still there */
					CHECK((nr_host[i] & ~before[i]) == 0);     /* never more rights */
					CHECK(nr_hostpa[i] == HPA + 5 * P + (uint64_t)(i - 16) * P);
					CHECK(umnr_hosted_in(&t, (uint64_t)i * P, (uint64_t)(i + 1) * P) != NULL);
				} else {
					CHECK(umnr_hosted_in(&t, (uint64_t)i * P, (uint64_t)(i + 1) * P) == NULL);
				}
			}
			if (!nr_consistent(&t)) {
				CHECK(!"hosted random sequence consistent");
				return;
			}
			if (fails > 20) {
				return;
			}
		}
	}
	splits = st[2];
	lowall = st[6];
	/* the interesting cases did occur */
	CHECK(splits > 100 && lowall > 100 && refused > 100 && st[4] > 100 && st[5] > 100);
	printf("hosted: deleted %llu kept %llu splits %llu whole-range %llu refused %llu\n", (unsigned long long)st[4],
	    (unsigned long long)st[5], (unsigned long long)splits, (unsigned long long)lowall, (unsigned long long)refused);
}

int
main(void)
{
	test_queue();
	test_nrange();
	test_hosted();
	test_nest();
	test_nest_many();
	test_layout();
	if (fails) {
		printf("test_pmap_x86: %d FAILED\n", fails);
		return 1;
	}
	printf("test_pmap_x86: all passed\n");
	return 0;
}
