/*
 * UMIOMFB display mode numbers (umiomfb_mode.h).
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * UM-COMPONENT: kext
 */
#include "umiomfb_mode.h"

int
umiomfb_mode_ok(const struct umiomfb_mode *m)
{
	return m->width != 0 && m->height != 0 && m->refresh_mhz != 0;
}

int
umiomfb_mode_has_size(const struct umiomfb_mode *m)
{
	return m->width_mm != 0 && m->height_mm != 0;
}

uint32_t
umiomfb_f32_ratio(uint64_t num, uint64_t den)
{
	if (num == 0 || den == 0) {
		return 0;
	}
	/* Scale so that q = num/den has its top bit at 2^25 or 2^24: then 24 bits of mantissa plus a
	 * guard bit, and the remainder as the sticky bit. */
	int e = 0;
	if (num >= (1ull << 38) || den >= (1ull << 38)) {   /* keeps den << 25 in range */
		return 0;
	}
	while (num < (den << 24)) {
		num <<= 1;
		e--;
	}
	while (num >= (den << 25)) {
		den <<= 1;
		e++;
	}
	uint64_t q = num / den;             /* 2^24 <= q < 2^25 */
	const int sticky = (num % den) != 0;
	const uint64_t guard = q & 1;
	q >>= 1;                            /* 2^23 <= q < 2^24 */
	e += 1;
	if (guard && (sticky || (q & 1))) {
		q++;
		if (q == (1ull << 24)) {
			q >>= 1;
			e++;
		}
	}
	/* value = q * 2^e with 2^23 <= q < 2^24, so value = 1.m * 2^(e + 23) */
	const int32_t biased = e + 23 + 127;
	if (biased <= 0) {
		return 0;                       /* no subnormals: far below anything a display reports */
	}
	if (biased >= 255) {
		return 0x7f800000u;
	}
	return ((uint32_t)biased << 23) | (uint32_t)(q & 0x7fffffu);
}

uint64_t
umiomfb_interval_q32(uint32_t refresh_mhz)
{
	return refresh_mhz ? (1000ull << 32) / refresh_mhz : 0;
}

uint64_t
umiomfb_interval_ns(uint32_t refresh_mhz)
{
	return refresh_mhz ? 1000000000000ull / refresh_mhz : 0;
}

uint32_t
umiomfb_rate_q16(uint32_t refresh_mhz)
{
	return (uint32_t)(((uint64_t)refresh_mhz << 16) / 1000u);
}

uint32_t
umiomfb_cm(uint32_t mm)
{
	if (mm == 0) {
		return 0;
	}
	const uint32_t cm = (mm + 5) / 10;
	return cm ? cm : 1;
}

uint32_t
umiomfb_ppi(const struct umiomfb_mode *m)
{
	if (m->width_mm == 0) {
		return 0;
	}
	/* width / (mm / 25.4) = width * 254 / (mm * 10), rounded */
	const uint64_t num = (uint64_t)m->width * 254u;
	const uint64_t den = (uint64_t)m->width_mm * 10u;
	return (uint32_t)((num + den / 2) / den);
}

int
umiomfb_area(const struct umiomfb_mode *m, uint32_t out[2])
{
	if (!umiomfb_mode_has_size(m)) {
		return -1;
	}
	out[0] = umiomfb_f32_ratio((uint64_t)m->height_mm * 10u, 254u);   /* inches = mm / 25.4 */
	out[1] = umiomfb_f32_ratio((uint64_t)m->width_mm * 10u, 254u);
	return 0;
}
