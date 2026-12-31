/*
 * Host unit test of the UMIOMFB call table (drivers/UMDisplay/iomfb/umiomfb_calls.c): the shapes
 * the design read from macOS 27 (docs/iomfb.md), the verdicts, log-once and the record hash.
 *   cc -std=c11 -Wall -Wextra -Werror -I drivers/UMDisplay/iomfb tests/gpu/umiomfb_calls_test.c \
 *      drivers/UMDisplay/iomfb/umiomfb_calls.c -o umiomfb_calls_test && ./umiomfb_calls_test
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#include <stdio.h>
#include <string.h>
#include "umiomfb_calls.h"

static int fails;

#define EXPECT(cond) do { if (!(cond)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); fails++; } } while (0)

static enum umiomfb_verdict
check(uint32_t sel, uint32_t si, uint32_t so, uint32_t sti, uint32_t sto)
{
	const struct umiomfb_call *row;
	return umiomfb_check(sel, si, so, sti, sto, &row);
}

int
main(void)
{
	/* every row: a selector in range, unique, and a name */
	for (size_t i = 0; i < umiomfb_count(); i++) {
		const struct umiomfb_call *a = umiomfb_at(i);
		EXPECT(a->sel < UMIOMFB_MAX_SEL);
		EXPECT(a->name && a->name[0]);
		for (size_t j = i + 1; j < umiomfb_count(); j++) {
			EXPECT(umiomfb_at(j)->sel != a->sel);
		}
	}
	EXPECT(umiomfb_at(umiomfb_count()) == NULL);
	EXPECT(umiomfb_count() == 15);

	/* the read shapes (27's decode) */
	EXPECT(check(5, 0, 0, 2096, 0) == UMIOMFB_OK);     /* SwapEnd, 27 */
	EXPECT(check(5, 0, 0, 1416, 0) == UMIOMFB_OK);     /* SwapEnd, 26 */
	EXPECT(check(5, 0, 0, 2000, 0) == UMIOMFB_BAD_SHAPE);
	EXPECT(check(5, 1, 0, 2096, 0) == UMIOMFB_BAD_SHAPE);
	EXPECT(check(6, 3, 0, 0, 0) == UMIOMFB_OK);        /* SwapWait */
	EXPECT(check(6, 2, 0, 0, 0) == UMIOMFB_BAD_SHAPE);
	EXPECT(check(72, 4, 0, 0, 0) == UMIOMFB_OK);       /* Enable/DisableNotifications */
	EXPECT(check(12, 1, 0, 0, 0) == UMIOMFB_OK);       /* RequestPowerChange */
	EXPECT(check(73, 2, 0, 0, 0) == UMIOMFB_OK);       /* ChangeFrameInfo */
	EXPECT(check(23, 2, 0, 0, 0) == UMIOMFB_OK);       /* SetDigitalOutMode */
	EXPECT(check(72, 3, 0, 0, 0) == UMIOMFB_OK);       /* 3 in by the other project's reading */

	/* the display calls (the other project's reading) */
	EXPECT(check(8, 0, 2, 0, 0) == UMIOMFB_OK);        /* GetDisplaySize */
	EXPECT(check(8, 0, 1, 0, 0) == UMIOMFB_BAD_SHAPE);
	EXPECT(check(18, 0, 1, 0, 0) == UMIOMFB_OK);       /* IsMainDisplay */
	EXPECT(check(28, 0, 1, 0, 0) == UMIOMFB_OK);       /* GetDotPitch */
	EXPECT(check(29, 0, 0, 0, 8) == UMIOMFB_OK);       /* GetDisplayArea, 8 bytes */
	EXPECT(umiomfb_find(8)->mark == UMIOMFB_OTHER && umiomfb_find(5)->mark == UMIOMFB_READ);

	/* unread fields take any value */
	EXPECT(check(4, 0, 1, 0, 0) == UMIOMFB_OK);        /* SwapBegin, out count unread */
	EXPECT(check(4, 0, 3, 0, 0) == UMIOMFB_OK);
	EXPECT(check(4, 1, 1, 0, 0) == UMIOMFB_BAD_SHAPE); /* but its 0 in is read */
	EXPECT(check(29, 0, 0, 0, 64) == UMIOMFB_OK);      /* GetDisplayArea, out size unread */
	EXPECT(check(74, 1, 2, 0, 16) == UMIOMFB_OK);      /* SupportedFrameInfo */
	EXPECT(check(25, 0, 1, 0, 0) == UMIOMFB_OK);       /* GetDigitalOutState */
	EXPECT(check(79, 2, 0, 0, 44) == UMIOMFB_OK);      /* GetBlock 0x41 */
	EXPECT(check(79, 2, 1, 0, 44) == UMIOMFB_BAD_SHAPE);
	EXPECT(umiomfb_find(79)->answer == UMIOMFB_GET_BLOCK);
	{
		uint8_t b[UMIOMFB_BLOCK_OUT_MODE_SIZE];
		memset(b, 0xa5, sizeof(b));
		umiomfb_block_out_mode(b);
		int rest = 0;
		for (size_t i = 0; i < sizeof(b); i++) {
			rest |= (i >= 4 && i < 12) ? 0 : b[i];
		}
		EXPECT(b[4] == 1 && b[5] == 0 && b[6] == 0 && b[7] == 0);
		EXPECT(b[8] == 1 && b[9] == 0 && b[10] == 0 && b[11] == 0);
		EXPECT(rest == 0);
	}

	/* selectors outside the table */
	EXPECT(check(0, 0, 0, 0, 0) == UMIOMFB_NO_SUCH);
	EXPECT(check(52, 1, 0, 0, 0) == UMIOMFB_NO_SUCH);  /* SwapCancel: second tier, not answered */
	EXPECT(check(98, 0, 1, 0, 0) == UMIOMFB_NO_SUCH);  /* new on 27, left out */
	EXPECT(check(1000, 0, 0, 0, 0) == UMIOMFB_NO_SUCH);
	{
		const struct umiomfb_call *row = (const struct umiomfb_call *)1;
		EXPECT(umiomfb_check(52, 1, 0, 0, 0, &row) == UMIOMFB_NO_SUCH && row == NULL);
	}

	/* SwapSetColorMatrix (69): 136 bytes in, nothing out */
	EXPECT(check(69, 0, 0, 136, 0) == UMIOMFB_OK);
	EXPECT(check(69, 0, 0, 128, 0) == UMIOMFB_BAD_SHAPE);
	EXPECT(check(69, 1, 0, 136, 0) == UMIOMFB_BAD_SHAPE);
	EXPECT(umiomfb_find(69)->answer == UMIOMFB_COLOR_MATRIX && umiomfb_find(69)->mark == UMIOMFB_READ);

	/* answers: no row answers unsupported any more (SwapWait waits, 69 is accepted) */
	EXPECT(umiomfb_find(4)->answer == UMIOMFB_SWAP_BEGIN);
	EXPECT(umiomfb_find(5)->answer == UMIOMFB_SWAP_END);
	{
		int others = 0;
		for (size_t i = 0; i < umiomfb_count(); i++) {
			others += umiomfb_at(i)->answer == UMIOMFB_UNSUPPORTED;
		}
		EXPECT(others == 0);
		EXPECT(umiomfb_find(6)->answer == UMIOMFB_SWAP_WAIT && umiomfb_find(23)->answer == UMIOMFB_OUT_MODE_SET);
		EXPECT(umiomfb_find(8)->answer == UMIOMFB_DISPLAY_SIZE && umiomfb_find(74)->answer == UMIOMFB_REPORTS_LIST);
		EXPECT(umiomfb_find(29)->answer == UMIOMFB_DISPLAY_AREA && umiomfb_find(12)->answer == UMIOMFB_POWER_SET);
	}

	/* log once */
	{
		struct umiomfb_seen s;
		memset(&s, 0, sizeof(s));
		EXPECT(umiomfb_first(&s, 5) == 1);
		EXPECT(umiomfb_first(&s, 5) == 0);
		EXPECT(umiomfb_first(&s, 72) == 1);
		EXPECT(umiomfb_first(&s, 127) == 1);
		EXPECT(umiomfb_first(&s, 500) == 0);   /* shares the last bit */
		EXPECT(umiomfb_first(&s, 4) == 1);
	}

	/* FNV-1a 32 reference values */
	EXPECT(umiomfb_fnv1a("", 0) == 2166136261u);
	EXPECT(umiomfb_fnv1a("a", 1) == 0xe40c292cu);
	EXPECT(umiomfb_fnv1a("foobar", 6) == 0xbf9cf968u);

	printf("%s: %d failures\n", fails ? "FAIL" : "PASS", fails);
	return fails != 0;
}
