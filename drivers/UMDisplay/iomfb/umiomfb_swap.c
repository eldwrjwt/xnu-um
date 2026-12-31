/*
 * UMIOMFB swap record fields (umiomfb_swap.h).
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * UM-COMPONENT: kext
 */
#include "umiomfb_swap.h"

static uint32_t
le32(const uint8_t *p)
{
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static struct umiomfb_rect
rect_at(const uint8_t *p)
{
	struct umiomfb_rect r = { le32(p), le32(p + 4), le32(p + 8), le32(p + 12) };
	return r;
}

int
umiomfb_swap_parse(const void *rec, size_t len, struct umiomfb_swap *out)
{
	const uint8_t *b = (const uint8_t *)rec;
	const uint32_t newer = len >= UMIOMFB_SWAP_NEW_MIN;
	const size_t at = newer ? UMIOMFB_SWAP_ID_NEW : UMIOMFB_SWAP_ID_OLD;

	if (rec == NULL || len < at + UMIOMFB_SWAP_SPAN) {
		return -1;
	}
	out->newer = newer;
	out->swap_id = le32(b + at);
	for (uint32_t i = 0; i < UMIOMFB_SWAP_LAYERS; i++) {
		out->surface[i] = le32(b + at + 0x04 + 4 * i);
		out->src[i] = rect_at(b + at + 0x14 + 16 * i);
		out->dst[i] = rect_at(b + at + 0x74 + 16 * i);
	}
	out->mask = le32(b + at + 0xb4);
	return 0;
}

int
umiomfb_swap_changes(const struct umiomfb_swap *s, uint32_t layer)
{
	return layer < 32 && (s->mask & (1u << layer)) != 0;
}
