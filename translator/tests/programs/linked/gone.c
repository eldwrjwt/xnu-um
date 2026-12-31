/* Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * As dyld does: the linker (GONE_LINKER) works, starts the program, and the program unmaps the linker's code. The program's argument: stay = it does not;
 * part = only its last page; fork = and then a child that ends as well;
 * lib FILE = and then a signed library is mapped and called. */
#include "sv.h"
struct lc { uint32_t cmd, size; };
#ifdef GONE_LINKER
extern const char _mh_dylinker_header[] __asm__("__mh_dylinker_header");
static const struct lc *find(const char *h, uint32_t cmd)
{
	const struct lc *c = (const void *)(h + 32);
	for (uint32_t n = ((const uint32_t *)h)[4]; n--; c = (const void *)((const char *)c + c->size))
		if (c->cmd == cmd)
			return c;
	return 0;
}
#define W(n) __attribute__((noinline)) static uint64_t w##n(uint64_t x) { __asm__ volatile("" : "+r"(x)); return x & 1 ? x * 3 + n : x / 2 + n; }
W(0) W(1) W(2) W(3) W(4) W(5) W(6) W(7) W(8) W(9)
__attribute__((noreturn, used)) static void cmain(uint64_t *sp)
{
	const char *h = (const char *)sp[0];
	const struct lc *m = find(h, 0x80000028u), *t = find(_mh_dylinker_header, 0x19);
	uint64_t x = (uint64_t)sp[1];
	for (int i = 0; i < 40; i++)
		x = w0(w1(w2(w3(w4(w5(w6(w7(w8(w9(x))))))))));
	__asm__ volatile("" : : "r"(x));
	if (!m || !t)
		__builtin_trap();
	((void (*)(uint64_t, uint64_t, uint64_t))(h + *(const uint64_t *)(m + 1)))((uint64_t)_mh_dylinker_header, ((const uint64_t *)t)[4], (uint64_t)sp);
	__builtin_trap();
}
__asm__(".globl _start\n.p2align 2\n_start:\n\tmov x0, sp\n\tand sp, x0, #-16\n\tb _cmain\n\t.p2align 2\n\t.space 40000\n");
#else
static int lib(const char *path)	/* as dyld: signature first, then the code */
{
	struct { int64_t start; uint64_t blob, size; } s = { 0, 0, 0 };
	uint64_t text = 0, len_ = 0;
	struct ret f = SYS(5, path, 0, 0, 0, 0, 0);
	struct ret r = SYS(197, 0, 0x4000, 1, 2, f.v, 0);
	if (f.err || r.err)
		return 0;
	const uint32_t *h = (const uint32_t *)r.v;
	const struct lc *c = (const struct lc *)(h + 8);
	for (uint32_t i = 0; i < h[4]; i++, c = (const struct lc *)((const char *)c + c->size)) {
		if (c->cmd == 0x1d)
			s.blob = ((const uint32_t *)(c + 1))[0], s.size = ((const uint32_t *)(c + 1))[1];
		if (c->cmd == 0x19 && !len_)	/* __TEXT and its first section */
			len_ = ((const uint64_t *)c)[6], text = ((const uint32_t *)c)[18 + 12];
	}
	if (!s.size || !text || SYS(92, f.v, 97, &s, 0, 0, 0).err)
		return 0;
	r = SYS(197, 0, len_, 5, 2, f.v, 0);
	return !r.err && ((uint64_t (*)(uint64_t))(r.v + text))(27) == 214;
}
void start(uint64_t at, uint64_t size, const uint64_t *sp) __asm__("_main");
void start(uint64_t at, uint64_t size, const uint64_t *sp)
{
	const char *arg = sp[1] > 1 ? (const char *)sp[3] : "";
	struct ret r = { 0, 0 };
	if (starts(arg, "part"))
		r = SYS(73, at + size - 0x4000, 0x4000, 0, 0, 0, 0);
	else if (!starts(arg, "stay"))
		r = SYS(73, at, size, 0, 0, 0, 0);
	if (!r.err && r.v)
		r.err = 1;
	if (starts(arg, "lib") && !lib((const char *)sp[4]))
		r.err = 1;
	if (starts(arg, "fork")) {
		SYS(2, 0, 0, 0, 0, 0, 0);
		SYS(7, -1, 0, 0, 0, 0, 0);	/* the parent waits, the child has nobody to wait for */
	}
	out(r.err ? "GONE FAIL\n" : "GONE PASS\n");
	SYS(1, r.err, 0, 0, 0, 0, 0);
	__builtin_trap();
}
#endif
