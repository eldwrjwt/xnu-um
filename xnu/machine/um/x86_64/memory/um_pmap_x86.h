/*
 * xnu-um x86_64 pmap: pure helper logic (no XNU or host dependencies), shared by um_pmap.c and
 * tests/test_pmap_x86.c.
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 *
 *  - umq: per-pmap queue of host address-space operations (struct um_as_op, hostops.h) sent with
 *    one ops->as_batch round trip. Adjacent compatible operations are coalesced so that e.g. a
 *    pmap_remove of N contiguous pages costs one munmap.
 *  - umnest: the nested ranges of a "grand" pmap (pmap_nest / pmap_unnest), with range splitting
 *    for partial unnests.
 *  - umk_layout: kernel virtual address layout inside the host kernel window.
 */
#ifndef _UM_PMAP_X86_H_
#define _UM_PMAP_X86_H_

#include <stdint.h>
#include <stdbool.h>

/* ---------------- host AS op queue ---------------- */
#define UMQ_OP_MAP     1u
#define UMQ_OP_UNMAP   2u
#define UMQ_OP_PROTECT 3u
#define UMQ_OP_MASK    0xffu   /* == UM_AS_OP_MASK: the op number; bits above are flags */
#define UMQ_OP_ORIG    0x200u  /* == UM_AS_OP_ORIG: this process keeps the original library pages */
#define UMQ_OP_ADDITIVE 0x100u /* == UM_AS_OP_ADDITIVE: the op tears nothing down */
#define UMQ_OP_COPY    0x400u  /* == UM_AS_OP_COPY: a protect of a mapping that a fault brings back */
#define UMQ_MAX        64u   /* the host mailbox takes up to 72 ops per round trip */

struct umq_op {                    /* == struct um_as_op (hostops.h) */
	uint32_t op;
	uint32_t prot;
	uint64_t va, pa, size;
};

struct umq {
	uint32_t      n;
	uint32_t      mapdrop;      /* unsent map/protect ops an unmap erased, cut or split (cumulative) */
	uint64_t      lo, hi;       /* [lo, hi) covers every queued map/protect (grows; restarts when pushed empty) */
	struct umq_op ops[UMQ_MAX];
};

/*
 * An unmap of [va, end) is about to be queued: erase what the queue would map or protect in that range first. None
 * of it was sent, and the unmap erases it anyway, so the host ends in the same state. Such a map can name a DAX
 * window extent the host has already taken back (pv entry gone, so um_dax_relscan does not flush this queue), and
 * the host then fails as_batch with EINVAL on (MAP, UNMAP) of the same va at teardown. Erasing only plain maps at
 * the queue's end is not enough: with additive ops nearly every first map of a page is MAP | ADDITIVE. So every map
 * or protect, with any flags:
 *   inside [va, end): removed;  overlapping one end: cut to the part outside;  covering it on both sides: split in
 *   two (head in place, tail right after it, pa advanced), if the queue has room for the extra op and the unmap.
 * Unmaps are kept. Ops outside the range are skipped, not stopped at: reordering ops on disjoint ranges is
 * harmless. Additive ops stay additive on what is left (still no host mapping there before). lo/hi make the usual
 * case (no queued map or protect near the unmap) one compare.
 */
