/* SPDX-License-Identifier: BSD-2-Clause-Patent
 * The heap file made by 2 MiB chunk (user/fast/inproc.c, XNU_UM_INPROC_HFCHUNK=1).
 *
 * The kernel makes a page of the file exist before it uses it and punches it when it frees it. Made page by page,
 * each piece the kernel hands out costs a call. Here the first page in use of a chunk makes the whole chunk, when the
 * host has the memory at once (the caller says so: room); later pages of the chunk that are still made cost no call at
 * all. A freed page is punched at once, as before, so it reads as zero when it comes back, and then it is made alone:
 * a chunk with a page in use is never made whole again, so freeing one page and taking one costs a page's call, not a
 * chunk's, and does not bring back the chunk's other freed pages. When the last page in use of a chunk goes, the whole
 * chunk is punched. So the file never holds more than its pages in use, each rounded up to its chunk: a chunk's other
 * pages exist only while it has a page in use. Besides, the pages made ahead (made, not in use) of all chunks together
 * stay within the caller's bound (ahead_max): a chunk that would go over it is not made whole.
 *
 * Per chunk one word (bit 31 a lock, the low bits the count of pages in use), a map of its pages in use and a map of
 * its pages that exist in the file (made); st counts both over all chunks. The caller keeps them where every process
 * sees them (the host's shared data), zero at the start. The lock is held only over the bookkeeping and the one call
 * for its chunk; no caller takes it twice (fill and punch do not run in a signal handler). No malloc, no stdio. Also
 * used by tests/test_iphfc.c. */
#ifndef UM_IPHFC_H
#define UM_IPHFC_H
#include <sched.h>
#include <stdatomic.h>
#include <stdint.h>

#define UM_HFC_PG    4096ull
#define UM_HFC_SIZE  (2ull << 20)
#define UM_HFC_NPG   (UM_HFC_SIZE / UM_HFC_PG)          /* 512 */
#define UM_HFC_LOCK  (1u << 31)
#define UM_HFC_CNT   0xffffu

struct um_hfc_chunk {
	_Atomic uint32_t w;
	_Atomic uint64_t map[UM_HFC_NPG / 64];          /* in use */
	_Atomic uint64_t made[UM_HFC_NPG / 64];         /* in the file; changed under the lock */
};
/* the calls: make [off, off + size) exist, punch it; 0 or an errno. ahead_max: pages made ahead at most */
struct um_hfc_ops {
	int (*make)(void *ctx, uint64_t off, uint64_t size);
	int (*punch)(void *ctx, uint64_t off, uint64_t size);
	void *ctx;
	uint64_t ahead_max;
};
/* what the calls did, for the statistics */
struct um_hfc_st {
	_Atomic uint64_t chunk_made, page_made, no_call, whole_punched, page_punched;
	_Atomic uint64_t ahead_cut;                     /* chunks not made whole: over ahead_max */
	_Atomic uint64_t made, used;                    /* pages now: in the file, in use */
};

/* the host's room for the fills, read off their path: a fill only looks at the last value (um_hfc_room_ok) and asks
   for a new one when it is older than every; the one reader elsewhere reads it when asked (um_hfc_room_due, then
   um_hfc_room_put). A value older than old, or none yet, counts as no room */
