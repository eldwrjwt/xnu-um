/* SPDX-License-Identifier: BSD-2-Clause-Patent
 * Dropping the page tables of the calling process in 2 MiB steps, without losing a page (inproc; also t/trimtest.c).
 *
 * Linux gives a table back only when the mapping goes that covers its 2 MiB. A step therefore makes a second mapping of
 * the same pages elsewhere (mremap with old size 0: shared mappings only) and moves it over the first. The move is one
 * call under the process's mmap lock: another thread finds the old mapping or the new one, and both are the same pages.
 * The caller holds the lock that every change of this process's mappings takes, for one step at a time: nothing that is
 * unmapped or changed by somebody else can come back.
 *
 * A block with several mappings has a hole for some microseconds: copies aside, unmap all, copies back. *hole is 1
 * meanwhile. A fault then must not count: the fault handler waits until it is 0 and tries again if the address is mapped. */
#ifndef UM_IPTRIM_H
#define UM_IPTRIM_H
#include <fcntl.h>
#include <linux/fs.h>
#include <stdatomic.h>
#include <stdint.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/syscall.h>
#include <unistd.h>
#include "iplk.h"
#ifndef PROCMAP_QUERY                         /* <linux/fs.h> of a Linux before 6.11: the same layout and numbers */
struct procmap_query {
	uint64_t size, query_flags, query_addr;
	uint64_t vma_start, vma_end, vma_flags, vma_page_size, vma_offset, inode;
	uint32_t dev_major, dev_minor, vma_name_size, build_id_size;
	uint64_t vma_name_addr, build_id_addr;
};
_Static_assert(sizeof(struct procmap_query) == 104, "struct procmap_query");
#define PROCMAP_QUERY _IOWR('f', 17, struct procmap_query)
enum { PROCMAP_QUERY_VMA_READABLE = 1, PROCMAP_QUERY_VMA_WRITABLE = 2, PROCMAP_QUERY_VMA_EXECUTABLE = 4,
       PROCMAP_QUERY_VMA_SHARED = 8, PROCMAP_QUERY_COVERING_OR_NEXT_VMA = 0x10 };
#endif
#define UM_TRIM_STEP (2ull << 20)
#define UM_TRIM_NONE (~0ull)
#ifndef IP_PG                                 /* t/trimtest.c has no inproc_arch.h */
#define IP_PG 4096ull
#endif
struct um_trim {
	int maps, pm;                 /* /proc/self/maps and /proc/self/pagemap */
	uint64_t tmp, tmpsz;          /* a free place: 2 MiB; for um_trim_whole and um_trim_file tmpsz bytes */
	uint64_t big;                 /* mappings that did not fit there */
	uint64_t moved, unmapped, shared;    /* steps by kind; shared: blocks with several mappings that were left alone */
	_Atomic uint32_t *hole;       /* NULL: leave blocks with several mappings alone */
	uint64_t holes, files;
	int err;
};
/* the first address at or above a, below end, whose page is mapped now */
static inline uint64_t um_trim_next(struct um_trim *t, uint64_t a, uint64_t end)
{
	struct page_region r;
	struct pm_scan_arg g = { .size = sizeof(g), .start = a & ~(IP_PG - 1), .end = end, .vec = (uint64_t)(uintptr_t)&r, .vec_len = 1,
				 .max_pages = 1, .category_mask = PAGE_IS_PRESENT, .return_mask = PAGE_IS_PRESENT };
	const long n = a < end ? UM_IP_LK(LK_SCAN, 0, syscall(SYS_ioctl, t->pm, PAGEMAP_SCAN, &g)) : 0;
	if (n < 0)
		t->err++;
	return n == 1 ? r.start : UM_TRIM_NONE;
}
static inline int um_trim_vma(const struct um_trim *t, uint64_t a, uint64_t fl, struct procmap_query *q)
{
	memset(q, 0, sizeof(*q));
	q->size = sizeof(*q);
	q->query_flags = fl;
	q->query_addr = a;
	return (int)UM_IP_LK(LK_QUERY, 0, syscall(SYS_ioctl, t->maps, PROCMAP_QUERY, q));
}
/* is a mapped now, with the rights that fault error code err needs? For the handler of a fault in a hole */
static inline int um_trim_mapped(int maps, uint64_t a, uint64_t err)
{
	const struct um_trim t = { .maps = maps };
	struct procmap_query q;
	const uint64_t need = err & 16 ? PROCMAP_QUERY_VMA_EXECUTABLE : err & 2 ? PROCMAP_QUERY_VMA_WRITABLE : PROCMAP_QUERY_VMA_READABLE;
	return !um_trim_vma(&t, a, 0, &q) && (q.vma_flags & need) == need;
}
/* take a copy away again. If it stays, the program keeps a mapping that no later unmap covers: it must not go on */
static inline void um_trim_undo(const struct um_trim *t, uint64_t n)
{
	if (UM_IP_LK(LK_TUNMAP, 0, syscall(SYS_munmap, t->tmp, n)))
		__builtin_trap();
}
#define UM_TRIM_NV 200u
#define UM_TRIM_NVB 48u              /* for one block of 2 MiB */
/* all mappings of [b, e): every one shared and at most max of them, or nothing is done (0) */
static inline int um_trim_multi(struct um_trim *t, uint64_t b, uint64_t e, unsigned max)
{
	struct { uint64_t a, z; } v[UM_TRIM_NV];
	struct procmap_query q;
	unsigned n = 0;
	for (uint64_t x = b; x < e && !um_trim_vma(t, x, PROCMAP_QUERY_COVERING_OR_NEXT_VMA, &q) && q.vma_start < e; x = q.vma_end) {
		if (n == max || n == UM_TRIM_NV || !(q.vma_flags & PROCMAP_QUERY_VMA_SHARED))
			return 0;
		v[n].a = q.vma_start > b ? q.vma_start : b;
		v[n++].z = q.vma_end < e ? q.vma_end : e;
	}
	for (unsigned i = 0; i < n; i++) {
		if (UM_IP_LK(LK_TMOVE, 0, syscall(SYS_mremap, v[i].a, 0, v[i].z - v[i].a, MREMAP_MAYMOVE | MREMAP_FIXED, t->tmp + (v[i].a - b))) != (long)(t->tmp + (v[i].a - b))) {
			um_trim_undo(t, e - b);
			t->err++;
			return 0;
		}
	}
	atomic_store(t->hole, 1);
	if (UM_IP_LK(LK_TUNMAP, 0, syscall(SYS_munmap, b, e - b))) {
		atomic_store(t->hole, 0);
		um_trim_undo(t, e - b);
		t->err++;
		return 0;
	}
	for (unsigned i = 0; i < n; i++)
		if (UM_IP_LK(LK_TMOVE, 0, syscall(SYS_mremap, t->tmp + (v[i].a - b), v[i].z - v[i].a, v[i].z - v[i].a, MREMAP_MAYMOVE | MREMAP_FIXED, v[i].a)) != (long)v[i].a)
			__builtin_trap();             /* memory of the program is gone: it must not go on */
	atomic_store(t->hole, 0);
	t->holes++;
	return 1;
}
/* the whole mapping at x in one move; tmp needs its size. Also gives back tables that have no page any more */
/* before um_trim_whole: this process forgets the pages it has mapped in the next part of a shared mapping (the data stays
   in the memfd, a later access maps the page again). Linux holds mmap_lock for reading only, so faults elsewhere go on, and
   um_trim_whole then has only empty tables to free. Never on a private mapping: its own pages would be lost.
   Returns where to go on, UM_TRIM_NONE = nothing more */