static inline void
umq_erase(struct umq *q, uint64_t va, uint64_t end)
{
	if (va >= q->hi || end <= q->lo) {
		return;
	}
	for (uint32_t i = q->n; i-- > 0;) {
		struct umq_op *m = &q->ops[i];
		uint32_t k = m->op & UMQ_OP_MASK;
		uint64_t ms = m->va, me = m->va + m->size;

		if (k == UMQ_OP_UNMAP || me <= va || ms >= end) {
			continue;
		}
		if (ms >= va && me <= end) {
			__builtin_memmove(m, m + 1, (size_t)(q->n - i - 1) * sizeof(*m));
			q->n--;
		} else if (ms < va && me > end) {
			if (q->n + 2 > UMQ_MAX) {
				continue;               /* no room to split: left as is (never seen; the old behaviour) */
			}
			__builtin_memmove(m + 2, m + 1, (size_t)(q->n - i - 1) * sizeof(*m));
			m[1] = m[0];
			m[0].size = va - ms;
			m[1].va = end;
			m[1].size = me - end;
			if (k == UMQ_OP_MAP) {
				m[1].pa += end - ms;
			}
			q->n++;
		} else if (ms < va) {
			m->size = va - ms;              /* keep the head */
		} else {
			uint64_t d = end - ms;          /* keep the tail */
			m->va += d;
			m->size -= d;
			if (k == UMQ_OP_MAP) {
				m->pa += d;
			}
		}
		q->mapdrop++;
	}
}

/*
 * Append (op, va, pa, size, prot); merge with the last queued op when it continues it:
 *   map:     same prot, va and pa both contiguous
 *   unmap:   va contiguous
 *   protect: same prot, va contiguous
 * An unmap first erases the queued maps and protects of its range (umq_erase).
 * Returns true when the queue is full after the append (the caller must flush before the next push).
 */
static inline bool
umq_push(struct umq *q, uint32_t op, uint64_t va, uint64_t pa, uint64_t size, uint32_t prot)
{
	if ((op & UMQ_OP_MASK) != UMQ_OP_MAP) {
		pa = 0;
	}
	if ((op & UMQ_OP_MASK) == UMQ_OP_UNMAP) {
		prot = 0;
		umq_erase(q, va, va + size);
	} else if (q->n == 0) {
		q->lo = va;                     /* empty queue: nothing else to cover */
		q->hi = va + size;
	} else {
		q->lo = va < q->lo ? va : q->lo;
		q->hi = va + size > q->hi ? va + size : q->hi;
	}
	if (q->n > 0) {
		struct umq_op *l = &q->ops[q->n - 1];
		if (l->op == op && l->prot == prot && l->va + l->size == va &&
		    ((op & UMQ_OP_MASK) != UMQ_OP_MAP || l->pa + l->size == pa)) {
			l->size += size;
			return q->n >= UMQ_MAX;
		}
	}
	struct umq_op *o = &q->ops[q->n++];
	o->op = op;
	o->prot = prot;
	o->va = va;
	o->pa = pa;
	o->size = size;
	return q->n >= UMQ_MAX;
}

static inline void
umq_reset(struct umq *q)
{
	q->n = 0;
}

/* ---------------- nested ranges of a grand pmap ---------------- */
struct umnest_range {
	uint64_t start, end;      /* [start, end) in the grand (== subord VA, x86 nests at identical VAs) */
	void    *subord;          /* opaque */
};

/* index of the range containing va, or -1 */
static inline int
umnest_find(const struct umnest_range *r, uint32_t n, uint64_t va)
{
	for (uint32_t i = 0; i < n; i++) {
		if (va >= r[i].start && va < r[i].end) {
			return (int)i;
		}
	}
	return -1;
}

/* true if [s, e) intersects any range */
static inline bool
umnest_overlaps(const struct umnest_range *r, uint32_t n, uint64_t s, uint64_t e)
{
	for (uint32_t i = 0; i < n; i++) {
		if (s < r[i].end && r[i].start < e) {
			return true;
		}
	}
	return false;
}

/* add [s, e) -> subord. -1 if full or overlapping an existing range */
static inline int
umnest_add(struct umnest_range *r, uint32_t *n, uint32_t max, uint64_t s, uint64_t e, void *subord)
{
	if (s >= e || *n >= max || umnest_overlaps(r, *n, s, e)) {
		return -1;
	}
	r[*n].start = s;
	r[*n].end = e;
	r[*n].subord = subord;
	(*n)++;
	return 0;
}

/*
 * Remove [s, e) from every range of subord sub (NULL: of every range) (partial unnest): ranges inside are dropped,
 * ranges straddling an end are trimmed, a range strictly containing [s, e) is split in two. Returns -1 (and changes
 * nothing) if a split needs a slot and the array is full; else the number of ranges touched.
 */
