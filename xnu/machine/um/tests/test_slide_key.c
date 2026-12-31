/*
 * Host unit test: P-PERF5 (b) strict run key input (x86_64/um_slide_key.h) against the golden value pinned in
 * host/tests/test_slidegen.c (scratch/runtime/tools/sgkey.py). SHA-256 from host/slidegen/sha256.c.
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#include <stdio.h>
#include <string.h>
#include "../x86_64/um_slide_key.h"
#include "../../../../host/slidegen/sha256.h"

static int fails;
#define CHECK(c, m) do { if (!(c)) { printf("FAIL: %s\n", m); fails++; } } while (0)

static void
hex(const uint8_t *k, char out[65])
{
	for (int i = 0; i < 32; i++) {
		snprintf(out + 2 * i, 3, "%02x", k[i]);
	}
}

int
main(void)
{
	uint8_t u[16], b[UM_SLIDE_KEY_IN_LEN], k[32], z[16] = { 0 };
	char kh[65];

	CHECK(UM_SLIDE_KEY_IN_LEN == 63, "63 hashed bytes");
	for (int i = 0; i < 16; i++) {
		u[i] = (uint8_t)i;
	}
	memset(b, 0xa5, sizeof(b));
	um_slide_key_input(b, u, 0x26bf4000, 0x3520000, 0x1234000);
	CHECK(!memcmp(b, "xnu-um slide v2", 15), "tag, no NUL");
	CHECK(!memcmp(b + 15, u, 16), "uuid");
	CHECK(b[31] == 0x00 && b[32] == 0x40 && b[33] == 0xbf && b[34] == 0x26 && b[35] == 0 && b[38] == 0,
	    "le64 file offset");
	CHECK(b[39] == 0x00 && b[40] == 0x00 && b[41] == 0x52 && b[42] == 0x03 && b[46] == 0, "le64 size");
	CHECK(b[47] == 0x00 && b[48] == 0x40 && b[49] == 0x23 && b[50] == 0x01 && b[51] == 0 && b[54] == 0,
	    "le64 slide, zero-extended");
	CHECK(b[55] == 0x00 && b[56] == 0x10 && b[57] == 0 && b[62] == 0, "le64 page size 4096");
	sg_sha256(b, sizeof(b), k);
	hex(k, kh);
	CHECK(!strcmp(kh, "6744c6018869863d6b0feb2fa46916a2f3bee6d71e4fd4eebfddb840caa22fed"), "run key golden (sgkey.py)");
	/* the top bit of the slide is not sign-extended */
	um_slide_key_input(b, u, 0, 0x1000, 0x80000000u);
	CHECK(b[50] == 0x80 && b[51] == 0 && b[54] == 0, "slide 0x80000000 zero-extended");
	CHECK(um_slide_uuid_valid(u), "uuid valid");
	CHECK(!um_slide_uuid_valid(z), "zero uuid: no key");
	if (fails) {
		printf("test_slide_key: %d failed\n", fails);
		return 1;
	}
	printf("test_slide_key: all passed\n");
	return 0;
}
