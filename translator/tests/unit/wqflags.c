/* Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * wqflags.h with made-up priorities: the flags the kernel would have given. */
#include "../src/wqflags.h"
#include <stdio.h>
int main(void)
{
	static const struct { unsigned long pp; uint32_t want; const char *what; } t[] = {
		{ 0x040008ff, 0x00840000, "outside the classes" },
		{ 0x840008ff, 0x00840000, "outside the classes, overcommit bit" },
		{ 0x02000000, 0x00140000, "event manager" },
		{ 0x000001ff, 0x00044001, "lowest class" },
		{ 0x000008ff, 0x00044004, "class 4" },
		{ 0x000020ff, 0x00044006, "highest class" },
		{ 0x800008ff, 0x00054004, "class 4, overcommit" },
		{ 0x080008ff, 0x01044004, "class 4, cooperative" },
		{ 0x00000000, 0x00840000, "no class at all" },
	};
	int bad = 0;
	for (unsigned i = 0; i < sizeof t / sizeof *t; i++) {
		const uint32_t f = up_flags(t[i].pp);
		bad += f != t[i].want;
		printf("%s %s: %#lx -> %#x\n", f == t[i].want ? "ok" : "BAD", t[i].what, t[i].pp, f);
	}
	printf("WQFLAGS %s\n", bad ? "FAIL" : "PASS");
	return bad != 0;
}