struct um_hfc_room {
	_Atomic int64_t v;
	_Atomic uint64_t t;                             /* when v was read, 0: never */
	_Atomic uint32_t want;
};
static inline int um_hfc_room_ok(struct um_hfc_room *r, uint64_t now, uint64_t every, uint64_t old, int64_t bar)
{
	const uint64_t t = atomic_load_explicit(&r->t, memory_order_acquire), age = now > t ? now - t : 0;
	if ((!t || age > every) && !atomic_load_explicit(&r->want, memory_order_relaxed))
		atomic_store_explicit(&r->want, 1, memory_order_relaxed);
	return t && age <= old && atomic_load_explicit(&r->v, memory_order_relaxed) >= bar;
}
static inline int um_hfc_room_due(struct um_hfc_room *r)
{
	return atomic_load_explicit(&r->want, memory_order_relaxed) && atomic_exchange(&r->want, 0);
}
static inline void um_hfc_room_put(struct um_hfc_room *r, int64_t v, uint64_t now)
{
	atomic_store_explicit(&r->v, v, memory_order_relaxed);
	atomic_store_explicit(&r->t, now ? now : 1, memory_order_release);
}
static inline uint32_t um_hfc_lock(struct um_hfc_chunk *c)
{
	for (unsigned n = 0;; n++) {
		uint32_t w = atomic_load_explicit(&c->w, memory_order_relaxed);
		if (!(w & UM_HFC_LOCK) &&
		    atomic_compare_exchange_weak_explicit(&c->w, &w, w | UM_HFC_LOCK, memory_order_acquire, memory_order_relaxed))
			return w;
		if (n % 64 == 63)
			sched_yield();                  /* the holder is in one call, or was preempted */
	}
}
static inline void um_hfc_unlock(struct um_hfc_chunk *c, uint32_t w)
{
	atomic_store_explicit(&c->w, w & ~UM_HFC_LOCK, memory_order_release);
}
/* sets (on) or clears pages [a, b) of a chunk's map; returns how many changed */
static inline unsigned um_hfc_mark(_Atomic uint64_t *map, unsigned a, unsigned b, int on)
{
	unsigned n = 0;
	for (unsigned i = a; i < b; i++) {
		const uint64_t bit = 1ull << (i % 64), old = atomic_load_explicit(&map[i / 64], memory_order_relaxed);
		if (!!(old & bit) != on) {
			atomic_store_explicit(&map[i / 64], on ? old | bit : old & ~bit, memory_order_relaxed);
			n++;
		}
	}
	return n;
}
/* pages of [a, b) set in a chunk's map */
static inline unsigned um_hfc_count(_Atomic uint64_t *map, unsigned a, unsigned b)
{
	unsigned n = 0;
	for (unsigned i = a; i < b; i++)
		n += (unsigned)(atomic_load_explicit(&map[i / 64], memory_order_relaxed) >> (i % 64) & 1);
	return n;
}
/* a chunk is about to be made whole: k pages made anew, n of them now in use. Takes them from the bound at once, so
   that fills in other chunks at the same moment do not all take its last part; 0: over the bound. The bound holds
   up to pages being made alone at that moment (counted made before they count in use) */
static inline int um_hfc_ahead_take(struct um_hfc_st *st, const struct um_hfc_ops *o, unsigned k, unsigned n)
{
	const uint64_t m = atomic_fetch_add_explicit(&st->made, k, memory_order_relaxed) + k,
	               u = atomic_load_explicit(&st->used, memory_order_relaxed) + n;
	if (m <= u + o->ahead_max)
		return 1;
	atomic_fetch_sub_explicit(&st->made, k, memory_order_relaxed);
	atomic_fetch_add_explicit(&st->ahead_cut, 1, memory_order_relaxed);
	return 0;
}
/* the pages [off, off + size) are about to be used; off counts from the chunk array's start. room: the whole chunk
   may be made. 0 or the errno of the call; the chunks before the failed one stay made and marked, so a fill of the
   same range again (the kernel waits for memory and asks again) costs them no call */
static inline int um_hfc_fill(struct um_hfc_chunk *ch, const struct um_hfc_ops *o, struct um_hfc_st *st, uint64_t off,
                              uint64_t size, int room)
{
	for (uint64_t end = off + size; off < end;) {
		struct um_hfc_chunk *c = &ch[off / UM_HFC_SIZE];
		const uint64_t c0 = off & ~(UM_HFC_SIZE - 1), z = end < c0 + UM_HFC_SIZE ? end : c0 + UM_HFC_SIZE;
		const unsigned a = (unsigned)((off - c0) / UM_HFC_PG), b = (unsigned)((z - c0) / UM_HFC_PG);
		uint32_t w = um_hfc_lock(c);
		int e = 0;
		if (um_hfc_count(c->made, a, b) == b - a) {
			atomic_fetch_add_explicit(&st->no_call, 1, memory_order_relaxed);
		} else {
			const unsigned k = UM_HFC_NPG - um_hfc_count(c->made, 0, UM_HFC_NPG);
			int whole = 0;
			if (room && !(w & UM_HFC_CNT) && um_hfc_ahead_take(st, o, k, b - a)) {
				if (!(e = o->make(o->ctx, c0, UM_HFC_SIZE)))
					whole = 1;
				else
					atomic_fetch_sub_explicit(&st->made, k, memory_order_relaxed);  /* the pages alone, below */
			}
			if (whole) {
				um_hfc_mark(c->made, 0, UM_HFC_NPG, 1);
				atomic_fetch_add_explicit(&st->chunk_made, 1, memory_order_relaxed);
			} else if (!(e = o->make(o->ctx, off, z - off))) {
				atomic_fetch_add_explicit(&st->made, um_hfc_mark(c->made, a, b, 1), memory_order_relaxed);
				atomic_fetch_add_explicit(&st->page_made, 1, memory_order_relaxed);
			}
		}
		if (!e) {
			const unsigned n = um_hfc_mark(c->map, a, b, 1);
			w += n;
			atomic_fetch_add_explicit(&st->used, n, memory_order_relaxed);
		}
		um_hfc_unlock(c, w);
		if (e)
			return e;
		off = z;
	}
	return 0;
}
/* the pages [off, off + size) are free: punched, and the whole chunk with its last page in use. 0 or the errno; after a
   failure the chunk is as it was */
