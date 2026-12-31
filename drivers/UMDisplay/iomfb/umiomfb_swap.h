/*
 * UMIOMFB swap record (selector 5's struct input): the fields a present needs, read from the record by
 * its size. The layout is another project's published reading, not our
 * measurement, and is checked on the first boot: a record of 0x830 bytes or more (27's 2096) has
 * the swap id at 0xd8; a smaller one (26's 1416) has every field 0x40 earlier. Event values and
 * ports are not read (macOS' WindowServer sends none, by the same reading).
 * Layer 0 is the desktop; on macOS layer 1 is the hardware cursor.
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#ifndef UMIOMFB_SWAP_H
#define UMIOMFB_SWAP_H

#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

#define UMIOMFB_SWAP_LAYERS   4u
#define UMIOMFB_SWAP_NEW_MIN  0x830u   /* records this size or larger: the newer layout */
#define UMIOMFB_SWAP_ID_NEW   0xd8u
#define UMIOMFB_SWAP_ID_OLD   0x98u
/* from the swap id: surface ids +0x04, source rects +0x14, panel rects +0x74, layer mask +0xb4 */
#define UMIOMFB_SWAP_SPAN     0xb8u
#define UMIOMFB_LAYER_DESKTOP 0u
#define UMIOMFB_LAYER_CURSOR  1u

struct umiomfb_rect {
	uint32_t x, y, w, h;           /* w == 0: the whole surface or panel */
};

struct umiomfb_swap {
	uint32_t newer;                /* 1: the >= 0x830 layout */
	uint32_t swap_id;
	uint32_t surface[UMIOMFB_SWAP_LAYERS];   /* IOSurface ids, 0 = none */
	struct umiomfb_rect src[UMIOMFB_SWAP_LAYERS];
	struct umiomfb_rect dst[UMIOMFB_SWAP_LAYERS];
	uint32_t mask;                 /* layers this swap changes */
};

/* Reads the fields from a record of `len` bytes. 0 on success, -1 if the record is too short. */
int umiomfb_swap_parse(const void *rec, size_t len, struct umiomfb_swap *out);

/* 1 if the swap changes layer `layer` (its mask bit is set). */
int umiomfb_swap_changes(const struct umiomfb_swap *s, uint32_t layer);

#ifdef __cplusplus
}
#endif

#endif /* UMIOMFB_SWAP_H */
