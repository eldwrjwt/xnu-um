/* Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * frt: runs gen.py's functions with every kind of operand (normal, zero, infinity, quiet and signalling NaN, denormal, large) in four FPCR
 * modes: the registers that have nothing to do with the instruction must keep their values, and its result must not depend on how many there are. */
#pragma clang diagnostic ignored "-Wunused-function"
#include "rt.h"
extern const char fn_first[], fn_name[][48];
extern const uint32_t fn_ops, fn_ks, fn_k[], fn_table[];
static uint64_t area[128] __attribute__((aligned(16)));
static const uint64_t dbl[] = { 0x3ff8000000000000, 0xc004cccccccccccd, 0x8000000000000000, 0x7ff0000000000000, 0x7ff8000000000123, 0xfff0000000000456, 0x000000000000789a, 0x43e8000000000001 };
static const uint32_t flt[] = { 0x3fc00000, 0xc0266666, 0x80000000, 0x7f800000, 0x7fc00123, 0xff800456, 0x0000789a, 0x5f400001 };
static const uint64_t fpcr[] = { 0, 1u << 25, 1u << 24, 3u << 24 };
#define KINDS 8

__attribute__((noreturn, used)) void cmain(uint64_t *sp)
{
	(void)sp;
	uint64_t calls = 0, seed = 1;
	uint32_t bad = 0, bad_ops = 0;
	for (uint32_t op = 0; op < fn_ops; op++) {
		uint32_t lost = 0, other = 0, nan = 0;
		int first_k = -1, first_mode = -1;
		for (int mode = 0; mode < 4; mode++) {
			__asm__ volatile("msr fpcr, %0" : : "r"(fpcr[mode]));
			for (uint32_t c = 0; c < 2 * KINDS * KINDS * KINDS; c++) {
				const uint32_t kind[3] = { c % KINDS, c / KINDS % KINDS, c / KINDS / KINDS % KINDS }, wide = c / KINDS / KINDS / KINDS;
				uint64_t want[2] = { 0, 0 };
				for (uint32_t k = 0; k < fn_ks; k++) {
					for (int i = 0; i < 3; i++) {	/* all lanes the same kind, or the upper half an ordinary number */
						const uint64_t f = flt[kind[i]] | (uint64_t)flt[kind[i]] << 32;
						area[2 * i] = wide ? dbl[kind[i]] : f;
						area[2 * i + 1] = c & 1 ? area[2 * i] : wide ? dbl[i] : flt[i] | (uint64_t)flt[i + 1] << 32;
					}
					for (int j = 8; j < 128; j++)
						area[j] = j < 56 ? (seed = seed * 6364136223846793005ull + 1442695040888963407ull) : 0;
					((void (*)(uint64_t *))(uintptr_t)(fn_first + fn_table[op * fn_ks + k]))(area);
					calls++;
					int l = 0;
					for (uint32_t j = 0; j < 2 * fn_k[k]; j++)
						l |= area[56 + j] != area[8 + j];
					if (k == 0) {
						want[0] = area[6];
						want[1] = area[7];
					}
					const int r = area[6] != want[0] || area[7] != want[1];
					if ((l || r) && first_k < 0) {
						first_k = (int)fn_k[k];
						first_mode = mode;
					}
					lost += (uint32_t)l;
					other += (uint32_t)r;
					nan += (l || r) && (kind[0] == 4 || kind[0] == 5 || kind[1] == 4 || kind[1] == 5 || kind[2] == 4 || kind[2] == 5);
				}
			}
		}
		__asm__ volatile("msr fpcr, xzr");
		if (!lost && !other)
			continue;
		bad += lost + other;
		bad_ops++;
		rt_puts("WRONG "); rt_puts(fn_name[op]);
		rt_puts(": another register changed "); rt_putu(lost);
		rt_puts(", result differs "); rt_putu(other);
		rt_puts("; with a NaN operand "); rt_putu(nan);
		rt_puts("; first with "); rt_putu((uint64_t)first_k);
		rt_puts(" registers, mode "); rt_putu((uint64_t)first_mode);
		rt_puts("\n");
	}
	rt_puts("instructions "); rt_putu(fn_ops);
	rt_puts(", calls "); rt_putu(calls);
	rt_puts(", wrong instructions "); rt_putu(bad_ops);
	rt_puts(bad ? "\nFRT FAIL\n" : "\nFRT PASS\n");
	rt_exit(bad != 0);
}

RT_START;
