/*
 * Host test of UMIOMFB's half-float conversion (drivers/UMDisplay/iomfb/umiomfb_half.c): the integer table
 * against a double reference for all 65536 halves, named values, the checks before any read or write, and
 * the conversion's byte order and bounds (guard bytes around the output stay untouched).
 *   cc -std=c11 -Wall -Wextra -Werror -I drivers/UMDisplay/iomfb tests/gpu/umiomfb_half_test.c \
 *      drivers/UMDisplay/iomfb/umiomfb_half.c -lm -o umiomfb_half_test
 * (Floating point here is the host test's own, as the reference; the kext code has none.)
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "umiomfb_half.h"

static int fails;
#define EXPECT(c) do { if (!(c)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); fails++; } } while (0)

static double
half_value(uint32_t h)
{
	const int sign = (int)(h >> 15), e = (int)((h >> 10) & 31u), m = (int)(h & 1023u);
	double v;
	if (e == 31) {
		v = m ? NAN : INFINITY;
	} else if (e == 0) {
		v = ldexp((double)m, -24);
	} else {
		v = ldexp((double)(1024 + m), e - 25);
	}
	return sign ? -v : v;
}

static uint8_t
reference(uint32_t h)
{
	const double v = half_value(h);
	if (isnan(v) || v <= 0.0) {
		return 0;
	}
	if (v >= 1.0) {
		return 255;
	}
	return (uint8_t)floor(v * 255.0 + 0.5);
}

static void
put_half(uint8_t *p, uint32_t h)
{
	p[0] = (uint8_t)(h & 0xffu);
	p[1] = (uint8_t)(h >> 8);
}

int
main(void)
{
	static uint8_t t[UMIOMFB_HALF_TABLE];
	umiomfb_half_table(t);

	/* the table: every half against the reference */
	uint32_t bad = 0;
	for (uint32_t h = 0; h < UMIOMFB_HALF_TABLE; h++) {
		if (t[h] != reference(h)) {
			if (bad++ < 5) {
				printf("FAIL table %#06x: %u, reference %u\n", h, t[h], reference(h));
			}
		}
	}
	EXPECT(bad == 0);
	EXPECT(t[0x0000] == 0);        /* +0 */
	EXPECT(t[0x8000] == 0);        /* -0 */
	EXPECT(t[0x3c00] == 255);      /* 1.0 */
	EXPECT(t[0x3800] == 128);      /* 0.5: 127.5 rounds up */
	EXPECT(t[0x3bff] == 255);      /* 0.99951: 254.875 */
	EXPECT(t[0x4000] == 255);      /* 2.0 clamped (extended range) */
	EXPECT(t[0xbc00] == 0);        /* -1.0 clamped */
	EXPECT(t[0x7c00] == 255);      /* +inf */
	EXPECT(t[0xfc00] == 0);        /* -inf */
	EXPECT(t[0x7e00] == 0);        /* NaN */
	EXPECT(t[0x0001] == 0);        /* smallest subnormal */
	EXPECT(t[0x1c03] == 1);        /* 0.0039 = 0.995 / 255: rounds to 1 */

	/* checks */
	struct umiomfb_surface s = { 5, 3, 48, UMIOMFB_PF_RGHA, 64, 64 + 3 * 48 };
	EXPECT(umiomfb_half_check(&s, s.alloc_size, 5 * 3 * 4) == UMIOMFB_SO_OK);
	EXPECT(umiomfb_half_check(&s, s.alloc_size - 1, 5 * 3 * 4) == UMIOMFB_SO_GEOMETRY);   /* allocation past readable */
	EXPECT(umiomfb_half_check(&s, s.alloc_size, 5 * 3 * 4 - 1) == UMIOMFB_SO_GEOMETRY);   /* output too small */
	struct umiomfb_surface b = s;
	b.pixel_format = UMIOMFB_PF_BGRA;
	EXPECT(umiomfb_half_check(&b, b.alloc_size, 1u << 20) == UMIOMFB_SO_FORMAT);
	b = s;
	b.bytes_per_row = 39;      /* < 5 * 8 */
	EXPECT(umiomfb_half_check(&b, b.alloc_size, 1u << 20) == UMIOMFB_SO_GEOMETRY);
	b = s;
	b.alloc_size = 64 + 3 * 48 - 1;   /* plane past the allocation */
	EXPECT(umiomfb_half_check(&b, 1u << 20, 1u << 20) == UMIOMFB_SO_GEOMETRY);
	b = s;
	b.base_offset = b.alloc_size + 1;
	EXPECT(umiomfb_half_check(&b, 1u << 20, 1u << 20) == UMIOMFB_SO_GEOMETRY);
	b = s;
	b.width = 0;
	EXPECT(umiomfb_half_check(&b, 1u << 20, 1u << 20) == UMIOMFB_SO_GEOMETRY);
	b = s;
	b.width = 16385;
	b.bytes_per_row = 16385 * 8;
	b.height = 1;
	b.alloc_size = b.bytes_per_row;
	b.base_offset = 0;
	EXPECT(umiomfb_half_check(&b, 1u << 20, 1u << 20) == UMIOMFB_SO_GEOMETRY);
	b = s;
	b.height = 0xffffffffu;    /* height * row bytes past any allocation, no overflow */
	EXPECT(umiomfb_half_check(&b, 1u << 20, 1u << 20) == UMIOMFB_SO_GEOMETRY);

	/* conversion: byte order, padding bytes of a row not read into the output, guards untouched */
	uint8_t *src = malloc(s.alloc_size);
	uint8_t *out = malloc(16 + 5 * 3 * 4 + 16);
	EXPECT(src != NULL && out != NULL);
	if (src != NULL && out != NULL) {
		memset(src, 0xee, s.alloc_size);
		for (uint32_t y = 0; y < s.height; y++) {
			for (uint32_t x = 0; x < s.width; x++) {
				uint8_t *p = src + s.base_offset + (size_t)y * s.bytes_per_row + (size_t)x * 8;
				put_half(p + 0, 0x3c00);        /* R 1.0 */
				put_half(p + 2, 0x3800);        /* G 0.5 */
				put_half(p + 4, 0x0000);        /* B 0 */
				put_half(p + 6, 0x3c00);        /* A */
			}
		}
		memset(out, 0x5a, 16 + 5 * 3 * 4 + 16);
		umiomfb_half_rows(&s, src, out + 16, t);
		int ok = 1;
		for (uint32_t i = 0; i < 16; i++) {
			ok = ok && out[i] == 0x5a && out[16 + 5 * 3 * 4 + i] == 0x5a;
		}
		EXPECT(ok);
		for (uint32_t i = 0; i < 5 * 3; i++) {
			const uint8_t *px = out + 16 + i * 4;
			ok = ok && px[0] == 0 && px[1] == 128 && px[2] == 255 && px[3] == 255;   /* B G R X */
		}
		EXPECT(ok);

		/* counts: all 15 lit and non-zero, none alpha 0; then pixel 0 all zero, pixel 1 a tiny red that
		 * converts to black (0x0001) with the rest 0, pixel 2 alpha -0; padding bytes (0xee) never counted */
		struct umiomfb_half_counts c = { 9, 9, 9 };
		umiomfb_half_count(&s, src, t, &c);
		EXPECT(c.nonzero == 15 && c.lit == 15 && c.alpha0 == 0);
		uint8_t *p0 = src + s.base_offset;
		memset(p0, 0, 8);
		memset(p0 + 8, 0, 8);
		put_half(p0 + 8, 0x0001);
		put_half(p0 + 16 + 6, 0x8000);
		umiomfb_half_count(&s, src, t, &c);
		EXPECT(c.nonzero == 14 && c.lit == 13 && c.alpha0 == 3);   /* pixels 0 and 1 have alpha +0 too */
	}
	free(src);
	free(out);

	printf("%s: %d failures\n", fails ? "FAIL" : "PASS", fails);
	return fails != 0;
}
