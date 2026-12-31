/* Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * A library that gone maps itself after the linker is gone: one function, the first and only thing in __text, no data. */
unsigned long golib(unsigned long x) __asm__("_golib");
unsigned long golib(unsigned long x)
{
	for (int i = 0; i < 10; i++) {
		__asm__ volatile("" : "+r"(x));
		x = x & 1 ? 3 * x + 1 : x / 2;
	}
	return x;
}
