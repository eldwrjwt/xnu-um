/*
 * xnu-um host: P-PERF5 (b) strict variant, the slid shared-region runs computed on the host (um-slidegen).
 *
 * The dyld shared cache files are untrusted input: every header, table and slide-info offset and count is checked
 * against the file size and against each other before it is used, and a run that fails any check (or whose chain
 * walk fails as XNU's would) is refused as a whole. Only slide info v2 with 4 KiB pages and 64-bit pointers (the
 * x86_64 caches) is accepted; anything else is refused.
 *
 * Key of a run (shared with the guest kernel, which computes the same bytes; PROPOSALS P-PERF5 b strict):
 *   SHA-256 over 63 bytes: "xnu-um slide v2" (15 ASCII bytes, no NUL) || uuid[16] (dyld_cache_header.uuid, bytes
 *   0x58..0x67 of the file holding the mapping) || le64 file_off || le64 size || le64 slide || le64 page_size (4096)
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#ifndef UM_SLIDEGEN_H
#define UM_SLIDEGEN_H
#include <stddef.h>
#include <stdint.h>

#define SG_PAGE 4096u
#define SG_MAX_MAPPINGS 16u
#define SG_MAX_RUN (4ull << 30)          /* the guest's slide window limit */
#define SG_MAX_SLIDE_INFO (64u << 20)

struct sg_run {
	uint32_t index;                      /* mapping index in the file's mapping-with-slide table */
	uint64_t addr, size, file_off;       /* unslid address, size, file offset of the mapping */
	uint64_t si_off, si_size;            /* its slide info in the file */
};

struct sg_cache {
	uint8_t uuid[16];
	uint64_t file_size;
	uint64_t max_slide;                  /* header maxSlide (nonzero in the main cache only) */
	uint32_t nruns;
	struct sg_run runs[SG_MAX_MAPPINGS];
};

/* Parse the header of the cache file open on fd (pread only). 0, or -1 with a reason in err. */
int sg_parse(int fd, struct sg_cache *c, char *err, size_t errn);

/* The shared-region slide the guest kernel picks with boot-arg um_slide_fixed=seed (vm-shared-region-fixed-slide
   patch, x86_64 SLIDE_AMOUNT_MASK = ~0xfff); max_slide is dyld's sf_slide (the main header's maxSlide). */
uint32_t sg_slide_amount(uint32_t seed, uint32_t max_slide);

/* The run key (above). */
void sg_key(const uint8_t uuid[16], uint64_t file_off, uint64_t size, uint64_t slide, uint8_t key[32]);

/* Slide one page in place as XNU's vm_shared_region_slide_page_v2 does. si / si_size: the run's slide info as read
   from the file (already checked by sg_check_slide_info). 0, or -1 on any failure XNU reports. */
int sg_slide_page_v2(uint8_t *page, uint32_t page_index, uint32_t slide, const uint8_t *si, uint64_t si_size);

/* Check a run's slide info header against the run (v2, page size, counts and offsets inside si_size, 64-bit). */
int sg_check_slide_info(const struct sg_run *r, const uint8_t *si, uint64_t si_size, char *err, size_t errn);

/* Read the run from fd and slide all of it into out (r->size bytes). 0, or -1 with a reason. */
int sg_slide_run(int fd, const struct sg_cache *c, const struct sg_run *r, uint32_t slide, uint8_t *out, char *err,
		 size_t errn);
#endif
