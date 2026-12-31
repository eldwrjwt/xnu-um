/*
 * UMIOMFB half-float surfaces (umiomfb_half.h).
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * UM-COMPONENT: kext
 */
#include "umiomfb_half.h"

/* A half: sign 1 bit, exponent 5 (bias 15), mantissa 10. Normal: (1024 + m) * 2^(e - 25); subnormal
 * (e = 0): m * 2^-24. So v * 255 = num >> shift with num = (1024 + m) * 255 (or m * 255) and shift
 * = 25 - e (or 24); rounded by adding half of 2^shift first. v >= 1 exactly when e >= 15. */
void
umiomfb_half_table(uint8_t *t)
{
	for (uint32_t h = 0; h < UMIOMFB_HALF_TABLE; h++) {
		const uint32_t sign = h >> 15, e = (h >> 10) & 31u, m = h & 1023u;
		uint32_t v;
		if (e == 31u) {
			v = (m == 0 && sign == 0) ? 255u : 0u;      /* +inf 255; -inf and NaN 0 */
		} else if (sign != 0) {
			v = 0;                                      /* below 0 (and -0) */
		} else if (e >= 15u) {
			v = 255;                                    /* 1.0 and above */
		} else {
			const uint32_t num = (e == 0 ? m : 1024u + m) * 255u;   /* < 2^19 */
			const uint32_t shift = e == 0 ? 24u : 25u - e;           /* 11..24 */
			v = (num + (1u << (shift - 1))) >> shift;
			if (v > 255u) {
				v = 255u;
			}
		}
		t[h] = (uint8_t)v;
	}
}

enum umiomfb_scanout_err
umiomfb_half_check(const struct umiomfb_surface *s, uint64_t src_len, uint64_t dst_len)
{
	if (s->pixel_format != UMIOMFB_PF_RGHA) {
		return UMIOMFB_SO_FORMAT;
	}
	if (s->width == 0 || s->height == 0 || s->width > 16384u || s->height > 16384u ||
	    (uint64_t)s->bytes_per_row < (uint64_t)s->width * 8u) {
		return UMIOMFB_SO_GEOMETRY;
	}
	const uint64_t plane = (uint64_t)s->height * s->bytes_per_row;   /* < 2^46: no overflow */
	if (s->alloc_size > src_len || s->base_offset > s->alloc_size || plane > s->alloc_size - s->base_offset) {
		return UMIOMFB_SO_GEOMETRY;
	}
	if ((uint64_t)s->width * 4u * s->height > dst_len) {
		return UMIOMFB_SO_GEOMETRY;
	}
	return UMIOMFB_SO_OK;
}

static inline uint32_t
half_at(const uint8_t *p)
{
	return (uint32_t)p[0] | (uint32_t)p[1] << 8;
}

void
umiomfb_half_rows(const struct umiomfb_surface *s, const uint8_t *src, uint8_t *dst, const uint8_t *t)
{
	const uint8_t *row = src + s->base_offset;
	for (uint32_t y = 0; y < s->height; y++, row += s->bytes_per_row) {
		const uint8_t *in = row;
		uint8_t *out = dst + (size_t)y * s->width * 4u;
		/* byte by byte with table loads: no vector code (checked on the object, build.sh) */
#ifdef __clang__
#pragma clang loop vectorize(disable) interleave(disable)
#endif
		for (uint32_t x = 0; x < s->width; x++, in += 8, out += 4) {
			out[0] = t[half_at(in + 4)];    /* B */
			out[1] = t[half_at(in + 2)];    /* G */
			out[2] = t[half_at(in + 0)];    /* R */
			out[3] = 255u;                  /* X */
		}
	}
}

void
umiomfb_half_count(const struct umiomfb_surface *s, const uint8_t *src, const uint8_t *t,
    struct umiomfb_half_counts *c)
{
	uint64_t nonzero = 0, lit = 0, alpha0 = 0;
	const uint8_t *row = src + s->base_offset;
	for (uint32_t y = 0; y < s->height; y++, row += s->bytes_per_row) {
		const uint8_t *in = row;
#ifdef __clang__
#pragma clang loop vectorize(disable) interleave(disable)
#endif
		for (uint32_t x = 0; x < s->width; x++, in += 8) {
			const uint32_t r = half_at(in + 0), g = half_at(in + 2), b = half_at(in + 4), a = half_at(in + 6);
			nonzero += (r | g | b | a) != 0;
			lit += (t[r] | t[g] | t[b]) != 0;
			alpha0 += (a & 0x7fffu) == 0;
		}
	}
	c->nonzero = nonzero;
	c->lit = lit;
	c->alpha0 = alpha0;
}
