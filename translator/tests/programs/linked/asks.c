/* Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * A program that may run signed code only asks for memory for generated code. Takes the place of the dynamic linker, as reg.c. No Apple code.
 * refused: the kernel says no: the program gets that answer and goes on. gwx gjit gx glater gtrap gprot gmsg gremap: the kernel says yes: a64run must stop by name.
 * advise | inherit | mbehave: calls on the memory of the translated code: must be stopped. helper: long blocks of an instruction that calls a helper. */
#include "sv.h"
#define FAKE_CODE_AT 0x2000000000ull	/* host_linux.c */
void *memset(void *d, int c, size_t n) { volatile char *p = d; while (n--) *p++ = (char)c; return d; }
static int bad;
static void check(const char *n, int ok) { out(n); out(ok ? " ok\n" : " BAD\n"); bad += !ok; }
__attribute__((noreturn)) static void leave(int c) { SYS(1, c, 0, 0, 0, 0, 0); __builtin_trap(); }

/* v0 += v1 * v2 in half precision, 8192 times */
__asm__(".text\n.arch_extension fp16\n.p2align 2\n_helper:\n\tldp q0, q1, [x0]\n\tldr q2, [x0, #32]\n"
	".rept 8192\n\tfmla v0.8h, v1.8h, v2.8h\n.endr\n\tstr q0, [x0]\n\tret\n");
void helper(uint16_t *);

static uint64_t task;
static uint32_t word(const unsigned char *m, int at) { uint32_t v; __builtin_memcpy(&v, m + at, 4); return v; }
static void put(unsigned char *m, int at, uint64_t v, int n) { for (int i = 0; i < n; i++) m[at + i] = (unsigned char)(v >> (8 * i)); }

/* a message to the program's own task; the kernel's answer, or 1000 for a send or receive error */
static uint32_t ask(unsigned char *m, uint32_t id, uint32_t size)
{
	struct ret r = SYS8(-47, m, 3, (uint64_t)size << 32 | 0x1513, task, (uint64_t)id << 32, 0, (uint64_t)128 << 32, 0);
	return (uint32_t)r.v ? 1000 : word(m, 32);
}

static uint32_t map_message(uint64_t prot)		/* mach_vm_map, anywhere, no object */
{
	static _Alignas(8) unsigned char m[256];
	put(m, 0, 0, 100);
	put(m, 56, 0x4000, 8), put(m, 72, 1, 4), put(m, 88, prot, 4), put(m, 92, 7, 4), put(m, 96, 1, 4);
	return ask(m, 4811, 100);
}

static uint32_t remap_message(uint64_t src, uint64_t prot)	/* mach_vm_remap_new */
{
	static _Alignas(8) unsigned char m[256];
	put(m, 0, 0, 100);
	put(m, 28, task, 4), put(m, 56, 0x4000, 8), put(m, 72, 1, 4), put(m, 76, src, 8), put(m, 88, prot, 4), put(m, 92, 7, 4), put(m, 96, 1, 4);
	return ask(m, 4821, 100);
}

static uint32_t short_message(uint32_t id, uint64_t at, uint64_t x, uint64_t y, uint32_t size)	/* protect, behavior_set */
{
	static _Alignas(8) unsigned char m[256];
	put(m, 0, 0, 64);
	put(m, 32, at, 8), put(m, 40, 0x4000, 8), put(m, 48, x, 4), put(m, 52, y, 4);
	return ask(m, id, size);
}

