/*
 * UMIOMFB's display mode: the one mode the service reports, both preferred and current, taken from the
 * host display (UMFramebuffer's current mode, struct umfb_mode in ../umfb_scanout.h), and the numbers
 * the registry properties and the size calls are made of. Plain C without floating point (kernel
 * code): a float the client reads is built as IEEE-754 single bits from integers.
 *
 * The property and call shapes these feed are another project's published
 * reading, not our measurement: each is logged on first use and checked on
 * the first boot.
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#ifndef UMIOMFB_MODE_H
#define UMIOMFB_MODE_H

#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

struct umiomfb_mode {
	uint32_t width, height;        /* pixels */
	uint32_t refresh_mhz;          /* 60000 = 60 Hz */
	uint32_t width_mm, height_mm;  /* physical size; 0 = the host does not know it */
};

/* 1 if the mode can be reported at all (size and rate known). */
int umiomfb_mode_ok(const struct umiomfb_mode *m);
/* 1 if the physical size is known (both mm values non-zero). */
int umiomfb_mode_has_size(const struct umiomfb_mode *m);

/* IEEE-754 single-precision bits of num/den, rounded to nearest even. Both below 2^38 (display
 * numbers are far smaller); 0 for num 0, den 0 or a value out of that range. */
uint32_t umiomfb_f32_ratio(uint64_t num, uint64_t den);

/* The refresh interval: seconds in 32.32 fixed point, and nanoseconds (the kernel turns these into
 * Mach ticks). */
uint64_t umiomfb_interval_q32(uint32_t refresh_mhz);
uint64_t umiomfb_interval_ns(uint32_t refresh_mhz);
/* The refresh rate in Hz as 16.16. */
uint32_t umiomfb_rate_q16(uint32_t refresh_mhz);

/* Whole centimetres, rounded, at least 1 for a known size; 0 for an unknown one. */
uint32_t umiomfb_cm(uint32_t mm);
/* Pixels per inch across the width, rounded; 0 if the size is unknown. */
uint32_t umiomfb_ppi(const struct umiomfb_mode *m);
/* The display area as two floats in inches, height first, then width (selector 29's 8 bytes).
 * Returns 0 and fills out[2], or -1 if the size is unknown. */
int umiomfb_area(const struct umiomfb_mode *m, uint32_t out[2]);

#ifdef __cplusplus
}
#endif

#endif /* UMIOMFB_MODE_H */
