/*
 * UMIOMFB: the IOMobileFramebuffer user client's call table, in plain C with no kernel header,
 * so the host's unit test (tests/gpu/umiomfb_calls_test.c) checks the same code the kext runs.
 *
 * The shapes come from macOS 27's own arm64e IOMobileFramebuffer library, cross-checked with 26's
 * (docs/iomfb.md): selector, scalar count in, scalar count out, struct
 * size in, struct size out. A count or size the decode did not resolve is UMIOMFB_UNREAD, and a
 * call with such a field takes any value there and logs what it was given, once.
 * No Apple code is copied: only the call shapes are taken.
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#ifndef UMIOMFB_CALLS_H
#define UMIOMFB_CALLS_H

#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

#define UMIOMFB_UNREAD   0xffffffffu  /* count or size the decode did not resolve */
#define UMIOMFB_MAX_SEL  128u         /* selectors 0..127; 27's highest seen is 98 */

/* What the kext does with a call whose shape passed. */
enum umiomfb_answer {
	UMIOMFB_UNSUPPORTED  = 0,   /* kIOReturnUnsupported, first use logged */
	UMIOMFB_SWAP_BEGIN   = 1,   /* a new swap id from the client's counter */
	UMIOMFB_SWAP_END     = 2,   /* the record is read (umiomfb_swap.h); presenting is the present op's */
	UMIOMFB_DISPLAY_SIZE = 3,   /* the mode's width and height, pixels */
	UMIOMFB_IS_MAIN      = 4,   /* 1: the one display is the main one */
	UMIOMFB_POWER_STATE  = 5,   /* 1 while on */
	UMIOMFB_POWER_SET    = 6,   /* on: accepted; off: unsupported (the host window stays) */
	UMIOMFB_DOT_PITCH    = 7,   /* pixels per inch, from the host's physical size; unsupported if unknown */
	UMIOMFB_DISPLAY_AREA = 8,   /* two floats in inches, height first; unsupported if the size is unknown */
	UMIOMFB_NOTIFY       = 9,   /* selector 72: a notice type on or off (umiomfb_notice.h); only vsync is sent */
	UMIOMFB_REPORTS_WANT = 10,  /* the values a client wants: none offered, so mask 0 only */
	UMIOMFB_REPORTS_LIST = 11,  /* the values offered: index 0 answers count 0, a later index is bad */
	UMIOMFB_OUT_MODE_SET = 12,  /* the one timing and colour element (ids 1, 1): accepted; others unsupported */
	UMIOMFB_GET_BLOCK    = 13,  /* block 0x41 at offset 0 (the current out mode); any other block refused */
	UMIOMFB_SWAP_WAIT    = 14,  /* success once this client's swaps are on screen (SwapEnd shows before it returns) */
	UMIOMFB_COLOR_MATRIX = 15,  /* SwapSetColorMatrix: accepted, not applied (the surface is shown as it is) */
};

/* The ids of the one timing element and the one colour element the service publishes. */
#define UMIOMFB_MODE_ID 1u

/* GetBlock (79): block type 0x41 is GetDigitalOutMode's, 44 bytes, of which the reader takes the
 * 32-bit words at 4 and 8 (the two ids SetDigitalOutMode sets). The other words are unread and 0. */
#define UMIOMFB_BLOCK_OUT_MODE      0x41u
#define UMIOMFB_BLOCK_OUT_MODE_SIZE 44u
#define UMIOMFB_BLOCK_SEEN          32u   /* block types logged one by one; later ones share the last bit */

/* Fills GetDigitalOutMode's block (UMIOMFB_BLOCK_OUT_MODE_SIZE bytes). */
void umiomfb_block_out_mode(uint8_t out[UMIOMFB_BLOCK_OUT_MODE_SIZE]);

/* Where a shape comes from. */
enum umiomfb_mark {
	UMIOMFB_READ  = 0,   /* seen in 27's decode (and 26's where the row says so) */
	UMIOMFB_GUESS = 1,   /* inferred; logged on the first boot, never imitated */
	UMIOMFB_OTHER = 2,   /* another project's published reading; checked on the first boot */
};

struct umiomfb_call {
	uint32_t    sel;
	const char *name;
	uint32_t    scalars_in;    /* exact, or UMIOMFB_UNREAD */
	uint32_t    scalars_out;   /* exact, or UMIOMFB_UNREAD */
	uint32_t    struct_in;     /* exact on 27, 0 = none, or UMIOMFB_UNREAD */
	uint32_t    struct_in_26;  /* the same call's size on 26 where it differs, else 0 */
	uint32_t    struct_out;    /* exact, 0 = none, or UMIOMFB_UNREAD */
	uint8_t     mark;          /* enum umiomfb_mark, for the row as a whole */
	uint8_t     answer;        /* enum umiomfb_answer */
};

/* What a call's arguments were checked to be. */
enum umiomfb_verdict {
	UMIOMFB_OK        = 0,   /* the shape the table names (unread fields take anything) */
	UMIOMFB_NO_SUCH   = 1,   /* a selector the table does not have: kIOReturnUnsupported */
	UMIOMFB_BAD_SHAPE = 2,   /* a count or size against a read field: kIOReturnBadArgument */
};

const struct umiomfb_call *umiomfb_find(uint32_t sel);
size_t umiomfb_count(void);
const struct umiomfb_call *umiomfb_at(size_t i);

/* Checks a call against the table; *row is the row, or NULL for UMIOMFB_NO_SUCH. */
enum umiomfb_verdict umiomfb_check(uint32_t sel, uint32_t scalars_in, uint32_t scalars_out,
    uint32_t struct_in, uint32_t struct_out, const struct umiomfb_call **row);

/* Log-once state: one bit a selector (UMIOMFB_MAX_SEL bits; selectors past that share the last).
 * umiomfb_first returns 1 the first time it sees `sel` and sets its bit, else 0. The kext keeps one
 * set for the whole kext and updates it with atomic operations; the test calls it plainly. */
struct umiomfb_seen {
	uint64_t bits[UMIOMFB_MAX_SEL / 64];
};
int umiomfb_first(struct umiomfb_seen *seen, uint32_t sel);

/* FNV-1a 32 over a buffer: what is logged of a swap record in place of its contents. */
uint32_t umiomfb_fnv1a(const void *p, size_t n);

#ifdef __cplusplus
}
#endif

#endif /* UMIOMFB_CALLS_H */
