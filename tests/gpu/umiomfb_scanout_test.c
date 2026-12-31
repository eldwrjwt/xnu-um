/*
 * Host test of UMIOMFB's surface-to-scanout helpers (drivers/UMDisplay/iomfb/umiomfb_scanout.c), and a
 * display-backend frame: a surface laid out over scattered "guest pages" is gathered by its runs, as
 * display0 reads a scanout, and written as a PNG by the backend's own writer (host/dev/display/png.c).
 * The PNG is then checked by tests/gpu/check_png.py.
 *   cc -std=c11 -Wall -Wextra -Werror -I drivers/UMDisplay/iomfb tests/gpu/umiomfb_scanout_test.c \
 *      drivers/UMDisplay/iomfb/umiomfb_scanout.c host/dev/display/png.c -o umiomfb_scanout_test
 *   ./umiomfb_scanout_test OUT.png && python3 tests/gpu/check_png.py OUT.png 40 30
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "umiomfb_scanout.h"

int umdisp_write_png(const char *path, const void *pixels, uint32_t w, uint32_t h, uint32_t stride,
    uint32_t fmt);

static int fails;
#define EXPECT(c) do { if (!(c)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); fails++; } } while (0)

static struct umiomfb_surface
surf(uint32_t w, uint32_t h, uint32_t bpr, uint32_t pf, uint64_t base, uint64_t alloc)
{
	struct umiomfb_surface s = { w, h, bpr, pf, base, alloc };
	return s;
}

int
main(int argc, char **argv)
{
	/* formats */
	EXPECT(umiomfb_scanout_format(UMIOMFB_PF_BGRA) == 1);
	EXPECT(umiomfb_scanout_format(UMIOMFB_PF_RGBA) == 3);
	EXPECT(umiomfb_scanout_format(UMIOMFB_FOURCC('w', '3', '0', 'r')) == 0);

	/* geometry */
	struct umiomfb_surface s = surf(40, 30, 192, UMIOMFB_PF_BGRA, 0, 30 * 192);
	EXPECT(umiomfb_scanout_check(&s) == UMIOMFB_SO_OK);
	s.bytes_per_row = 156;
	EXPECT(umiomfb_scanout_check(&s) == UMIOMFB_SO_GEOMETRY);        /* rows shorter than 160 */
	s = surf(40, 30, 192, UMIOMFB_PF_BGRA, 64, 30 * 192);
	EXPECT(umiomfb_scanout_check(&s) == UMIOMFB_SO_GEOMETRY);        /* past the allocation */
	s = surf(0, 30, 192, UMIOMFB_PF_BGRA, 0, 30 * 192);
	EXPECT(umiomfb_scanout_check(&s) == UMIOMFB_SO_GEOMETRY);
	s = surf(40, 30, 192, 0x12345678, 0, 30 * 192);
	EXPECT(umiomfb_scanout_check(&s) == UMIOMFB_SO_FORMAT);

	/* runs: merge adjacent, trim to the plane, refuse a gap or too many */
	{
		struct umiomfb_run in[4] = { { 0x10000, 4096 }, { 0x11000, 4096 }, { 0x40000, 4096 }, { 0x90000, 4096 } };
		struct umiomfb_run out[4];
		size_t n = 9;
		s = surf(40, 30, 192, UMIOMFB_PF_BGRA, 100, 4 * 4096);   /* plane 5760 bytes from offset 100 */
		EXPECT(umiomfb_scanout_runs(&s, in, 4, out, 4, &n) == UMIOMFB_SO_OK);
		EXPECT(n == 1 && out[0].pa == 0x10000 + 100 && out[0].len == 5760);
		s = surf(40, 60, 192, UMIOMFB_PF_BGRA, 4000, 4 * 4096);  /* 11520 bytes from 4000: four runs in */
		EXPECT(umiomfb_scanout_runs(&s, in, 4, out, 4, &n) == UMIOMFB_SO_OK);
		/* runs 0 and 1 are contiguous and merge; runs 2 and 3 are not: three out */
		EXPECT(n == 3 && out[0].pa == 0x10000 + 4000 && out[0].len == 8192 - 4000 &&
		    out[1].pa == 0x40000 && out[1].len == 4096 &&
		    out[2].pa == 0x90000 && out[2].len == 11520 - (8192 - 4000) - 4096);
		EXPECT(umiomfb_scanout_runs(&s, in, 4, out, 1, &n) == UMIOMFB_SO_SEGMENTS && n == 0);
		EXPECT(umiomfb_scanout_runs(&s, in, 2, out, 4, &n) == UMIOMFB_SO_SEGMENTS);  /* runs end early */
	}

	/* the frame: a 40x30 BGRA surface, rows of 192 bytes, over three scattered 4 KiB "pages" */
	{
		enum { W = 40, H = 30, BPR = 192, PAGE = 4096 };
		static uint8_t ram[16 * PAGE];         /* "guest RAM" */
		static uint8_t surface[3 * PAGE];      /* the surface as the process sees it */
		const uint64_t pages[3] = { 9 * PAGE, 2 * PAGE, 13 * PAGE };
		for (uint32_t y = 0; y < H; y++) {
			for (uint32_t x = 0; x < W; x++) {
				uint8_t *p = surface + y * BPR + x * 4;
				p[0] = (uint8_t)(x * 6);       /* B */
				p[1] = (uint8_t)(y * 8);       /* G */
				p[2] = (x == W / 2 && y == H / 2) ? 0xff : 0x20;   /* R */
				p[3] = 0xff;
			}
		}
		for (int i = 0; i < 3; i++) {
			memcpy(ram + pages[i], surface + i * PAGE, PAGE);
		}
		struct umiomfb_run in[3] = { { pages[0], PAGE }, { pages[1], PAGE }, { pages[2], PAGE } };
		struct umiomfb_run out[3];
		size_t n = 0;
		s = surf(W, H, BPR, UMIOMFB_PF_BGRA, 0, 3 * PAGE);
		EXPECT(umiomfb_scanout_runs(&s, in, 3, out, 3, &n) == UMIOMFB_SO_OK && n == 2);
		/* gather as display0 does: the runs in order give the plane's bytes */
		static uint8_t plane[H * BPR];
		size_t at = 0;
		for (size_t i = 0; i < n; i++) {
			memcpy(plane + at, ram + out[i].pa, out[i].len);
			at += out[i].len;
		}
		EXPECT(at == H * BPR && memcmp(plane, surface, H * BPR) == 0);
		if (argc > 1) {
			EXPECT(umdisp_write_png(argv[1], plane, W, H, BPR, umiomfb_scanout_format(s.pixel_format)) == 0);
		}
	}

	printf("%s: %d failures\n", fails ? "FAIL" : "PASS", fails);
	return fails != 0;
}
