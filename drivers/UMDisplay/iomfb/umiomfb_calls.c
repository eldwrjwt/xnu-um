/*
 * UMIOMFB call table (umiomfb_calls.h). The smallest list that is enough (docs/iomfb.md), plus the display
 * calls of another project's published reading (marked OTHER); every other selector is UMIOMFB_NO_SUCH
 * and answers kIOReturnUnsupported.
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * UM-COMPONENT: kext
 */
#include "umiomfb_calls.h"

#define U UMIOMFB_UNREAD

/* sel, name, scalars in, scalars out, struct in (27), struct in (26 if different), struct out, mark, answer */
static const struct umiomfb_call umiomfb_table[] = {
	/* frames */
	{  4, "SwapBegin",                 0, U,    0,    0, 0, UMIOMFB_OTHER, UMIOMFB_SWAP_BEGIN },   /* out count unread; id in out 0 by OTHER */
	{  5, "SwapEnd",                   0, 0, 2096, 1416, 0, UMIOMFB_READ,  UMIOMFB_SWAP_END },
	{  6, "SwapWait",                  3, 0,    0,    0, 0, UMIOMFB_READ,  UMIOMFB_SWAP_WAIT },     /* the 3 scalars not read */
	{ 69, "SwapSetColorMatrix",        0, 0,  136,    0, 0, UMIOMFB_READ,  UMIOMFB_COLOR_MATRIX },
	/* the display */
	{  8, "GetDisplaySize",            0, 2,    0,    0, 0, UMIOMFB_OTHER, UMIOMFB_DISPLAY_SIZE },
	{ 18, "IsMainDisplay",             0, 1,    0,    0, 0, UMIOMFB_OTHER, UMIOMFB_IS_MAIN },
	{ 28, "GetDotPitch",               0, 1,    0,    0, 0, UMIOMFB_OTHER, UMIOMFB_DOT_PITCH },
	{ 29, "GetDisplayArea",            0, 0,    0,    0, U, UMIOMFB_READ,  UMIOMFB_DISPLAY_AREA }, /* 8 bytes by OTHER */
	/* notices and reports */
	{ 72, "Enable/DisableNotifications", U, 0,  0,    0, 0, UMIOMFB_READ,  UMIOMFB_NOTIFY },       /* 4 in: callout, refcon, type, 0 (kern_EnableNotifications, 27) */
	{ 73, "ChangeFrameInfo",           2, 0,    0,    0, 0, UMIOMFB_READ,  UMIOMFB_REPORTS_WANT },
	{ 74, "SupportedFrameInfo",        1, U,    0,    0, U, UMIOMFB_READ,  UMIOMFB_REPORTS_LIST },
	/* power and output */
	{ 12, "RequestPowerChange",        1, 0,    0,    0, 0, UMIOMFB_READ,  UMIOMFB_POWER_SET },
	{ 25, "GetDigitalOutState",        0, U,    0,    0, 0, UMIOMFB_READ,  UMIOMFB_POWER_STATE },  /* power state by OTHER */
	{ 23, "SetDigitalOutMode",         2, 0,    0,    0, 0, UMIOMFB_READ,  UMIOMFB_OUT_MODE_SET },
	{ 79, "GetBlock",                  U, 0,    0,    0, U, UMIOMFB_READ,  UMIOMFB_GET_BLOCK },    /* type, offset (+ more for other types?) */
};

#undef U

void
umiomfb_block_out_mode(uint8_t out[UMIOMFB_BLOCK_OUT_MODE_SIZE])
{
	const uint32_t id = UMIOMFB_MODE_ID;
	for (uint32_t i = 0; i < UMIOMFB_BLOCK_OUT_MODE_SIZE; i++) {
		out[i] = 0;
	}
	for (uint32_t i = 0; i < 4; i++) {   /* little-endian on both architectures */
		out[4 + i] = (uint8_t)(id >> (8 * i));
		out[8 + i] = (uint8_t)(id >> (8 * i));
	}
}

size_t
umiomfb_count(void)
{
	return sizeof(umiomfb_table) / sizeof(umiomfb_table[0]);
}

const struct umiomfb_call *
umiomfb_at(size_t i)
{
	return i < umiomfb_count() ? &umiomfb_table[i] : NULL;
}

const struct umiomfb_call *
umiomfb_find(uint32_t sel)
{
	for (size_t i = 0; i < umiomfb_count(); i++) {
		if (umiomfb_table[i].sel == sel) {
			return &umiomfb_table[i];
		}
	}
	return NULL;
}

static int
field_ok(uint32_t want, uint32_t got)
{
	return want == UMIOMFB_UNREAD || want == got;
}

enum umiomfb_verdict
umiomfb_check(uint32_t sel, uint32_t scalars_in, uint32_t scalars_out, uint32_t struct_in,
    uint32_t struct_out, const struct umiomfb_call **row)
{
	const struct umiomfb_call *c = umiomfb_find(sel);

	*row = c;
	if (c == NULL) {
		return UMIOMFB_NO_SUCH;
	}
	if (!field_ok(c->scalars_in, scalars_in) || !field_ok(c->scalars_out, scalars_out) ||
	    !field_ok(c->struct_out, struct_out)) {
		return UMIOMFB_BAD_SHAPE;
	}
	if (!field_ok(c->struct_in, struct_in) &&
	    !(c->struct_in_26 != 0 && struct_in == c->struct_in_26)) {
		return UMIOMFB_BAD_SHAPE;
	}
	return UMIOMFB_OK;
}

int
umiomfb_first(struct umiomfb_seen *seen, uint32_t sel)
{
	uint32_t i = sel < UMIOMFB_MAX_SEL ? sel : UMIOMFB_MAX_SEL - 1;
	uint64_t bit = 1ull << (i % 64);
	uint64_t *w = &seen->bits[i / 64];
	uint64_t old = __atomic_fetch_or(w, bit, __ATOMIC_RELAXED);

	return (old & bit) == 0;
}

uint32_t
umiomfb_fnv1a(const void *p, size_t n)
{
	const uint8_t *b = (const uint8_t *)p;
	uint32_t h = 2166136261u;

	for (size_t i = 0; i < n; i++) {
		h ^= b[i];
		h *= 16777619u;
	}
	return h;
}
