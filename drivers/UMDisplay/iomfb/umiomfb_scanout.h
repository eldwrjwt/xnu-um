/*
 * UMIOMFB: from a swapped IOSurface to the UMFramebuffer scanout hook (umfb_scanout.h), with no copy.
 * The display backend reads the surface's own guest pages. An external GPU device may write a
 * rendered surface back to those pages once its command buffer completes, where it offers that;
 * otherwise the pages are
 * current only after a CPU lock, which the present op takes read-only first.
 *
 * Plain C, no kernel header: the host test (tests/gpu/umiomfb_scanout_test.c) runs the same code.
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#ifndef UMIOMFB_SCANOUT_H
#define UMIOMFB_SCANOUT_H

#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* The surface facts the present op reads through IOSurface's kernel interface. */
struct umiomfb_surface {
	uint32_t width, height;     /* pixels */
	uint32_t bytes_per_row;
	uint32_t pixel_format;      /* IOSurface's four-character code */
	uint64_t base_offset;       /* of plane 0 in the allocation */
	uint64_t alloc_size;        /* the allocation's bytes */
};

/* Four-character codes the scanout takes. Others are refused (no conversion is done). */
#define UMIOMFB_FOURCC(a, b, c, d) \
	(((uint32_t)(a) << 24) | ((uint32_t)(b) << 16) | ((uint32_t)(c) << 8) | (uint32_t)(d))
#define UMIOMFB_PF_BGRA UMIOMFB_FOURCC('B', 'G', 'R', 'A')
#define UMIOMFB_PF_RGBA UMIOMFB_FOURCC('R', 'G', 'B', 'A')

enum umiomfb_scanout_err {
	UMIOMFB_SO_OK = 0,
	UMIOMFB_SO_FORMAT,      /* a pixel format the scanout does not take */
	UMIOMFB_SO_GEOMETRY,    /* zero size, rows shorter than width * 4, or rows past the allocation */
	UMIOMFB_SO_SEGMENTS,    /* the page runs do not cover the plane, or do not fit `max` */
};

/* The umdisp format (include/um/dev_display.h) for a pixel format, or 0. */
uint32_t umiomfb_scanout_format(uint32_t pixel_format);

/* Checks the surface's geometry for one plane of 4-byte pixels. */
enum umiomfb_scanout_err umiomfb_scanout_check(const struct umiomfb_surface *s);

/* One physical run of the allocation, in allocation byte order (as IOMemoryDescriptor's
 * getPhysicalSegment walks it). */
struct umiomfb_run { uint64_t pa, len; };

/* The plane's bytes [base_offset, base_offset + height * bytes_per_row) as page runs for the
 * scanout: merged where physically adjacent, trimmed to the plane, at most `max` written to `out`.
 * *n gets their count. The allocation's runs come in `runs`, `nruns` of them. */
enum umiomfb_scanout_err umiomfb_scanout_runs(const struct umiomfb_surface *s,
    const struct umiomfb_run *runs, size_t nruns, struct umiomfb_run *out, size_t max, size_t *n);

#ifdef __cplusplus
}
#endif

#endif /* UMIOMFB_SCANOUT_H */
