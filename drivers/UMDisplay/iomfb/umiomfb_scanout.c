/*
 * UMIOMFB scanout helpers (umiomfb_scanout.h).
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * UM-COMPONENT: kext
 */
#include "umiomfb_scanout.h"

/* enum umdisp_format values (include/um/dev_display.h), repeated so this file needs no header. */
#define UMDISP_FMT_XRGB8888_ 1u   /* bytes B,G,R,X */
#define UMDISP_FMT_XBGR8888_ 3u   /* bytes R,G,B,X */

uint32_t
umiomfb_scanout_format(uint32_t pixel_format)
{
	switch (pixel_format) {
	case UMIOMFB_PF_BGRA:
		return UMDISP_FMT_XRGB8888_;
	case UMIOMFB_PF_RGBA:
		return UMDISP_FMT_XBGR8888_;
	default:
		return 0;
	}
}

enum umiomfb_scanout_err
umiomfb_scanout_check(const struct umiomfb_surface *s)
{
	if (umiomfb_scanout_format(s->pixel_format) == 0) {
		return UMIOMFB_SO_FORMAT;
	}
	if (s->width == 0 || s->height == 0 || (uint64_t)s->bytes_per_row < (uint64_t)s->width * 4) {
		return UMIOMFB_SO_GEOMETRY;
	}
	const uint64_t plane = (uint64_t)s->height * s->bytes_per_row;
	if (s->base_offset > s->alloc_size || plane > s->alloc_size - s->base_offset) {
		return UMIOMFB_SO_GEOMETRY;
	}
	return UMIOMFB_SO_OK;
}

enum umiomfb_scanout_err
umiomfb_scanout_runs(const struct umiomfb_surface *s, const struct umiomfb_run *runs, size_t nruns,
    struct umiomfb_run *out, size_t max, size_t *n)
{
	enum umiomfb_scanout_err e = umiomfb_scanout_check(s);

	*n = 0;
	if (e != UMIOMFB_SO_OK) {
		return e;
	}
	const uint64_t from = s->base_offset;
	const uint64_t to = from + (uint64_t)s->height * s->bytes_per_row;
	uint64_t at = 0;      /* allocation offset of runs[i] */
	uint64_t covered = 0; /* plane bytes placed */
	size_t k = 0;

	for (size_t i = 0; i < nruns && at < to; i++) {
		const uint64_t r0 = at, r1 = at + runs[i].len;
		at = r1;
		if (runs[i].len == 0 || r1 <= from) {
			continue;
		}
		const uint64_t lo = r0 > from ? r0 : from;
		const uint64_t hi = r1 < to ? r1 : to;
		const uint64_t pa = runs[i].pa + (lo - r0);
		const uint64_t len = hi - lo;
		if (k > 0 && out[k - 1].pa + out[k - 1].len == pa) {
			out[k - 1].len += len;
		} else {
			if (k == max) {
				return UMIOMFB_SO_SEGMENTS;
			}
			out[k].pa = pa;
			out[k].len = len;
			k++;
		}
		covered += len;
	}
	if (covered != to - from) {
		return UMIOMFB_SO_SEGMENTS;
	}
	*n = k;
	return UMIOMFB_SO_OK;
}
