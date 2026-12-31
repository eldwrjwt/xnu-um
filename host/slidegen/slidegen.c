/*
 * xnu-um host: P-PERF5 (b) strict variant, parsing and sliding of dyld shared cache runs (see slidegen.h).
 * The page slide follows XNU's osfmk/vm/vm_shared_region.c (vm_shared_region_slide_page_v2, rebase_chain_64) step for
 * step, so the host's pages are byte-identical to the ones a guest kernel slides itself.
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#define _GNU_SOURCE
#include "slidegen.h"
#include "sha256.h"
#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define SI_V2_HDR 40u                        /* struct dyld_cache_slide_info2 */
#define PAGE_ATTR_EXTRA 0x8000u              /* DYLD_CACHE_SLIDE_PAGE_ATTR_EXTRA */
#define PAGE_ATTR_NO_REBASE 0x4000u          /* DYLD_CACHE_SLIDE_PAGE_ATTR_NO_REBASE */
#define PAGE_ATTR_END 0x8000u                /* DYLD_CACHE_SLIDE_PAGE_ATTR_END */
#define PAGE_VALUE 0x3fffu                   /* DYLD_CACHE_SLIDE_PAGE_VALUE */
#define PAGE_OFFSET_SHIFT 2u                 /* DYLD_CACHE_SLIDE_PAGE_OFFSET_SHIFT */

static int fail(char *err, size_t n, const char *fmt, ...)
{
	if (err && n) {
		va_list ap;
		va_start(ap, fmt);
		vsnprintf(err, n, fmt, ap);
		va_end(ap);
	}
	return -1;
}

static uint16_t rd16(const uint8_t *p) { return (uint16_t)(p[0] | p[1] << 8); }
static uint32_t rd32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }
static uint64_t rd64(const uint8_t *p) { uint64_t v; memcpy(&v, p, 8); return v; }

/* [off, off + len) inside [0, lim) without overflow */
static int inside(uint64_t off, uint64_t len, uint64_t lim)
{
	return off <= lim && len <= lim - off;
}

static int pread_all(int fd, void *buf, uint64_t len, uint64_t off)
{
	uint8_t *p = buf;
	while (len) {
		size_t k = len > (1u << 30) ? (1u << 30) : (size_t)len;
		ssize_t r = pread(fd, p, k, (off_t)off);
		if (r < 0 && errno == EINTR)
			continue;
		if (r <= 0)
			return -1;
		p += r, off += (uint64_t)r, len -= (uint64_t)r;
	}
	return 0;
}

int sg_parse(int fd, struct sg_cache *c, char *err, size_t errn)
{
	struct stat st;
	uint8_t h[0x140];
	memset(c, 0, sizeof(*c));
	if (fstat(fd, &st) || !S_ISREG(st.st_mode))
		return fail(err, errn, "not a regular file");
	c->file_size = (uint64_t)st.st_size;
	if (c->file_size < sizeof(h) || pread_all(fd, h, sizeof(h), 0))
		return fail(err, errn, "file too small for a dyld cache header");
	if (memcmp(h, "dyld_v1 ", 8) || !memmem(h, 16, "x86_64", 6))
		return fail(err, errn, "not an x86_64 dyld_v1 cache");
	uint32_t moff = rd32(h + 0x10);
	uint32_t mwoff = rd32(h + 0x138), mwcnt = rd32(h + 0x13c);
	if (moff < 0x140)
		return fail(err, errn, "header too old (no mapping-with-slide table)");
	if (mwcnt == 0 || mwcnt > SG_MAX_MAPPINGS || mwoff < 0x140 || !inside(mwoff, (uint64_t)mwcnt * 56, c->file_size))
		return fail(err, errn, "bad mapping-with-slide table (%u at %#x)", mwcnt, mwoff);
	memcpy(c->uuid, h + 0x58, 16);
	c->max_slide = rd64(h + 0xf0);
	uint8_t tab[SG_MAX_MAPPINGS * 56];
	if (pread_all(fd, tab, (uint64_t)mwcnt * 56, mwoff))
		return fail(err, errn, "short read of the mapping table");
	for (uint32_t i = 0; i < mwcnt; i++) {
		const uint8_t *m = tab + 56 * i;
		struct sg_run r = { .index = i, .addr = rd64(m), .size = rd64(m + 8), .file_off = rd64(m + 16),
			            .si_off = rd64(m + 24), .si_size = rd64(m + 32) };
		if (r.si_size == 0)
			continue;
		if (r.size == 0 || r.size % SG_PAGE || r.file_off % SG_PAGE || r.size > SG_MAX_RUN ||
		    !inside(r.file_off, r.size, c->file_size))
			return fail(err, errn, "mapping %u: bad range %#llx+%#llx", i, (unsigned long long)r.file_off,
				    (unsigned long long)r.size);
		if (r.si_size < SI_V2_HDR || r.si_size > SG_MAX_SLIDE_INFO || !inside(r.si_off, r.si_size, c->file_size))
			return fail(err, errn, "mapping %u: bad slide info %#llx+%#llx", i, (unsigned long long)r.si_off,
				    (unsigned long long)r.si_size);
		c->runs[c->nruns++] = r;
	}
	return 0;
}

uint32_t sg_slide_amount(uint32_t seed, uint32_t max_slide)
{
	if (max_slide == 0)
		return 0;
	uint64_t h = ((uint64_t)seed << 32 | max_slide) * 0x9e3779b97f4a7c15ULL;
	uint32_t random_val = (uint32_t)(h >> 32);
	return (random_val % max_slide) & ~0xfffu;
}