static inline uint64_t um_trim_drop(struct um_trim *t, uint64_t x, uint64_t max)
{
	struct procmap_query q;
	if (um_trim_vma(t, x, PROCMAP_QUERY_COVERING_OR_NEXT_VMA, &q))
		return UM_TRIM_NONE;
	if (!(q.vma_flags & PROCMAP_QUERY_VMA_SHARED))
		return q.vma_end;
	const uint64_t a = x > q.vma_start ? x : q.vma_start, e = (a & ~(max - 1)) + max, b = e < q.vma_end ? e : q.vma_end;
	if (UM_IP_LK(LK_TDROP, 0, syscall(SYS_madvise, a, b - a, MADV_DONTNEED)))
		t->err++;
	return b;
}
static inline uint64_t um_trim_whole(struct um_trim *t, uint64_t x)
{
	struct procmap_query q;
	if (um_trim_vma(t, x, PROCMAP_QUERY_COVERING_OR_NEXT_VMA, &q))
		return UM_TRIM_NONE;
	const uint64_t a = q.vma_start, n = q.vma_end - a;
	if (!(q.vma_flags & PROCMAP_QUERY_VMA_SHARED))
		return q.vma_end;
	if (n > t->tmpsz) {                           /* it would lie over what comes after tmp */
		t->big++;
		return q.vma_end;
	}
	if (UM_IP_LK(LK_TMOVE, 0, syscall(SYS_mremap, a, 0, n, MREMAP_MAYMOVE | MREMAP_FIXED, t->tmp)) != (long)t->tmp) {
		t->err++;
	} else if (UM_IP_LK(LK_TMOVE, 0, syscall(SYS_mremap, t->tmp, n, n, MREMAP_MAYMOVE | MREMAP_FIXED, a)) != (long)a) {
		um_trim_undo(t, n);
		t->err++;
	}
	t->moved++;
	return q.vma_end;
}
static inline uint64_t um_trim_step(struct um_trim *t, uint64_t x, uint64_t lo, uint64_t hi, int drop);
/* a private mapping of a file with no page of its own (kernel text): a fresh mapping of the file takes its place in one
   move. key: protection key, -1 none. Returns where to go on */
