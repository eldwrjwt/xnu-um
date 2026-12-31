/* Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * Map calls for the lines of a64run -t: hint, fixed, refused, a bad address pointer; as trap, message and call. Takes the place of the dynamic linker, as reg.c. No Apple code. */
#include "sv.h"
#define AT(n) (0x3000000000ull + (n) * 0x10000ull)
void *memset(void *d, int c, size_t n) { volatile char *p = d; while (n--) *p++ = (char)c; return d; }
static int bad;
static void check(const char *n, int ok) { out(n); out(ok ? " ok\n" : " BAD\n"); bad += !ok; }
__attribute__((noreturn)) static void leave(int c) { SYS(1, c, 0, 0, 0, 0, 0); __builtin_trap(); }

/* mach_vm_map with any value in the frame pointer */
uint32_t map_fp(uint64_t task, void *at, uint64_t size, uint64_t mask, uint64_t flags, uint64_t prot, uint64_t fp);
__asm__(".text\n.p2align 2\n_map_fp:\n\tstp x29, x30, [sp, #-16]!\n\tmov x29, x6\n\tmov x16, #-15\n\tsvc #0x80\n\tldp x29, x30, [sp], #16\n\tret\n");

static uint64_t task;
static void put(unsigned char *m, int at, uint64_t v, int n) { for (int i = 0; i < n; i++) m[at + i] = (unsigned char)(v >> (8 * i)); }
static uint32_t message(uint32_t id, uint64_t at, uint32_t flags)
{
	static _Alignas(8) unsigned char m[256];
	const int f = id == 4800 ? 32 : 48;
	const uint32_t size = id == 4800 ? 52 : 100;
	put(m, 0, 0, 100);
	put(m, f, at, 8), put(m, f + 8, 0x4000, 8), put(m, id == 4800 ? 48 : 72, flags, 4);
	if (id != 4800)
		put(m, 88, 3, 4), put(m, 92, 7, 4), put(m, 96, 1, 4);
	struct ret r = SYS8(-47, m, 3, (uint64_t)size << 32 | 0x1513, task, (uint64_t)id << 32, 0, (uint64_t)128 << 32, 0);
	return (uint32_t)r.v ? 1000 : m[32];
}

__attribute__((noreturn, used)) static void cmain(void)
{
	uint64_t at, frame[2];
	task = (uint32_t)SYS(-28, 0, 0, 0, 0, 0, 0).v;
	frame[0] = (uint64_t)frame;	/* a frame that names itself as its caller's */
	frame[1] = 0x1234;
	at = AT(1);
	check("trap, hint", map_fp(task, &at, 0x4000, 0, 1, 3, 0) == 0 && at);
	at = AT(2);
	check("trap, fixed, frame pointer not mapped", map_fp(task, &at, 0x4000, 0, 0, 3, 0x10) == 0 && at == AT(2));
	check("trap, refused, frame pointer not aligned", map_fp(task, &at, 0x4000, 0, 0, 3, 7) == 3 && at == AT(2));
	check("trap, bad address pointer, frame in a circle", map_fp(task, (void *)8, 0x4000, 0, 1, 3, (uint64_t)frame) == 1);
	at = AT(3);
	check("allocate, fixed", (uint32_t)SYS(-10, task, &at, 0x4000, 0, 0, 0).v == 0 && at == AT(3));
	check("allocate, bad address pointer", (uint32_t)SYS(-10, task, 8, 0x4000, 1, 0, 0).v == 1);
	check("message map, hint", message(4811, AT(4), 1) == 0);
	check("message map, fixed", message(4811, AT(5), 0) == 0);
	check("message map, refused", message(4811, AT(5), 0) == 3);
	check("message allocate, hint", message(4800, AT(6), 1) == 0);
	struct ret r = SYS(197, AT(7), 0x4000, 3, 0x1002, -1, 0);
	check("mmap, hint", !r.err && r.v);
	r = SYS(197, AT(8), 0x4000, 3, 0x1012, -1, 0);
	check("mmap, fixed", !r.err && r.v == AT(8));
	r = SYS(197, AT(9), 0x4000, 1, 2, 99, 0);
	check("mmap, refused", r.err && r.v == 9);
	out(bad ? "MAPS FAIL\n" : "MAPS PASS\n");
	leave(!!bad);
}
__asm__(".globl __start\n.p2align 2\n__start:\n\tmov x0, sp\n\tand sp, x0, #-16\n\tb _cmain\n");