static inline int
umnest_remove_sub(struct umnest_range *r, uint32_t *n, uint32_t max, uint64_t s, uint64_t e, const void *sub)
{
	int touched = 0;

	if (s >= e) {
		return 0;
	}
	for (uint32_t i = 0; i < *n; i++) {
		if ((sub == NULL || r[i].subord == sub) && r[i].start < s && r[i].end > e && *n >= max) {
			return -1;
		}
	}
	for (uint32_t i = 0; i < *n;) {
		struct umnest_range *x = &r[i];
		if (!(s < x->end && x->start < e) || (sub != NULL && x->subord != sub)) {
			i++;
			continue;
		}
		touched++;
		if (s <= x->start && e >= x->end) {                 /* fully covered: drop */
			r[i] = r[*n - 1];
			(*n)--;
			continue;
		}
		if (s > x->start && e < x->end) {                   /* hole in the middle: split */
			r[*n].start = e;
			r[*n].end = x->end;
			r[*n].subord = x->subord;
			(*n)++;
			x->end = s;
		} else if (s <= x->start) {                          /* trim the front */
			x->start = e;
		} else {                                             /* trim the back */
			x->end = s;
		}
		i++;
	}
	return touched;
}

static inline int
umnest_remove(struct umnest_range *r, uint32_t *n, uint32_t max, uint64_t s, uint64_t e)
{
	return umnest_remove_sub(r, n, max, s, e, NULL);
}

/* ---------------- kernel VA layout ----------------
 * The host reserves the window [win_base, win_end) and maps the kernel image at its link address
 * (image_va, image_size). XNU's kernel_map spans [min_kext, virtual_end): [min_kext, image_va) is
 * the x86 kext "basement" (kext_alloc_init places g_kext_map just below the 512 GiB-aligned base of
 * __TEXT), above the image everything comes from one big kmem_reserve.
 */
struct umk_layout {
	uint64_t basement_start, basement_size;  /* 0 size: no basement (min_kext == image base) */
	uint64_t heap_hint;                      /* lowest VA the heap reservation can start at */
	uint64_t heap_size_max;                  /* largest heap reservation that fits above the image */
};

static inline uint64_t
umk_round(uint64_t v, uint64_t a)
{
	return (v + a - 1) & ~(a - 1);
}

static inline void
umk_layout_compute(struct umk_layout *l, uint64_t win_base, uint64_t win_end, uint64_t min_kext,
    uint64_t image_va, uint64_t image_size, uint64_t align)
{
	l->basement_start = min_kext;
	l->basement_size = (min_kext < image_va) ? image_va - min_kext : 0;
	l->heap_hint = umk_round(image_va + image_size, align);
	if (l->heap_hint < win_base) {
		l->heap_hint = umk_round(win_base, align);
	}
	l->heap_size_max = (win_end > l->heap_hint) ? ((win_end - l->heap_hint) & ~(align - 1)) : 0;
}

/* ---------------- native ranges of a user pmap (um_native.c) ----------------
 * A sorted, disjoint array of page-aligned [va, end) -> pa host mappings in the native window. Every page of a range
 * is host-mapped at hw (no holes); the pmap clips a range before a leaf takes one of its pages. Host changes go to
 * op(ctx, UMQ_OP_*, va, pa, size, prot). When a split finds the array full, the cut-off piece is unmapped instead
 * (always safe: it faults back in through vm_fault) and st[3] counts it.
 * st: [0] added, [1] clips, [2] protect splits, [3] pieces dropped for lack of room.
 *
 * Host-owned ranges (UMNR_HOSTED): private anonymous memory of the pmap's own host process.
 * pa is a cookie, not memory, and the host mapping is the ONLY copy of the data, so such a piece is never unmapped to
 * save room or to drop rights: it only loses rights (hw may be 0: host PROT_NONE). Only umnr_clip2(del) and umnr_hcut
 * end it. With no room for a split, a protect lowers the whole range. st[] then needs UMNR_ST entries:
 * [4] pieces deleted (host unmap), [5] kept with no rights, [6] whole range lowered for lack of room.
 */