static inline uint64_t um_trim_file(struct um_trim *t, uint64_t x, uint64_t lo, uint64_t hi, int key)
{
	struct procmap_query q;
	struct page_region r;
	struct stat st;
	char name[512];
	memset(&q, 0, sizeof(q));
	q.size = sizeof(q);
	q.query_addr = x;
	q.vma_name_addr = (uint64_t)(uintptr_t)name;
	q.vma_name_size = sizeof(name);
	if (UM_IP_LK(LK_QUERY, 0, syscall(SYS_ioctl, t->maps, PROCMAP_QUERY, &q)))
		return x + IP_PG;
	const uint64_t a = q.vma_start, n = q.vma_end - a;
	struct pm_scan_arg g = { .size = sizeof(g), .start = a, .end = a + n, .vec = (uint64_t)(uintptr_t)&r, .vec_len = 1, .max_pages = 1,
				 .category_inverted = PAGE_IS_FILE, .category_mask = PAGE_IS_FILE, .category_anyof_mask = PAGE_IS_PRESENT | PAGE_IS_SWAPPED,
				 .return_mask = PAGE_IS_PRESENT };
	if (q.vma_flags & PROCMAP_QUERY_VMA_SHARED)
		return um_trim_step(t, x, lo, hi, 0);
	if (!q.inode || !q.vma_name_size || UM_IP_LK(LK_SCAN, 0, syscall(SYS_ioctl, t->pm, PAGEMAP_SCAN, &g)) != 0)
		return q.vma_end;                     /* it has pages of its own: stays */
	if (n > t->tmpsz) {
		t->big++;
		return q.vma_end;
	}
	const int fd = open(name, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return q.vma_end;
	const int pr = (q.vma_flags & PROCMAP_QUERY_VMA_READABLE ? PROT_READ : 0) | (q.vma_flags & PROCMAP_QUERY_VMA_WRITABLE ? PROT_WRITE : 0) |
		       (q.vma_flags & PROCMAP_QUERY_VMA_EXECUTABLE ? PROT_EXEC : 0);
	if (!fstat(fd, &st) && st.st_ino == q.inode && major(st.st_dev) == q.dev_major && minor(st.st_dev) == q.dev_minor &&
	    UM_IP_LK(LK_TMISC, 0, syscall(SYS_mmap, t->tmp, n, pr, MAP_PRIVATE | MAP_FIXED, fd, q.vma_offset)) == (long)t->tmp) {
		if ((key >= 0 && UM_IP_LK(LK_TMISC, 0, syscall(SYS_pkey_mprotect, t->tmp, n, pr, key))) ||
		    UM_IP_LK(LK_TMOVE, 0, syscall(SYS_mremap, t->tmp, n, n, MREMAP_MAYMOVE | MREMAP_FIXED, a)) != (long)a) {
			um_trim_undo(t, n);
			t->err++;
		} else {
			t->files++;
		}
	}
	close(fd);
	return q.vma_end;
}
/* one step at a mapped page x, inside [lo, hi). drop: just unmap (it is mapped again on a fault). Returns where to go on */
static inline uint64_t um_trim_step(struct um_trim *t, uint64_t x, uint64_t lo, uint64_t hi, int drop)
{
	const uint64_t b = x & ~(UM_TRIM_STEP - 1), e = b + UM_TRIM_STEP;
	uint64_t a = b > lo ? b : lo, z = e < hi ? e : hi;
	if (drop) {
		if (UM_IP_LK(LK_TUNMAP, 0, syscall(SYS_munmap, a, z - a)))
			t->err++;
		t->unmapped++;
		return e;
	}
	struct procmap_query q, n;
	if (um_trim_vma(t, x, 0, &q))
		return x + IP_PG;                      /* gone since */
	if (!(q.vma_flags & PROCMAP_QUERY_VMA_SHARED) || !(q.vma_flags & PROCMAP_QUERY_VMA_READABLE))
		return q.vma_end;
	/* another mapping in the block keeps the table alive */
	if (q.vma_start > b || q.vma_end < e) {
		const uint64_t s = q.vma_start > b ? b : q.vma_end;
		if (!um_trim_vma(t, s, PROCMAP_QUERY_COVERING_OR_NEXT_VMA, &n) && n.vma_start != q.vma_start && n.vma_start < e) {
			if (!t->hole || lo > b || hi < e || !um_trim_multi(t, b, e, UM_TRIM_NVB))
				t->shared++;
			return e;
		}
		if (q.vma_start > b && q.vma_end < e && !um_trim_vma(t, q.vma_end, PROCMAP_QUERY_COVERING_OR_NEXT_VMA, &n) && n.vma_start < e) {
			if (!t->hole || lo > b || hi < e || !um_trim_multi(t, b, e, UM_TRIM_NVB))
				t->shared++;
			return e;
		}
		a = q.vma_start > a ? q.vma_start : a;
		z = q.vma_end < z ? q.vma_end : z;
	}
	if (UM_IP_LK(LK_TMOVE, 0, syscall(SYS_mremap, a, 0, z - a, MREMAP_MAYMOVE | MREMAP_FIXED, t->tmp)) != (long)t->tmp) {
		t->err++;
		return e;
	}
	if (UM_IP_LK(LK_TMOVE, 0, syscall(SYS_mremap, t->tmp, z - a, z - a, MREMAP_MAYMOVE | MREMAP_FIXED, a)) != (long)a) {
		um_trim_undo(t, z - a);
		t->err++;
	}
	t->moved++;
	return e;
}
#endif