__attribute__((noreturn, used)) static void cmain(uint64_t *sp)
{
	if (sp[0] > 100)
		sp++;
	const char *a = sp[0] > 1 ? (const char *)sp[2] : "refused";
	struct ret r = SYS(197, 0, 0x4000, 3, 0x1002, -1, 0);
	volatile uint32_t *p = (volatile uint32_t *)r.v;
	uint64_t at = r.v, here = (uint64_t)&cmain & ~0x3fffull;
	check("memory", !r.err);
	task = SYS(-28, 0, 0, 0, 0, 0, 0).v;
	p[0] = 0x52800120, p[1] = 0xd65f03c0;	/* mov w0, #9; ret */
	if (starts(a, "refused")) {
		r = SYS(197, 0, 0x4000, 7, 0x1002, -1, 0);
		check("mmap write and execute: 13", r.err && r.v == 13);
		r = SYS(197, at, 0x4000, 7, 0x1012, -1, 0);
		check("the same over own memory: 13", r.err && r.v == 13);
		r = SYS(197, 0, 0x4000, 7, 0x1802, -1, 0);
		check("mmap MAP_JIT: 13", r.err && r.v == 13);
		r = SYS(197, 0, 0x4000, 5, 0x1002, -1, 0);
		check("mmap execute, no file: 13", r.err && r.v == 13);
		r = SYS(74, at, 0x4000, 7, 0, 0, 0);
		check("mprotect write and execute: 13", r.err && r.v == 13);
		r = SYS(74, at, 0x4000, 5, 0, 0, 0);
		check("mprotect to execute later: 13", r.err && r.v == 13);
		r = SYS(74, here, 0x4000, 7, 0, 0, 0);
		check("mprotect own code writable: 13", r.err && r.v == 13);
		check("trap protect: 2", SYS(-14, task, at, 0x4000, 0, 7, 0).v == 2);
		uint64_t to = 0;
		check("trap map: 2", SYS(-15, task, &to, 0x4000, 0, 1, 7).v == 2);
		check("message protect: 2", short_message(4802, at, 0, 7, 56) == 2);
		check("message map: 2", map_message(7) == 2);
		check("message remap: 2", remap_message(at, 5) == 2);
		p[2] = 5;
		check("the memory is as before", p[0] == 0x52800120 && p[2] == 5);
	} else if (starts(a, "helper")) {
		static _Alignas(16) uint16_t v[24];
		for (int i = 8; i < 24; i++)
			v[i] = 0x3c00;		/* 1.0 */
		helper(v);
		int ok = 1;
		for (int i = 0; i < 8; i++)
			ok &= v[i] == 0x6800;	/* 2048: one more is rounded away */
		check("8192 times one more", ok);
	} else {
		if (starts(a, "gwx"))
			SYS(197, 0, 0x4000, 7, 0x1002, -1, 0);
		else if (starts(a, "gjit"))
			SYS(197, 0, 0x4000, 7, 0x1802, -1, 0);
		else if (starts(a, "gx"))
			SYS(197, 0, 0x4000, 5, 0x1002, -1, 0);
		else if (starts(a, "glater"))
			SYS(74, at, 0x4000, 5, 0, 0, 0);
		else if (starts(a, "gtrap"))
			SYS(-15, task, &at, 0x4000, 0, 1, 7);
		else if (starts(a, "gprot"))
			SYS(-14, task, at, 0x4000, 0, 7, 0);
		else if (starts(a, "gmsg"))
			map_message(7);
		else if (starts(a, "gremap"))
			remap_message(at, 5);
		else if (starts(a, "advise"))
			SYS(75, FAKE_CODE_AT + 0x100000, 0x4000, 5, 0, 0, 0);
		else if (starts(a, "inherit"))
			SYS(250, FAKE_CODE_AT + 0x100000, 0x4000, 2, 0, 0, 0);
		else if (starts(a, "mbehave"))
			short_message(4810, FAKE_CODE_AT + 0x100000, 6, 0, 52);
		out("not stopped BAD\n");
		leave(3);
	}
	out(bad ? "ASKS FAIL\n" : "ASKS PASS\n");
	leave(bad != 0);
}
__asm__(".globl __start\n.p2align 2\n__start:\n\tmov x0, sp\n\tand sp, x0, #-16\n\tb _cmain\n");