struct umnr {
	uint64_t va, end, pa;
	uint32_t hw, flags;
};
#define UMNR_HOSTED 1u
/* a mapping of a host file. Alone: shared, the file has the data, so such a piece is cut, lowered and dropped like a native one. With UMNR_HOSTED:
   private, a host-owned range in every way, but its untouched pages are the file's */
#define UMNR_FILE   2u
/* with UMNR_HOSTED: no page of it is there and it has no write right, so the program sees Linux's zero page and none can come: not charged. It never
   gets the write right: a write drops the piece, and the page is opened as any hole is */
#define UMNR_ZERO   256u
#define UMNR_ST     12u

struct umnr_set {
	uint32_t     n, cap;
	struct umnr *r;
	uint32_t     nh;                /* of the n, those with UMNR_HOSTED (umnr_insert and umnr_drop keep it; written under the lock, read as a hint) */
};

typedef void (*umnr_op_fn)(void *ctx, uint32_t op, uint64_t va, uint64_t pa, uint64_t size, uint32_t prot);

/* first range with end > va */
static inline uint32_t
umnr_first(const struct umnr_set *s, uint64_t va)
{
	uint32_t lo = 0, hi = s->n;
	while (lo < hi) {
		uint32_t m = (lo + hi) / 2;
		if (s->r[m].end <= va) {
			lo = m + 1;
		} else {
			hi = m;
		}
	}
	return lo;
}

static inline void
umnr_drop(struct umnr_set *s, uint32_t i)
{
	s->nh -= (s->r[i].flags & UMNR_HOSTED) != 0;
	for (uint32_t j = i; j + 1 < s->n; j++) {
		s->r[j] = s->r[j + 1];
	}
	s->n--;
}

/* insert r at index i if there is room; false (and nothing changed) otherwise */
static inline bool
umnr_insert(struct umnr_set *s, uint32_t i, const struct umnr *r)
{
	if (s->n >= s->cap) {
		return false;
	}
	for (uint32_t j = s->n; j > i; j--) {
		s->r[j] = s->r[j - 1];
	}
	s->r[i] = *r;
	s->n++;
	s->nh += (r->flags & UMNR_HOSTED) != 0;
	return true;
}

/* add [va, end) -> pa at hw: 0, -1 if it overlaps a range, -2 if the array is full */
static inline int
umnr_add_fl(struct umnr_set *s, uint64_t va, uint64_t end, uint64_t pa, uint32_t hw, uint32_t flags, umnr_op_fn op,
    void *ctx, uint64_t st[])
{
	struct umnr r = { .va = va, .end = end, .pa = pa, .hw = hw, .flags = flags };
	uint32_t i = umnr_first(s, va);

	if (i < s->n && s->r[i].va < end) {
		return -1;
	}
	if (!umnr_insert(s, i, &r)) {
		return -2;
	}
	op(ctx, UMQ_OP_MAP, va, pa, end - va, hw);
	st[0]++;
	return 0;
}

static inline int
umnr_add(struct umnr_set *s, uint64_t va, uint64_t end, uint64_t pa, uint32_t hw, umnr_op_fn op, void *ctx, uint64_t st[])
{
	return umnr_add_fl(s, va, end, pa, hw, 0, op, ctx, st);
}

/* the first host-owned range that meets [a, b), or NULL */
static inline const struct umnr *
umnr_hosted_in(const struct umnr_set *s, uint64_t a, uint64_t b)
{
	for (uint32_t i = umnr_first(s, a); i < s->n && s->r[i].va < b; i++) {
		if (s->r[i].flags & UMNR_HOSTED) {
			return &s->r[i];
		}
	}
	return NULL;
}

