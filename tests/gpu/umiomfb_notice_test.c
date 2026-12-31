/*
 * Host test of umiomfb_notice.c: selector 72's request and the vsync notice's halves.
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#include <stdio.h>
#include "umiomfb_notice.h"

static int fails;

#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c); fails++; } } while (0)

int
main(void)
{
	struct umiomfb_notice_req r;
	/* on: the library's callout, its refcon, the type, 0 (kern_EnableNotifications) */
	const uint64_t on[4] = { 0x1000, 0x2000, UMIOMFB_NT_VSYNC, 0 };
	CHECK(umiomfb_notice_parse(on, 4, &r) == 0);
	CHECK(r.on == 1 && r.type == UMIOMFB_NT_VSYNC && r.callout == 0x1000 && r.refcon == 0x2000);
	/* off: 0, 0, the type, 0 (kern_DisableNotifications) */
	const uint64_t off[4] = { 0, 0, UMIOMFB_NT_HOTPLUG, 0 };
	CHECK(umiomfb_notice_parse(off, 4, &r) == 0);
	CHECK(r.on == 0 && r.type == UMIOMFB_NT_HOTPLUG);
	/* the fourth scalar is not read; three are enough */
	CHECK(umiomfb_notice_parse(on, 3, &r) == 0);
	/* too few, a type past the table, no array */
	CHECK(umiomfb_notice_parse(on, 2, &r) == -1);
	const uint64_t bad[4] = { 0x1000, 0, UMIOMFB_NT_COUNT, 0 };
	CHECK(umiomfb_notice_parse(bad, 4, &r) == -1);
	const uint64_t big[4] = { 0x1000, 0, 1ull << 32, 0 };
	CHECK(umiomfb_notice_parse(big, 4, &r) == -1);
	CHECK(umiomfb_notice_parse(0, 4, &r) == -1);
	CHECK(umiomfb_notice_parse(on, 4, 0) == -1);

	/* halves: low first, as IOMobileFramebufferVsyncNotifyFunc joins args[2i] | args[2i+1] << 32 */
	const uint64_t v[3] = { 7, 0x123456789abcdef0ull, 0xffffffffull };
	uint64_t a[6];
	CHECK(umiomfb_notice_halves(v, 3, a) == 6);
	CHECK(a[0] == 7 && a[1] == 0);
	CHECK(a[2] == 0x9abcdef0ull && a[3] == 0x12345678ull);
	CHECK(a[4] == 0xffffffffull && a[5] == 0);
	for (int i = 0; i < 3; i++) {
		CHECK((a[2 * i] | a[2 * i + 1] << 32) == v[i]);
	}

	/* only vsync is sent; the other known types keep their port and are switched on without a notice */
	CHECK(umiomfb_notice_served(UMIOMFB_NT_VSYNC) == 1);
	CHECK(umiomfb_notice_served(UMIOMFB_NT_HOTPLUG) == 0);
	CHECK(umiomfb_notice_served(UMIOMFB_NT_POWER) == 0);
	CHECK(umiomfb_notice_served(UMIOMFB_NT_NEEDSWAP) == 0);
	CHECK(umiomfb_notice_served(UMIOMFB_NT_RELBUF) == 0);

	/* on: vsync sent; 0, 1, 6, 9 silent; the rest refused */
	const uint32_t okOn[] = { 0, 1, 5, 6, 9 };
	const uint32_t noOn[] = { 2, 3, 4, 7, 8, 10, 11, 12, 99 };
	for (unsigned i = 0; i < sizeof(okOn) / sizeof(okOn[0]); i++) {
		CHECK(umiomfb_notice_on_ok(okOn[i]) == 1);
	}
	for (unsigned i = 0; i < sizeof(noOn) / sizeof(noOn[0]); i++) {
		CHECK(umiomfb_notice_on_ok(noOn[i]) == 0);
	}

	printf("%s umiomfb_notice_test (%d failures)\n", fails ? "FAIL" : "PASS", fails);
	return fails != 0;
}
