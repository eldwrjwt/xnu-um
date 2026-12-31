/*
 * xnu-um x86_64: P-PERF5 (b) strict run key input (shared with the host's um-slidegen, host/tools/slidegen/slidegen.h).
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 *
 * The key of a slid run is SHA-256 over these 63 bytes:
 *   "xnu-um slide v2" (15 ASCII bytes, no NUL) || uuid[16] (dyld_cache_header.uuid, bytes 0x58..0x67 of the cache
 *   file that backs the mapping: the subcache's own header) || le64 mapping file offset || le64 mapping size ||
 *   le64 slide (zero-extended) || le64 page size (4096).
 * Golden value (host/tests/test_slidegen.c, scratch/runtime/tools/sgkey.py): uuid 00 01 .. 0f, offset 0x26bf4000,
 * size 0x3520000, slide 0x1234000 -> 6744c6018869863d6b0feb2fa46916a2f3bee6d71e4fd4eebfddb840caa22fed.
 * Pure logic (no kernel headers): unit-tested by machine/um/tests/test_slide_key.c.
 */
#ifndef UM_SLIDE_KEY_H
#define UM_SLIDE_KEY_H
#include <stdint.h>

#define UM_SLIDE_KEY_TAG     "xnu-um slide v2"
#define UM_SLIDE_KEY_TAG_LEN 15u
#define UM_SLIDE_KEY_IN_LEN  (UM_SLIDE_KEY_TAG_LEN + 16u + 4u * 8u)   /* 63 */
#define UM_SLIDE_UUID_OFF    0x58u                                    /* offsetof(struct dyld_cache_header, uuid) */
#define UM_SLIDE_KEY_PAGE    4096u

/* why a lookup had no key (machdep.um.slide_nokey, um_slide.c / um_slide_uuid.c) */
#define UM_SLIDE_NOKEY_OP    0u     /* no slide_share host op */
#define UM_SLIDE_NOKEY_VNODE 1u     /* bottom pager neither a vnode pager nor a live DAX pager */
#define UM_SLIDE_NOKEY_GET   2u     /* iocount not taken (getwithref_noblock / getwithvid) */
#define UM_SLIDE_NOKEY_READ  3u     /* header read failed or short */
#define UM_SLIDE_NOKEY_ZERO  4u     /* all-zero uuid */
#define UM_SLIDE_NOKEY_N     5u

static inline void
um_slide_key_le64(uint8_t *p, uint64_t v)
{
	for (unsigned i = 0; i < 8; i++) {
		p[i] = (uint8_t)(v >> (8 * i));
	}
}

/* the 63 hashed bytes of a run */
static inline void
um_slide_key_input(uint8_t b[UM_SLIDE_KEY_IN_LEN], const uint8_t uuid[16], uint64_t file_off, uint64_t size,
    uint32_t slide)
{
	const char *t = UM_SLIDE_KEY_TAG;
	unsigned i;

	for (i = 0; i < UM_SLIDE_KEY_TAG_LEN; i++) {
		b[i] = (uint8_t)t[i];
	}
	for (i = 0; i < 16; i++) {
		b[UM_SLIDE_KEY_TAG_LEN + i] = uuid[i];
	}
	um_slide_key_le64(b + UM_SLIDE_KEY_TAG_LEN + 16, file_off);
	um_slide_key_le64(b + UM_SLIDE_KEY_TAG_LEN + 24, size);
	um_slide_key_le64(b + UM_SLIDE_KEY_TAG_LEN + 32, (uint64_t)slide);
	um_slide_key_le64(b + UM_SLIDE_KEY_TAG_LEN + 40, UM_SLIDE_KEY_PAGE);
}

/* an all-zero uuid is no identity: the caller treats it as unreadable (no key) */
static inline int
um_slide_uuid_valid(const uint8_t uuid[16])
{
	uint8_t o = 0;

	for (unsigned i = 0; i < 16; i++) {
		o |= uuid[i];
	}
	return o != 0;
}
#endif /* UM_SLIDE_KEY_H */