/* cutting [a, b) out of the host-owned ranges needs a free slot: it lies strictly inside one */
static inline bool
umnr_hneed(const struct umnr_set *s, uint64_t a, uint64_t b)
{
	const struct umnr *r = umnr_hosted_in(s, a, b);

	return r != NULL && r->va < a && b < r->end;
}

/* forget [a, b), which lies in host-owned range i; no host op. false (nothing changed): a split without room */
static inline bool
umnr_hcut(struct umnr_set *s, uint32_t i, uint64_t a, uint64_t b)
{
	struct umnr *r = &s->r[i];

	if (a == r->va && b == r->end) {
		umnr_drop(s, i);
	} else if (a == r->va) {
		r->pa += b - r->va;
		r->va = b;
	} else if (b == r->end) {
		r->end = a;
	} else {
		struct umnr t = *r;
		t.pa += b - t.va;
		t.va = b;
		if (!umnr_insert(s, i + 1, &t)) {
			return false;
		}
		s->r[i].end = a;
	}
	return true;
}

/* [a, b), which lies in host-owned range i, becomes a zero piece, one with a neighbour that is one already. The caller has room for two more */
static inline void
umnr_hzero(struct umnr_set *s, uint32_t i, uint64_t a, uint64_t b)
{
	struct umnr r = s->r[i], lo = r, hi = r;

	lo.end = a;
	hi.pa += b - r.va;
	hi.va = b;
	r.pa += a - r.va;
	r.va = a;
	r.end = b;
	r.flags |= UMNR_ZERO;
	s->r[i] = r;
	if (hi.end > hi.va) {
		(void)umnr_insert(s, i + 1, &hi);
	}
	if (lo.end > lo.va) {
		(void)umnr_insert(s, i, &lo);
		i++;
	}
	for (uint32_t k = i + 2; k-- > i;) {    /* with the next one, then with the one before */
		if (k == 0 || k >= s->n) {
			continue;
		}
		const struct umnr *const p = &s->r[k - 1], *const q = &s->r[k];
		if (p->end == q->va && p->pa + (p->end - p->va) == q->pa && p->hw == q->hw && p->flags == q->flags) {
			s->r[k - 1].end = q->end;
			umnr_drop(s, k);
		}
	}
}

/* lower [a, b), which lies in host-owned range i, to hw & mask; the whole range when there is no room to split it */
static inline void
umnr_hlower(struct umnr_set *s, uint32_t i, uint64_t a, uint64_t b, uint32_t mask, umnr_op_fn op, void *ctx, uint64_t st[])
{
	struct umnr r = s->r[i], lo = r, hi = r;
	uint32_t nh = r.hw & mask, need = (a > r.va) + (b < r.end);

	if (nh == r.hw) {
		return;
	}
	if (s->cap - s->n < need) {
		s->r[i].hw = nh;
		st[6]++;
		op(ctx, UMQ_OP_PROTECT, r.va, 0, r.end - r.va, nh);
		return;
	}
	lo.end = a;
	hi.pa += b - r.va;
	hi.va = b;
	r.pa += a - r.va;
	r.va = a;
	r.end = b;
	r.hw = nh;
	s->r[i] = r;
	if (hi.end > hi.va) {
		(void)umnr_insert(s, i + 1, &hi);
	}
	if (lo.end > lo.va) {
		(void)umnr_insert(s, i, &lo);
	}
	st[2] += need != 0;
	op(ctx, UMQ_OP_PROTECT, a, 0, b - a, nh);
}

/*
 * take [a, b) out of every range (host unmap of what was mapped). Host-owned pieces are unmapped only with del, else they
 * stay with no rights. false: a host-owned piece to delete needed a split and there was no room (umnr_hneed tells before).
 */
