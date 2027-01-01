/*
 * ippages.h - which pages of a range a process has, from its /proc/PID/pagemap.
 *
 * Linux 6.7 and later answer for a whole range at once (PAGEMAP_SCAN). Older ones have only the file itself, with eight
 * bytes for each page. It can not tell Linux's shared zero page from a page of the process, so there a page that was
 * only read counts too: the sum can be too high, never too low.
 *
 * The caller can be on a kernel stack, and Linux does not fault its pages in: it answers EFAULT for a buffer that this
 * process has not mapped yet. So both ends of a buffer are written first. It is small and lies in two pages at most.
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#ifndef UM_IPPAGES_H
#define UM_IPPAGES_H
#include <errno.h>
#include <linux/fs.h>
#include <stdint.h>
#include <sys/ioctl.h>
#include <sys/types.h>
#include <unistd.h>

/* pages [s, e): bit i of bits is page i after base */
static inline void um_pages_mark(uint64_t s, uint64_t e, uint64_t base, uint64_t *bits)
{
	for (uint64_t p = s; bits && p < e; p += 4096)
		bits[(p - base) >> 18] |= 1ull << ((p - base) >> 12 & 63);
}

/* as um_pages_in, without PAGEMAP_SCAN */
static inline int64_t um_pages_read(int fd, uint64_t s, uint64_t e, int own, uint64_t base, uint64_t *bits)
{
	uint64_t v[128];
	int64_t sum = 0;

	while (s < e) {
		const uint64_t k = (e - s) >> 12 < 128 ? (e - s) >> 12 : 128;
		*(volatile uint64_t *)&v[0] = 0;
		*(volatile uint64_t *)&v[127] = 0;
		if (pread(fd, v, k * 8, (off_t)(s >> 12 << 3)) != (ssize_t)(k * 8))
			return -EIO;
		for (uint64_t i = 0; i < k; i++) {
			/* bit 63: present, 62: swapped, 61: a page of a file, or shared memory */
			if (own ? v[i] >> 62 == 0 || (v[i] >> 61 & 1) : !(v[i] >> 63))
				continue;
			sum += 4096;
			um_pages_mark(s + (i << 12), s + ((i + 1) << 12), base, bits);
		}
		s += k << 12;
	}
	return sum;
}

/*
 * Bytes of [s, e), page aligned, that the process of fd (its pagemap) has, or a negative errno. own: private memory of
 * its own, also in swap; else every page that is mapped now. bits: NULL, or gets the bit of each page counted.
 */
static inline int64_t um_pages_in(int fd, uint64_t s, uint64_t e, int own, uint64_t base, uint64_t *bits)
{
	struct page_region v[32];
	int64_t sum = 0;

	while (s < e) {
		struct pm_scan_arg a = { .size = sizeof(a), .start = s, .end = e, .vec = (uintptr_t)v, .vec_len = 32,
		                         .return_mask = PAGE_IS_PRESENT };
		if (own) {
			a.category_inverted = a.category_mask = PAGE_IS_PFNZERO | PAGE_IS_FILE;
			a.category_anyof_mask = PAGE_IS_PRESENT | PAGE_IS_SWAPPED;
		} else {
			a.category_mask = PAGE_IS_PRESENT;
		}
		*(volatile __u64 *)&v[0].start = 0;
		*(volatile __u64 *)&v[31].categories = 0;
		const int k = ioctl(fd, PAGEMAP_SCAN, &a);
		if (k < 0 && errno == ENOTTY) {         /* Linux before 6.7 */
			const int64_t r = um_pages_read(fd, s, e, own, base, bits);
			return r < 0 ? r : sum + r;
		}
		if (k < 0)
			return -errno;
		for (int i = 0; i < k; i++) {
			sum += (int64_t)(v[i].end - v[i].start);
			um_pages_mark(v[i].start, v[i].end, base, bits);
		}
		if (a.walk_end <= s)
			return -EAGAIN;                 /* what was not looked at must not pass for absent */
		s = a.walk_end;
	}
	return sum;
}
#endif
