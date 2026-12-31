/*
 * Host test of UMIOMFB's mode numbers and swap-record reader (drivers/UMDisplay/iomfb/umiomfb_mode.c,
 * umiomfb_swap.c). The integer-built floats are compared with the host's own float division.
 *   cc -std=c11 -Wall -Wextra -Werror -I drivers/UMDisplay/iomfb tests/gpu/umiomfb_mode_test.c \
 *      drivers/UMDisplay/iomfb/umiomfb_mode.c drivers/UMDisplay/iomfb/umiomfb_swap.c -o umiomfb_mode_test
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#include <stdio.h>
#include <string.h>
#include "umiomfb_mode.h"
#include "umiomfb_swap.h"

static int fails;
#define EXPECT(c) do { if (!(c)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); fails++; } } while (0)

static uint32_t
fbits(float f)
{
	uint32_t u;
	memcpy(&u, &f, sizeof(u));
	return u;
}

static void
put32(uint8_t *b, size_t at, uint32_t v)
{
	b[at] = (uint8_t)v;
	b[at + 1] = (uint8_t)(v >> 8);
	b[at + 2] = (uint8_t)(v >> 16);
	b[at + 3] = (uint8_t)(v >> 24);
}

/* A record of `len` bytes with the fields at the layout's offsets, the rest 0xee. */
static void
make_record(uint8_t *b, size_t len, size_t id_at)
{
	memset(b, 0xee, len);
	put32(b, id_at, 41);                                  /* swap id */
	put32(b, id_at + 0x04, 7);                            /* layer 0 surface */
	put32(b, id_at + 0x08, 9);                            /* layer 1 (cursor) surface */
	put32(b, id_at + 0x0c, 0);
	put32(b, id_at + 0x10, 0);
	for (uint32_t i = 0; i < 4; i++) {
		put32(b, id_at + 0x14 + 16 * i, 0);
		put32(b, id_at + 0x18 + 16 * i, 0);
		put32(b, id_at + 0x1c + 16 * i, 1280 + i);
		put32(b, id_at + 0x20 + 16 * i, 800 + i);
		put32(b, id_at + 0x74 + 16 * i, 10 * i);
		put32(b, id_at + 0x78 + 16 * i, 20 * i);
		put32(b, id_at + 0x7c + 16 * i, 640 + i);
		put32(b, id_at + 0x80 + 16 * i, 400 + i);
	}
	put32(b, id_at + 0xb4, 0x3);
}

int
main(void)
{
	/* floats from integers, against the host's float division */
	static const uint64_t ratio[][2] = {
		{ 1, 1 }, { 1, 3 }, { 2, 3 }, { 3000, 254 }, { 3450, 254 }, { 1940, 254 }, { 7, 1000000 },
		{ 123456789, 1000 }, { 16777217, 1 }, { 16777219, 1 }, { (1ull << 38) - 1, 3 }, { 5, (1ull << 38) - 1 },
	};
	for (size_t i = 0; i < sizeof(ratio) / sizeof(ratio[0]); i++) {
		const float want = (float)((double)ratio[i][0] / (double)ratio[i][1]);
		const uint32_t got = umiomfb_f32_ratio(ratio[i][0], ratio[i][1]);
		if (got != fbits(want)) {
			printf("FAIL f32 %llu/%llu: %08x, want %08x\n", (unsigned long long)ratio[i][0],
			    (unsigned long long)ratio[i][1], got, fbits(want));
			fails++;
		}
	}
	EXPECT(umiomfb_f32_ratio(0, 5) == 0 && umiomfb_f32_ratio(5, 0) == 0 && umiomfb_f32_ratio(1ull << 38, 3) == 0);

	/* a 2560x1600 60 Hz display of 345 x 215 mm (others: unknown size) */
	struct umiomfb_mode m = { 2560, 1600, 60000, 345, 215 };
	EXPECT(umiomfb_mode_ok(&m) && umiomfb_mode_has_size(&m));
	EXPECT(umiomfb_interval_q32(60000) == (1ull << 32) / 60);
	EXPECT(umiomfb_interval_ns(60000) == 16666666);
	EXPECT(umiomfb_rate_q16(60000) == 60u << 16);
	EXPECT(umiomfb_rate_q16(59940) == (uint32_t)((59940ull << 16) / 1000));
	EXPECT(umiomfb_cm(345) == 35 && umiomfb_cm(215) == 22 && umiomfb_cm(3) == 1 && umiomfb_cm(0) == 0);
	EXPECT(umiomfb_ppi(&m) == 188);   /* 2560 / (345 / 25.4) = 188.47 -> 188 */
	uint32_t area[2];
	EXPECT(umiomfb_area(&m, area) == 0);
	EXPECT(area[0] == fbits((float)(215.0 / 25.4)) && area[1] == fbits((float)(345.0 / 25.4)));
	struct umiomfb_mode nosize = { 1920, 1080, 60000, 0, 0 };
	EXPECT(!umiomfb_mode_has_size(&nosize) && umiomfb_ppi(&nosize) == 0 && umiomfb_area(&nosize, area) == -1);
	struct umiomfb_mode bad = { 0, 1080, 60000, 0, 0 };
	EXPECT(!umiomfb_mode_ok(&bad));

	/* swap records: 27's 2096 bytes (newer layout), 26's 1416 (older), and a short one */
	static uint8_t rec[2096];
	struct umiomfb_swap s;
	make_record(rec, 2096, UMIOMFB_SWAP_ID_NEW);
	EXPECT(umiomfb_swap_parse(rec, 2096, &s) == 0);
	EXPECT(s.newer == 1 && s.swap_id == 41 && s.surface[0] == 7 && s.surface[1] == 9 && s.surface[2] == 0);
	EXPECT(s.src[0].w == 1280 && s.src[0].h == 800 && s.src[3].w == 1283 && s.dst[2].x == 20 &&
	    s.dst[2].y == 40 && s.dst[1].w == 641 && s.mask == 3);
	EXPECT(umiomfb_swap_changes(&s, UMIOMFB_LAYER_DESKTOP) && umiomfb_swap_changes(&s, UMIOMFB_LAYER_CURSOR) &&
	    !umiomfb_swap_changes(&s, 2) && !umiomfb_swap_changes(&s, 40));
	make_record(rec, 1416, UMIOMFB_SWAP_ID_OLD);
	EXPECT(umiomfb_swap_parse(rec, 1416, &s) == 0);
	EXPECT(s.newer == 0 && s.swap_id == 41 && s.surface[0] == 7 && s.dst[3].h == 403 && s.mask == 3);
	EXPECT(umiomfb_swap_parse(rec, UMIOMFB_SWAP_ID_OLD + UMIOMFB_SWAP_SPAN - 1, &s) == -1);
	EXPECT(umiomfb_swap_parse(rec, UMIOMFB_SWAP_ID_OLD + UMIOMFB_SWAP_SPAN, &s) == 0);
	EXPECT(umiomfb_swap_parse(NULL, 2096, &s) == -1);

	printf("%s: %d failures\n", fails ? "FAIL" : "PASS", fails);
	return fails != 0;
}