static inline bool
umnr_clip2(struct umnr_set *s, uint64_t a, uint64_t b, bool del, umnr_op_fn op, void *ctx, uint64_t st[])
{
	uint32_t i = umnr_first(s, a);

	while (i < s->n && s->r[i].va < b) {
		struct umnr *r = &s->r[i];
		uint64_t cs = r->va > a ? r->va : a, ce = r->end < b ? r->end : b;
		if (r->flags & UMNR_HOSTED) {
			if (!del) {
				st[5]++;
				umnr_hlower(s, i, cs, ce, 0, op, ctx, st);
			} else if (umnr_hcut(s, i, cs, ce)) {
				st[4]++;
				op(ctx, UMQ_OP_UNMAP, cs, 0, ce - cs, 0);
			} else {
				return false;
			}
			if (ce == b) {
				break;          /* the range can go on past b when it was not split */
			}
			i = umnr_first(s, ce);
			continue;
		}
		op(ctx, UMQ_OP_UNMAP, cs, 0, ce - cs, 0);
		st[1]++;
		if (cs == r->va && ce == r->end) {
			umnr_drop(s, i);
			continue;
		}
		if (cs == r->va) {
			r->pa += ce - r->va;
			r->va = ce;
			return true;            /* r now starts at b */
		}
		if (ce == r->end) {
			r->end = cs;
			i++;
			continue;
		}
		/* split: [r->va, cs) stays, [ce, r->end) becomes a new range */
		struct umnr t = *r;
		t.pa += ce - t.va;
		t.va = ce;
		r->end = cs;
		if (!umnr_insert(s, i + 1, &t)) {
			op(ctx, UMQ_OP_UNMAP, t.va, 0, t.end - t.va, 0);
			st[3]++;
		}
		return true;
	}
	return true;
}

static inline void
umnr_clip(struct umnr_set *s, uint64_t a, uint64_t b, umnr_op_fn op, void *ctx, uint64_t st[])
{
	(void)umnr_clip2(s, a, b, false, op, ctx, st);
}

/* lower the host protection of [a, b) to hw & mask */
static inline void
umnr_protect(struct umnr_set *s, uint64_t a, uint64_t b, uint32_t mask, umnr_op_fn op, void *ctx, uint64_t st[])
{
	uint32_t i = umnr_first(s, a);

	while (i < s->n && s->r[i].va < b) {
		struct umnr *r = &s->r[i];
		uint32_t nh = r->hw & mask;
		uint64_t cs = r->va > a ? r->va : a, ce = r->end < b ? r->end : b;
		if (nh == r->hw) {
			i++;
			continue;
		}
		if (r->flags & UMNR_HOSTED) {
			umnr_hlower(s, i, cs, ce, mask, op, ctx, st);
			if (ce == b) {
				break;          /* the range can go on past b when it was not split */
			}
			i = umnr_first(s, ce);
			continue;
		}
		uint32_t need = (cs > r->va) + (ce < r->end);
		if (nh == 0 || s->cap - s->n < need) {
			if (nh != 0) {
				st[3]++;        /* no room for the split: drop the middle instead */
			}
			umnr_clip(s, cs, ce, op, ctx, st);
			i = umnr_first(s, ce);
			continue;
		}
		struct umnr lo = *r, hi = *r;
		lo.end = cs;
		hi.pa += ce - hi.va;
		hi.va = ce;
		r->pa += cs - r->va;
		r->va = cs;
		r->end = ce;
		r->hw = nh;
		op(ctx, UMQ_OP_PROTECT, cs, 0, ce - cs, nh);
		if (need != 0) {
			st[2]++;
		}
		if (lo.end > lo.va) {
			(void)umnr_insert(s, i, &lo);
			i++;
		}
		if (hi.end > hi.va) {
			(void)umnr_insert(s, i + 1, &hi);
			i++;
		}
		i++;
	}
}

/* push a map of every range (host AS creation) */
static inline void
umnr_replay(const struct umnr_set *s, umnr_op_fn op, void *ctx)
{
	for (uint32_t i = 0; i < s->n; i++) {
		op(ctx, UMQ_OP_MAP, s->r[i].va, s->r[i].pa, s->r[i].end - s->r[i].va, s->r[i].hw);
	}
}

#endif /* _UM_PMAP_X86_H_ */
