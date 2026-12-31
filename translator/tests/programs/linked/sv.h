/* Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * Raw system calls and output for the milestone 2 test programs. */
#include <stddef.h>
#include <stdint.h>
struct ret { uint64_t v; int err; };
static inline struct ret sys8(uint64_t nr, uint64_t a, uint64_t b, uint64_t c, uint64_t d, uint64_t e, uint64_t f, uint64_t g, uint64_t h)
{
	register uint64_t x0 __asm__("x0") = a, x1 __asm__("x1") = b, x2 __asm__("x2") = c;
	register uint64_t x3 __asm__("x3") = d, x4 __asm__("x4") = e, x5 __asm__("x5") = f;
	register uint64_t x6 __asm__("x6") = g, x7 __asm__("x7") = h;
	register uint64_t x16 __asm__("x16") = nr;
	uint64_t carry;
	__asm__ volatile("svc #0x80\n\tcset %1, cs" : "+r"(x0), "=&r"(carry), "+r"(x1)
		: "r"(x2), "r"(x3), "r"(x4), "r"(x5), "r"(x6), "r"(x7), "r"(x16) : "memory", "cc");
	return (struct ret){ x0, (int)carry };
}
#define SYS8(nr, a, b, c, d, e, f, g, h) sys8((uint64_t)(int64_t)(nr), (uint64_t)(a), (uint64_t)(b), (uint64_t)(c), (uint64_t)(d), (uint64_t)(e), (uint64_t)(f), (uint64_t)(g), (uint64_t)(h))
#define SYS(nr, a, b, c, d, e, f) SYS8(nr, a, b, c, d, e, f, 0, 0)
static inline size_t len(const char *s) { size_t n = 0; while (s[n]) n++; return n; }
static inline void out(const char *s) { SYS(4, 1, s, len(s), 0, 0, 0); }
static inline int starts(const char *s, const char *p) { while (*p) if (*s++ != *p++) return 0; return 1; }