void sg_key(const uint8_t uuid[16], uint64_t file_off, uint64_t size, uint64_t slide, uint8_t key[32])
{
	uint8_t b[15 + 16 + 4 * 8];
	uint64_t v[4] = { file_off, size, slide, SG_PAGE };
	memcpy(b, "xnu-um slide v2", 15);
	memcpy(b + 15, uuid, 16);
	for (int i = 0; i < 4; i++)
		for (int j = 0; j < 8; j++)
			b[31 + 8 * i + j] = (uint8_t)(v[i] >> (8 * j));
	sg_sha256(b, sizeof(b), key);
}

int sg_check_slide_info(const struct sg_run *r, const uint8_t *si, uint64_t si_size, char *err, size_t errn)
{
	if (si_size < SI_V2_HDR)
		return fail(err, errn, "slide info too small");
	uint32_t ver = rd32(si), ps = rd32(si + 4), pso = rd32(si + 8), psc = rd32(si + 12);
	uint32_t peo = rd32(si + 16), pec = rd32(si + 20);
	uint64_t dm = rd64(si + 24);
	if (ver != 2)
		return fail(err, errn, "slide info version %u (only v2)", ver);
	if (ps != SG_PAGE)
		return fail(err, errn, "slide info page size %#x", ps);
	if ((uint64_t)psc < r->size / SG_PAGE || !inside(pso, (uint64_t)psc * 2, si_size))
		return fail(err, errn, "page starts %u at %#x (need %llu)", psc, pso, (unsigned long long)(r->size / SG_PAGE));
	if (pec && !inside(peo, (uint64_t)pec * 2, si_size))
		return fail(err, errn, "page extras %u at %#x", pec, peo);
	if ((dm >> 32) == 0 || __builtin_ctzll(dm) < 2)
		return fail(err, errn, "delta mask %#llx (need a 64-bit cache)", (unsigned long long)dm);
	return 0;
}

/* rebase_chain_64 */
static int rebase_chain_64(uint8_t *page, uint16_t start_offset, uint32_t slide, uint64_t delta_mask, uint64_t value_add)
{
	const uint32_t last_page_offset = SG_PAGE - sizeof(uint64_t);
	const uint64_t value_mask = ~delta_mask;
	const uint64_t delta_shift = (uint64_t)__builtin_ctzll(delta_mask) - 2;
	uint32_t page_offset = start_offset;
	uint32_t delta = 1;

	while (delta != 0 && page_offset <= last_page_offset) {
		uint64_t value;
		memcpy(&value, page + page_offset, sizeof(value));
		delta = (uint32_t)((value & delta_mask) >> delta_shift);
		value &= value_mask;
		if (value != 0) {
			value += value_add;
			value += slide;
		}
		memcpy(page + page_offset, &value, sizeof(value));
		page_offset += delta;
	}
	if (page_offset + sizeof(uint32_t) == SG_PAGE) {
		uint32_t value;
		memcpy(&value, page + page_offset, sizeof(value));
		value += slide;
		memcpy(page + page_offset, &value, sizeof(value));
	} else if (page_offset > last_page_offset) {
		return -1;
	}
	return 0;
}

int sg_slide_page_v2(uint8_t *page, uint32_t page_index, uint32_t slide, const uint8_t *si, uint64_t si_size)
{
	if (si_size < SI_V2_HDR)
		return -1;
	uint32_t pso = rd32(si + 8), psc = rd32(si + 12), peo = rd32(si + 16), pec = rd32(si + 20);
	uint64_t dm = rd64(si + 24), va = rd64(si + 32);
	if (page_index >= psc || !inside(pso, (uint64_t)psc * 2, si_size))
		return -1;
	uint16_t page_entry = rd16(si + pso + 2ull * page_index);
	if (page_entry == PAGE_ATTR_NO_REBASE)
		return 0;
	if (page_entry & PAGE_ATTR_EXTRA) {
		uint16_t chain_index = page_entry & PAGE_VALUE, info;
		do {
			if (chain_index >= pec || !inside(peo, (uint64_t)pec * 2, si_size))
				return -1;
			info = rd16(si + peo + 2ull * chain_index);
			uint16_t start = (uint16_t)((info & PAGE_VALUE) << PAGE_OFFSET_SHIFT);
			if (rebase_chain_64(page, start, slide, dm, va))
				return -1;
			chain_index++;
		} while (!(info & PAGE_ATTR_END));
		return 0;
	}
	return rebase_chain_64(page, (uint16_t)(page_entry << PAGE_OFFSET_SHIFT), slide, dm, va);
}

int sg_slide_run(int fd, const struct sg_cache *c, const struct sg_run *r, uint32_t slide, uint8_t *out, char *err,
		 size_t errn)
{
	if (!inside(r->file_off, r->size, c->file_size) || !inside(r->si_off, r->si_size, c->file_size) ||
	    r->si_size > SG_MAX_SLIDE_INFO || r->size % SG_PAGE)
		return fail(err, errn, "run outside the file");
	uint8_t *si = malloc(r->si_size);
	if (!si)
		return fail(err, errn, "out of memory");
	int rc = -1;
	if (pread_all(fd, si, r->si_size, r->si_off)) {
		fail(err, errn, "short read of slide info");
		goto out;
	}
	if (sg_check_slide_info(r, si, r->si_size, err, errn))
		goto out;
	if (pread_all(fd, out, r->size, r->file_off)) {
		fail(err, errn, "short read of the mapping");
		goto out;
	}
	for (uint64_t i = 0; i < r->size / SG_PAGE; i++)
		if (sg_slide_page_v2(out + i * SG_PAGE, (uint32_t)i, slide, si, r->si_size)) {
			fail(err, errn, "page %llu: slide failed (chain outside the page or bad extras)", (unsigned long long)i);
			goto out;
		}
	rc = 0;
out:
	free(si);
	return rc;
}
