/* Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * oldval: runs gen.py's functions and compares with the right answers. */
#pragma clang diagnostic ignored "-Wunused-function"
#include "rt.h"
extern const char fn_first[];
extern const uint32_t fn_count, fn_table[][2];
static uint64_t area[80];
static const char *const names[] = { "and w", "and w wide", "add x after w load", "eor x after w load" };

__attribute__((noreturn, used)) void cmain(uint64_t *sp)
{
	(void)sp;
	uint32_t bad = 0, by_op[4] = { 0 };
	for (uint32_t i = 0; i < fn_count; i++) {
		const uint32_t d = fn_table[i][1], op = d & 15, k = d >> 14 & 15;
		for (int j = 0; j < 80; j++)
			area[j] = 0x1122334455667788ull * (uint64_t)(j + 3) + i;
		const uint64_t in = op >= 2 ? (uint32_t)area[0] : area[0];
		const uint64_t want = op == 0 ? in & 0xff : op == 1 ? in & 0x7ffffff0 : op == 2 ? in + 1 : in ^ 0xff00;
		((void (*)(uint64_t *))(uintptr_t)(fn_first + fn_table[i][0]))(area);
		int wrong = (area[64] != in) | (area[65] != want) << 1;
		for (uint32_t j = 0; j < k; j++)
			wrong |= (area[33 + j] != area[1 + j]) << 2;
		if (!wrong)
			continue;
		by_op[op]++;
		if (bad++ < 12) {
			rt_puts(names[op]);
			rt_puts(": changed x"); rt_putu(d >> 4 & 31);
			rt_puts(", copy x"); rt_putu(d >> 9 & 31);
			rt_puts(", loads "); rt_putu(k);
			rt_puts(d >> 19 & 1 ? ", changed one copied from the other" : ", other one copied from it");
			rt_puts(d >> 18 & 1 ? ", known before the block" : ", loaded in the block");
			rt_puts(wrong & 1 ? "; OLD VALUE LOST: got " : "; other: got "); rt_puthex(wrong & 1 ? area[64] : area[65]);
			rt_puts(" want "); rt_puthex(wrong & 1 ? in : want);
			rt_puts("\n");
		}
	}
	for (int op = 0; op < 4; op++) {
		rt_puts(names[op]); rt_puts(": wrong "); rt_putu(by_op[op]); rt_puts("\n");
	}
	rt_puts("functions "); rt_putu(fn_count); rt_puts(", wrong "); rt_putu(bad);
	rt_puts(bad ? "\nOLDVAL FAIL\n" : "\nOLDVAL PASS\n");
	rt_exit(bad != 0);
}

RT_START;
