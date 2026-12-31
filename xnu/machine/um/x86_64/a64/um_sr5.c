/* um_sr5.h. Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent */
#include <string.h>
#include "um_sr5.h"

#define SR5_HDR      24u                /* struct vm_shared_region_slide_info_entry_v5 up to page_starts */
#define SR5_NONE     0xffffu            /* DYLD_CACHE_SLIDE_V5_PAGE_ATTR_NO_REBASE */
#define SR5_OFF      0x3ffffffffull     /* bits 0 to 33: offset from the region's start */

bool
um_sr5_init(struct um_sr5 *s, const void *info, size_t size, uint64_t map_size, uint64_t region_base,
    uint64_t region_size, uint32_t slide, um_sr5_sign_t sign, void *ctx)
{
	struct { uint32_t version, page_size, nstarts, pad; uint64_t value_add; } h;

	_Static_assert(sizeof(h) == SR5_HDR, "slide info header");
	memset(s, 0, sizeof(*s));
	if (info == NULL || size < sizeof(h)) {
		return false;
	}
	memcpy(&h, info, sizeof(h));
	if (h.version != 5 || h.page_size != UM_SR5_BLOCK || h.value_add != region_base ||
	    h.nstarts > (size - sizeof(h)) / sizeof(uint16_t)) {
		return false;
	}
	if (map_size == 0 || (map_size & (UM_SR5_BLOCK - 1)) != 0 || map_size / UM_SR5_BLOCK != h.nstarts) {
		return false;
	}
	if ((slide & (UM_SR5_BLOCK - 1)) != 0 || region_size == 0 || region_size > SR5_OFF + 1 ||
	    region_base + slide < region_base || region_base + slide + region_size < region_base + slide) {
		return false;
	}
	s->starts = (const uint8_t *)info + SR5_HDR;
	s->nstarts = h.nstarts;
	s->base = region_base + slide;
	s->limit = region_size;
	s->sign = sign;
	s->ctx = ctx;
	return true;
}

/* a chain position must be 8-byte aligned and inside the block */
static bool
sr5_go(struct um_sr5_walk *w, uint32_t pos)
{
	if ((pos & 7) != 0 || pos >= UM_SR5_BLOCK) {
		w->bad = true;
		return false;
	}
	w->next = pos;
	return true;
}

bool
um_sr5_begin(const struct um_sr5 *s, uint32_t block, struct um_sr5_walk *w)
{
	uint16_t start;

	w->next = UM_SR5_BLOCK;
	w->sub = 0;
	w->bad = false;
	if (block >= s->nstarts) {
		w->bad = true;
		return false;
	}
	memcpy(&start, s->starts + (size_t)block * sizeof(start), sizeof(start));
	return start == SR5_NONE || sr5_go(w, start);
}

bool
um_sr5_skip_to(struct um_sr5_walk *w, uint32_t sub)
{
	if (w->bad || sub < w->sub || sub >= UM_SR5_BLOCK / UM_SR5_PAGE || w->next < sub * UM_SR5_PAGE) {
		return false;
	}
	w->sub = sub;
	return true;
}

bool
um_sr5_page(const struct um_sr5 *s, struct um_sr5_walk *w, void *page, uint64_t uva, bool write)
{
	const uint32_t lo = w->sub * UM_SR5_PAGE, hi = lo + UM_SR5_PAGE;

	if (w->bad || w->sub >= UM_SR5_BLOCK / UM_SR5_PAGE) {
		return false;
	}
	w->sub++;
	while (w->next < hi) {          /* next >= lo: pages come in order and a chain only goes forward */
		uint8_t *at = (uint8_t *)page + (w->next - lo);
		uint64_t v, p;
		memcpy(&v, at, sizeof(v));
		const uint32_t delta = (uint32_t)((v >> 52) & 0x7ff) * 8;

		if (write) {
			if ((v & SR5_OFF) >= s->limit) {
				w->bad = true;
				return false;
			}
			p = s->base + (v & SR5_OFF);
			if ((v >> 63) == 0) {
				p += ((v >> 34) & 0xff) << 56;          /* the program's own top byte */
			} else if (s->sign != NULL) {
				uint64_t mod = (v >> 34) & 0xffff;
				if ((v >> 50) & 1) {                    /* blended with the pointer's own address, as the compiler does it */
					mod = ((uva + (w->next - lo)) & 0xffffffffffffull) | mod << 48;
				}
				p = s->sign(s->ctx, p, mod, (v >> 51) & 1);
			}
			memcpy(at, &p, sizeof(p));
		}
		if (delta == 0) {
			w->next = UM_SR5_BLOCK;
			break;
		}
		if (!sr5_go(w, w->next + delta)) {
			return false;
		}
	}
	return true;
}
