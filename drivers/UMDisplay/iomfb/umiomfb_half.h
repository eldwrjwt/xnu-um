/*
 * UMIOMFB half-float surfaces: 'RGhA' (four 16-bit IEEE half floats a pixel, R G B A in memory order,
 * little-endian) converted to 8-bit BGRX for the scanout, with integers only (no floating point, no
 * SSE/AVX in the kernel): a 65536-entry table from a half's bits to its 8-bit value. Values below 0,
 * NaN and -0 give 0; 1.0 and above (and +inf) give 255; between, round(v * 255). No tone mapping and
 * no colour space change: the values are taken as they are. Alpha is not read (X = 255).
 *
 * Plain C, no kernel header: the host test (tests/gpu/umiomfb_half_test.c) runs the same code.
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#ifndef UMIOMFB_HALF_H
#define UMIOMFB_HALF_H

#include <stdint.h>
#include <stddef.h>

#include "umiomfb_scanout.h"

#ifdef __cplusplus
extern "C" {
#endif

#define UMIOMFB_PF_RGHA UMIOMFB_FOURCC('R', 'G', 'h', 'A')
#define UMIOMFB_HALF_TABLE 65536u

/* Fills t[65536]: t[h] = the 8-bit value of half h. */
void umiomfb_half_table(uint8_t *t);

/* Checks an 'RGhA' surface and the two buffers before any read or write:
 * - the format is 'RGhA'; width and height are 1..16384; rows hold width * 8 bytes or more;
 * - the plane [base_offset, base_offset + height * bytes_per_row) lies in the allocation and the
 *   allocation in `src_len`, the bytes the caller can read;
 * - the output, width * 4 bytes a row times height, fits `dst_len`, the bytes the caller may write.
 * UMIOMFB_SO_OK, UMIOMFB_SO_FORMAT or UMIOMFB_SO_GEOMETRY. */
enum umiomfb_scanout_err umiomfb_half_check(const struct umiomfb_surface *s, uint64_t src_len, uint64_t dst_len);

/* Converts the plane of `s` (checked by umiomfb_half_check, `src` the allocation's first byte) into
 * `dst`, packed BGRX rows of width * 4 bytes. */
void umiomfb_half_rows(const struct umiomfb_surface *s, const uint8_t *src, uint8_t *dst, const uint8_t *t);

/* Counts over the plane of `s` (checked as for umiomfb_half_rows), for a log line; no pixel value
 * leaves it:
 * - nonzero: pixels with any of their 64 bits set;
 * - lit: pixels that convert to something other than black (t of R, G or B non-zero);
 * - alpha0: pixels whose alpha half is +0 or -0. */
struct umiomfb_half_counts {
	uint64_t nonzero, lit, alpha0;
};
void umiomfb_half_count(const struct umiomfb_surface *s, const uint8_t *src, const uint8_t *t,
    struct umiomfb_half_counts *c);

#ifdef __cplusplus
}
#endif

#endif /* UMIOMFB_HALF_H */