static inline int um_hfc_punch(struct um_hfc_chunk *ch, const struct um_hfc_ops *o, struct um_hfc_st *st, uint64_t off,
                               uint64_t size)
{
	for (uint64_t end = off + size; off < end;) {
		struct um_hfc_chunk *c = &ch[off / UM_HFC_SIZE];
		const uint64_t c0 = off & ~(UM_HFC_SIZE - 1), z = end < c0 + UM_HFC_SIZE ? end : c0 + UM_HFC_SIZE;
		const unsigned a = (unsigned)((off - c0) / UM_HFC_PG), b = (unsigned)((z - c0) / UM_HFC_PG);
		uint64_t was[UM_HFC_NPG / 64];
		const uint32_t w0 = um_hfc_lock(c);
		for (unsigned i = 0; i < UM_HFC_NPG / 64; i++)
			was[i] = atomic_load_explicit(&c->map[i], memory_order_relaxed);
		const unsigned n0 = um_hfc_mark(c->map, a, b, 0), n = n0 <= (w0 & UM_HFC_CNT) ? n0 : (w0 & UM_HFC_CNT);
		uint32_t w = w0 - n;
		const int all = !(w & UM_HFC_CNT);
		const int e = all ? o->punch(o->ctx, c0, UM_HFC_SIZE) : o->punch(o->ctx, off, z - off);
		if (!e) {
			atomic_fetch_sub_explicit(&st->made, all ? um_hfc_mark(c->made, 0, UM_HFC_NPG, 0) : um_hfc_mark(c->made, a, b, 0),
			                          memory_order_relaxed);
			atomic_fetch_sub_explicit(&st->used, n, memory_order_relaxed);
			atomic_fetch_add_explicit(all ? &st->whole_punched : &st->page_punched, 1, memory_order_relaxed);
		} else {
			for (unsigned i = 0; i < UM_HFC_NPG / 64; i++)
				atomic_store_explicit(&c->map[i], was[i], memory_order_relaxed);
			w = w0;
		}
		um_hfc_unlock(c, w);
		if (e)
			return e;
		off = z;
	}
	return 0;
}
/* pages in use that were made another way (copied in at boot): they count, with no call */
static inline void um_hfc_note(struct um_hfc_chunk *ch, struct um_hfc_st *st, uint64_t off, uint64_t size)
{
	for (uint64_t end = off + size; off < end;) {
		struct um_hfc_chunk *c = &ch[off / UM_HFC_SIZE];
		const uint64_t c0 = off & ~(UM_HFC_SIZE - 1), z = end < c0 + UM_HFC_SIZE ? end : c0 + UM_HFC_SIZE;
		const unsigned a = (unsigned)((off - c0) / UM_HFC_PG), b = (unsigned)((z - c0) / UM_HFC_PG);
		const uint32_t w = um_hfc_lock(c);
		const unsigned n = um_hfc_mark(c->map, a, b, 1);
		atomic_fetch_add_explicit(&st->made, um_hfc_mark(c->made, a, b, 1), memory_order_relaxed);
		atomic_fetch_add_explicit(&st->used, n, memory_order_relaxed);
		um_hfc_unlock(c, w + n);
		off = z;
	}
}
#endif
