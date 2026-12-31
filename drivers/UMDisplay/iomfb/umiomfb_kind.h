/*
 * UMIOMFB surface kinds: each new (pixel format, plane count) a swap brings is logged once, with
 * whether the scanout shows it or refuses it, and why. One kind is converted: half-float 'RGhA'
 * (umiomfb_half.h) into a kext buffer of 8-bit BGRX. Any other kind the scanout cannot show is
 * refused by name, never shown with wrong colours.
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#ifndef UMIOMFB_KIND_H
#define UMIOMFB_KIND_H

#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

#define UMIOMFB_KINDS 16u

struct umiomfb_kinds {
	uint32_t n;
	int full;                                  /* a kind past the table was seen */
	struct { uint32_t format, planes; } kind[UMIOMFB_KINDS];
};

/* 1 the first time (format, planes) is seen, after which it is in the table; 0 after. When the table
 * is full, 1 once more for the first kind that does not fit (the caller says "no more are
 * logged"), then 0. The caller serializes. */
int umiomfb_kind_first(struct umiomfb_kinds *k, uint32_t format, uint32_t planes);

/* The four-character code as text: four printable bytes, or its hex digits if any is not. `out`
 * holds at least 11 bytes. */
void umiomfb_fourcc_str(uint32_t format, char out[11]);

/* Why the scanout refuses a kind, or NULL if it shows it: one plane (or none) of 8-bit BGRA/RGBA, or
 * of half-float RGhA (converted). */
const char *umiomfb_kind_refusal(uint32_t format, uint32_t planes);

#ifdef __cplusplus
}
#endif

#endif /* UMIOMFB_KIND_H */
