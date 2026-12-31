/* Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * mach_vm_reallocate (message 4829) to the program's own task. Takes the place of the dynamic linker, as asks.c. No Apple code.
 * grow | given | move | refuse (A64_REALLOCATE unset, unset, move, refuse on Linux): what the program sees, and that its later frees reach whole pages.
 * lost: a refused FIXED + OVERWRITE. odd | code: must be stopped by name. */
#include "sv.h"
void *memset(void *d, int c, size_t n) { volatile char *p = d; while (n--) *p++ = (char)c; return d; }
static int bad;
static void check(const char *n, int ok) { out(n); out(ok ? " ok\n" : " BAD\n"); bad += !ok; }
__attribute__((noreturn)) static void leave(int c) { SYS(1, c, 0, 0, 0, 0, 0); __builtin_trap(); }

enum { K16 = 0x4000 };
static uint64_t task;
static void put(unsigned char *m, int at, uint64_t v, int n) { for (int i = 0; i < n; i++) m[at + i] = (unsigned char)(v >> (8 * i)); }

/* the kernel's answer, or 1000 for a send or receive error; *to is the new place */
static uint32_t reallocate(uint64_t src, uint64_t n, uint64_t *to, uint64_t room, uint32_t options, uint32_t flags)
{
	static _Alignas(8) unsigned char m[256];
	uint32_t kr;
	put(m, 0, 0, 100);
	put(m, 32, src, 8), put(m, 40, n, 8), put(m, 48, *to, 8), put(m, 56, room, 8), put(m, 72, options, 4), put(m, 76, flags, 4);
	struct ret r = SYS8(-47, m, 3, (uint64_t)80 << 32 | 0x1513, task, (uint64_t)4829 << 32, 0, (uint64_t)128 << 32, 0);
	__builtin_memcpy(&kr, m + 32, 4);
	__builtin_memcpy(to, m + 36, 8);
	return (uint32_t)r.v ? 1000 : kr;
}

static uint64_t fresh(int pages)	/* with a number in each page */
{
	struct ret r = SYS(197, 0, (uint64_t)pages * K16, 3, 0x1002, -1, 0);
	for (int i = 0; !r.err && i < pages; i++)
		*(volatile uint32_t *)(r.v + (uint64_t)i * K16 + 8) = 100u + (uint32_t)i;
	return r.err ? 0 : r.v;
}

static int holds(uint64_t at, int pages)
{
	int ok = 1;
	for (int i = 0; i < pages; i++)
		ok &= *(volatile uint32_t *)(at + (uint64_t)i * K16 + 8) == 100u + (uint32_t)i;
	return ok;
}

static int mapped(uint64_t at)		/* madvise(normal): refused for a hole */
{
	return !SYS(75, at, K16, 0, 0, 0, 0).err;
}

static int parts(uint64_t at)		/* how many of a page's four 4 KiB parts are mapped; on an arm64 kernel 0 or 4 */
{
	int n = 0;
	for (int i = 0; i < 4; i++)
		n += !SYS(75, at + (uint64_t)i * 0x1000, 0x1000, 0, 0, 0, 0).err;
	return n;
}

__attribute__((noreturn, used)) static void cmain(uint64_t *sp)
{
	if (sp[0] > 100)
		sp++;
	const char *a = sp[0] > 1 ? (const char *)sp[2] : "grow";
	uint64_t to = 0, at = fresh(2);
	task = SYS(-28, 0, 0, 0, 0, 0, 0).v;
	check("memory", at != 0);
	if (starts(a, "odd")) {
		reallocate(at, 0x1000, &to, K16, 0, 1);
		out("not stopped BAD\n"), leave(3);
	} else if (starts(a, "code")) {
		reallocate((uint64_t)&cmain & ~(uint64_t)(K16 - 1), K16, &to, 2 * K16, 0, 1);
		out("not stopped BAD\n"), leave(3);
	} else if (starts(a, "refuse")) {
		check("the kernel's own answer: 1", reallocate(at, 2 * K16, &to, 8 * K16, 0, 1) == 1);
		check("the source is as before", holds(at, 2));
	} else if (starts(a, "lost")) {	/* A64_REALLOCATE=refuse */
		uint64_t room = fresh(2);
		to = room;
		check("over what is there, refused: 1", reallocate(at, 2 * K16, &to, 2 * K16, 0, 0x4000) == 1 && holds(at, 2));
		check("the source is freed whole", !SYS(73, at, K16 + 5, 0, 0, 0, 0).err && !parts(at) && !parts(at + K16));
		check("the place is not taken for whole pages", !SYS(73, room, K16 + 5, 0, 0, 0, 0).err && !parts(room) && parts(room + K16) == 3);
	} else if (starts(a, "given")) {
		uint64_t room = fresh(6);
		to = room;
		check("a place that is taken: 3", reallocate(at, 2 * K16, &to, 4 * K16, 0, 0) == 3 && holds(at, 2) && holds(room, 6));
		SYS(73, room, 6 * K16, 0, 0, 0, 0);
		to = room;
		check("a given place", !reallocate(at, 2 * K16, &to, 4 * K16, 0, 0) && to == room && holds(room, 2) && !mapped(at) && !mapped(at + K16));
		at = fresh(3);
		to = room;
		check("over what is there", !reallocate(at, 3 * K16, &to, 4 * K16, 0, 0x4000) && to == room && holds(room, 3) && !mapped(at));
		at = room;
		to = 0;
		check("smaller: 4", reallocate(at, 3 * K16, &to, 2 * K16, 0, 1) == 4 && holds(at, 3));
		check("free with an odd length", !SYS(73, at, 3 * K16 + 5, 0, 0, 0, 0).err && !parts(at) && !parts(at + 3 * K16));
	} else {
		check("more room", !reallocate(at, 2 * K16, &to, 8 * K16, 0, 1) && to && !(to & (K16 - 1)));
		check("the contents came along", holds(to, 2));
		for (int i = 2; i < 8; i++)
			*(volatile uint32_t *)(to + (uint64_t)i * K16 + 8) = 100u + (uint32_t)i;
		check("the new room is there", holds(to, 8));
		if (starts(a, "move"))
			check("it moved, the source is gone", to != at && !mapped(at) && !mapped(at + K16));
		at = to;
		check("the same size: no change", !reallocate(at, 8 * K16, &to, 8 * K16, 0, 1) && to == at && holds(at, 8));
		/* an odd length: only for pages known as the program's own does the free take the whole last page */
		check("free with an odd length", !SYS(73, at, 7 * K16 + 5, 0, 0, 0, 0).err && !parts(at) && !parts(at + 7 * K16));
		if (starts(a, "move")) {
			at = fresh(2);
			check("leave zeros", !reallocate(at, 2 * K16, &to, 4 * K16, 1, 1) && to != at && holds(to, 2)
				&& mapped(at + K16) && !*(volatile uint32_t *)(at + 8) && !*(volatile uint32_t *)(at + K16 + 8));
			check("the zeros are freed whole", !SYS(73, at, K16 + 5, 0, 0, 0, 0).err && !parts(at) && !parts(at + K16));
		}
	}
	if (starts(a, "refuse"))
		check("free with an odd length", !SYS(73, at, K16 + 5, 0, 0, 0, 0).err && !parts(at) && !parts(at + K16));
	out(bad ? "MOVES FAIL\n" : "MOVES PASS\n");
	leave(bad != 0);
}
__asm__(".globl __start\n.p2align 2\n__start:\n\tmov x0, sp\n\tand sp, x0, #-16\n\tb _cmain\n");
