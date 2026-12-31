/*
 * Host unit test for arm64/um_text_rewrite.h (secondary target).
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#include <stdio.h>
#include <string.h>
#include "../arm64/um_text_rewrite.h"

static int failures;
#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); failures++; } } while (0)

int
main(void)
{
	/* every register number */
	for (uint32_t rt = 0; rt < 32; rt++) {
		CHECK(um_a64_rewrite_insn(0xd53bd060u | rt) == (0xd53bd040u | rt)); /* mrs tpidrro -> mrs tpidr */
		CHECK(um_a64_rewrite_insn(0xd53bd040u | rt) == (0xd2800000u | rt)); /* mrs tpidr -> movz #0 */
		CHECK(um_a64_rewrite_insn(0xd51bd040u | rt) == 0xd503201fu);        /* msr tpidr -> nop */
	}
	/* neighbours that must not change: msr tpidrro (would SIGILL anyway), mrs tpidr_el1, nzcv */
	uint32_t keep[] = { 0xd51bd060u, 0xd538d080u, 0xd53b4200u, 0xd503201fu, 0xaa0103e0u, 0xd53bd0a0u, 0 };
	for (size_t i = 0; i < sizeof(keep) / sizeof(keep[0]); i++) {
		CHECK(um_a64_rewrite_insn(keep[i]) == keep[i]);
	}
	/* page rewrite: decisions on original words only (no double rewrite) */
	uint32_t page[4096], out[4096];
	memset(page, 0, sizeof(page));
	page[0] = 0xd53bd063u;   /* mrs x3, tpidrro_el0 */
	page[1] = 0xd53bd041u;   /* mrs x1, tpidr_el0 */
	page[4095] = 0xd51bd040u;
	CHECK(um_a64_text_needs_rewrite(page, 4096) == 3);
	CHECK(um_a64_text_rewrite(out, page, 4096) == 3);
	CHECK(out[0] == 0xd53bd043u && out[1] == 0xd2800001u && out[4095] == 0xd503201fu && out[2] == 0);
	/* in place */
	CHECK(um_a64_text_rewrite(page, page, 4096) == 3);
	CHECK(memcmp(page, out, sizeof(out)) == 0);
	/* rewritten page is a fixed point except for the generated mrs tpidr (by design: shadow is
	   never fed back to the rewriter; this documents why decisions use the original page) */
	CHECK(um_a64_text_needs_rewrite(out, 4096) == 1);
	if (failures) {
		printf("test_text_rewrite: %d FAILURES\n", failures);
		return 1;
	}
	printf("test_text_rewrite: all passed\n");
	return 0;
}
