/*
 * Host test of UMIOMFB's surface kinds (drivers/UMDisplay/iomfb/umiomfb_kind.c): log-once per
 * (format, planes), the refusal reasons, the four-character text.
 *   cc -std=c11 -Wall -Wextra -Werror -I drivers/UMDisplay/iomfb tests/gpu/umiomfb_kind_test.c \
 *      drivers/UMDisplay/iomfb/umiomfb_kind.c drivers/UMDisplay/iomfb/umiomfb_scanout.c -o umiomfb_kind_test
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#include <stdio.h>
#include <string.h>
#include "umiomfb_half.h"
#include "umiomfb_kind.h"
#include "umiomfb_scanout.h"

static int fails;
#define EXPECT(c) do { if (!(c)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); fails++; } } while (0)

int
main(void)
{
	const uint32_t b3a8 = UMIOMFB_FOURCC('b', '3', 'a', '8');
	char t[11];

	/* text */
	umiomfb_fourcc_str(UMIOMFB_PF_BGRA, t);
	EXPECT(strcmp(t, "BGRA") == 0);
	umiomfb_fourcc_str(b3a8, t);
	EXPECT(strcmp(t, "b3a8") == 0);
	umiomfb_fourcc_str(0x00000020u, t);
	EXPECT(strcmp(t, "0x00000020") == 0);
	umiomfb_fourcc_str(0xdeadbeefu, t);
	EXPECT(strcmp(t, "0xdeadbeef") == 0);

	/* what is shown: one plane (or none) of 8-bit BGRA/RGBA; the rest refused by name */
	EXPECT(umiomfb_kind_refusal(UMIOMFB_PF_BGRA, 0) == NULL);
	EXPECT(umiomfb_kind_refusal(UMIOMFB_PF_BGRA, 1) == NULL);
	EXPECT(umiomfb_kind_refusal(UMIOMFB_PF_RGBA, 1) == NULL);
	EXPECT(umiomfb_kind_refusal(UMIOMFB_PF_RGHA, 0) == NULL);   /* converted (umiomfb_half.h) */
	EXPECT(umiomfb_kind_refusal(UMIOMFB_PF_RGHA, 1) == NULL);
	EXPECT(umiomfb_kind_refusal(UMIOMFB_PF_RGHA, 2) != NULL);
	EXPECT(umiomfb_kind_refusal(UMIOMFB_PF_BGRA, 2) != NULL);
	EXPECT(umiomfb_kind_refusal(b3a8, 2) != NULL && strstr(umiomfb_kind_refusal(b3a8, 2), "plane"));
	EXPECT(umiomfb_kind_refusal(b3a8, 1) != NULL && strstr(umiomfb_kind_refusal(b3a8, 1), "BGRA"));

	/* log once per kind, then once more when the table is full */
	struct umiomfb_kinds k;
	memset(&k, 0, sizeof(k));
	EXPECT(umiomfb_kind_first(&k, UMIOMFB_PF_BGRA, 0) == 1);
	EXPECT(umiomfb_kind_first(&k, UMIOMFB_PF_BGRA, 0) == 0);
	EXPECT(umiomfb_kind_first(&k, UMIOMFB_PF_BGRA, 1) == 1);
	EXPECT(umiomfb_kind_first(&k, b3a8, 2) == 1);
	EXPECT(umiomfb_kind_first(&k, b3a8, 2) == 0);
	for (uint32_t i = 0; i < UMIOMFB_KINDS - 3; i++) {
		EXPECT(umiomfb_kind_first(&k, 1000 + i, 1) == 1);
	}
	EXPECT(k.n == UMIOMFB_KINDS && !k.full);
	EXPECT(umiomfb_kind_first(&k, 5000, 1) == 1 && k.full);
	EXPECT(umiomfb_kind_first(&k, 5001, 1) == 0);
	EXPECT(umiomfb_kind_first(&k, UMIOMFB_PF_BGRA, 1) == 0);

	printf("%s: %d failures\n", fails ? "FAIL" : "PASS", fails);
	return fails != 0;
}
