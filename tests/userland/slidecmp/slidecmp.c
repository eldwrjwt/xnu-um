/*
 * slidecmp: P-PERF5 (b) strict test 2, run in the macOS guest. Compares this process's own view of the slid
 * shared-region runs with um-slidegen's output for the same seed, page by page, through a hash table built on the
 * host (mkpages.py: per run its slid VA, page count and one 64-bit hash per 4 KiB page). Reads only; it never
 * writes the shared region. Pages this process has copied (mincore MINCORE_COPIED: dyld or libSystem wrote them)
 * are counted apart; the bar is 0 mismatches among the others.
 *   slidecmp TABLE      exit 0: every run found, 0 clean mismatches
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
typedef unsigned long size_t;
typedef long ssize_t;
typedef unsigned long u64;
typedef unsigned char u8;
#define NULL ((void *)0)
#define O_RDONLY 0
#define MINCORE_COPIED 0x40 /* bsd/sys/mman.h */
#define PG 4096ul

int open(const char *, int, ...);
int close(int);
ssize_t read(int, void *, size_t);
void *malloc(size_t);
int mincore(const void *, size_t, char *);
int dprintf(int, const char *, ...);
int memcmp(const void *, const void *, size_t);
const void *_dyld_get_shared_cache_range(size_t *length);

/* same as mkpages.py: per 8-byte word, h = (h ^ w) * FNV-1a 64 prime, from the FNV offset basis */
static u64 page_hash(const volatile u64 *p)
{
	u64 h = 0xcbf29ce484222325ul;
	for (size_t i = 0; i < PG / 8; i++)
		h = (h ^ p[i]) * 0x100000001b3ul;
	return h;
}

int main(int argc, char **argv)
{
	if (argc != 2) {
		dprintf(2, "usage: slidecmp TABLE\n");
		return 2;
	}
	int fd = open(argv[1], O_RDONLY);
	if (fd < 0) {
		dprintf(2, "slidecmp: cannot open %s\n", argv[1]);
		return 2;
	}
	size_t cap = 4ul << 20, n = 0;
	u8 *t = malloc(cap);
	ssize_t r;
	while (t && n < cap && (r = read(fd, t + n, cap - n)) > 0)
		n += (size_t)r;
	close(fd);
	if (!t || n < 16 || n == cap || memcmp(t, "SGPAGES1", 8)) {
		dprintf(2, "slidecmp: bad table (%lu bytes)\n", (unsigned long)n);
		return 2;
	}
	size_t clen = 0;
	const void *cbase = _dyld_get_shared_cache_range(&clen);
	dprintf(1, "slidecmp: shared cache range %p + %#lx\n", cbase, (unsigned long)clen);

	u64 nruns = *(u64 *)(t + 8), off = 16, bad_total = 0, pages_total = 0, copied_total = 0;
	int missing = 0;
	static char vec[1 << 20];
	for (u64 k = 0; k < nruns; k++) {
		if (off + 48 > n)
			goto trunc;
		u64 va = *(u64 *)(t + off), np = *(u64 *)(t + off + 8);
		const char *label = (const char *)(t + off + 16);   /* 32 bytes, NUL-terminated by mkpages.py */
		off += 48;
		if (np > sizeof(vec) || off + np * 8 > n || label[31])
			goto trunc;
		const u64 *h = (const u64 *)(t + off);
		off += np * 8;
		if (mincore((const void *)va, np * PG, vec)) {
			dprintf(1, "slidecmp: %s va %#lx: not mapped (mincore failed)\n", label, (unsigned long)va);
			missing++;
			continue;
		}
		u64 ok = 0, bad = 0, badc = 0, cop = 0;
		for (u64 i = 0; i < np; i++) {
			int copied = (vec[i] & MINCORE_COPIED) != 0;
			cop += copied;
			if (page_hash((const volatile u64 *)(va + i * PG)) == h[i])
				ok++;
			else if (copied)
				badc++;
			else {
				if (bad < 4)
					dprintf(1, "slidecmp:   %s page %lu (va %#lx) differs, mincore %#x\n", label,
					        (unsigned long)i, (unsigned long)(va + i * PG), (unsigned)(u8)vec[i]);
				bad++;
			}
		}
		dprintf(1, "slidecmp: %s va %#lx pages %lu: match %lu, mismatch %lu clean + %lu copied (copied %lu)\n", label,
		        (unsigned long)va, (unsigned long)np, (unsigned long)ok, (unsigned long)bad, (unsigned long)badc,
		        (unsigned long)cop);
		bad_total += bad;
		pages_total += np;
		copied_total += cop;
	}
	dprintf(1, "slidecmp: RESULT %s: %lu runs, %d unmapped, %lu pages, %lu clean mismatches, %lu copied pages\n",
	        bad_total || missing ? "FAIL" : "OK", (unsigned long)nruns, missing, (unsigned long)pages_total,
	        (unsigned long)bad_total, (unsigned long)copied_total);
	return bad_total || missing ? 1 : 0;
trunc:
	dprintf(1, "slidecmp: RESULT FAIL: table truncated at %lu\n", (unsigned long)off);
	return 2;
}
