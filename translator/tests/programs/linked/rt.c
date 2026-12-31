/* Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * Frees over the unmapped rest of a 16 KiB block (mem.c, free_size), four ways: munmap, the trap, messages 4801 and 3802. Each case is a child of fork
 * and must end as listed: alive, or killed by the guard for a free over a hole. Each case has its own address, so a64run's lines name the case.
 *   rt         every case, on Linux: the stand-in is the guard (A64SR_GUARD=1)
 *   rt xnu     in the guest: the guard is made deadly for this program first; without message 3802, which the kernel does not have.
 *              Memory from a message is left out: started by hand the process is x86_64 and gets it on any 4 KiB page.
 *              Deadly cases there only by the trap, but the hole in the middle all three ways: 10 children are killed
 *   rt behind | rt under    another thread maps the rest, or frees the start, between a64run's look and the free (A64SR_GUARD=map, gone)
 *   rt cut     the rest of a 16 KiB block of the program's own disappears without a call that a64run sees (A64SR_GUARD=cut); then it frees 16 KiB
 * Takes the place of the dynamic linker, as reg.c. No Apple code. */
#include "sv.h"
#define AT(n) (0x3000000000ull + (uint64_t)(n) * 0x100000ull)
#define K4 0x1000ull
#define K16 0x4000ull
void *memset(void *d, int c, size_t n) { volatile char *p = d; while (n--) *p++ = (char)c; return d; }
static int bad;
__attribute__((noreturn)) static void leave(int c) { SYS(1, c, 0, 0, 0, 0, 0); __builtin_trap(); }

static void put8(uint32_t *m, int w, uint64_t v) { m[w] = (uint32_t)v; m[w + 1] = (uint32_t)(v >> 32); }
static uint32_t task, reply;
/* Request and answer in one buffer, as MIG. object: one port descriptor, our own task */
static uint32_t send(uint32_t *m, uint32_t id, uint32_t size, int object)
{
	m[0] = 0x1513 | (object ? 0x80000000 : 0);
	m[1] = size, m[2] = task, m[3] = reply, m[4] = 0, m[5] = id;
	if (object)
		m[6] = 1, m[7] = task, m[8] = 0, m[9] = 0x130000;
	m[object ? 10 : 6] = 0, m[object ? 11 : 7] = 1;
	struct ret r = SYS8(-47, m, 0x200000003, m[0] | (uint64_t)size << 32, task | (uint64_t)reply << 32, (uint64_t)id << 32, (uint64_t)(object != 0) | (uint64_t)reply << 32, 160, 0);
	return (uint32_t)r.v ? (uint32_t)r.v : m[8];
}

static _Alignas(16384) char src[0x4000] = { 1 };
/* n bytes at at and no more: a second mapping of our own data. a64run passes size and answer of this form on as they are (VM_FLAGS_RETURN_DATA_ADDR). */
static void place(uint64_t at, uint64_t n)
{
	uint32_t m[40] = { 0 };
	put8(m, 12, at), put8(m, 14, n), put8(m, 16, 0);
	m[18] = 0x100000;
	put8(m, 19, (uint64_t)src);
	m[21] = 0, m[22] = 2;
	const uint32_t e = send(m, 4813, 92, 1);
	if (e || (m[9] | (uint64_t)m[10] << 32) != at)
		leave(10);
}
/* not by mmap MAP_FIXED: that replaces what is there, and XNU raises the same guard for it when nothing is there */
static void whole(uint64_t at, uint64_t n) { uint64_t a = at; if ((uint32_t)SYS(-10, task, &a, n, 0, 0, 0).v || a != at) leave(11); }
/* open() with the place as its path: 14 means that nothing is mapped there */
static int gone(uint64_t at) { struct ret r = SYS(5, at, 0, 0, 0, 0, 0); return r.err && r.v == 14; }

enum { MUNMAP, TRAP, M4801, M3802, WAYS };
/* No tables of pointers: nobody relocates this program. */
static const char way[][16] = { "munmap", "trap", "message 4801", "message 3802" };
static void give(int w, uint64_t at, uint64_t n)
{
	uint32_t m[40] = { 0 };
	struct ret r = { 0, 0 };
	if (w == MUNMAP) {
		r = SYS(73, at, n, 0, 0, 0, 0);
	} else if (w == TRAP) {
		r.v = SYS(-12, task, at, n, 0, 0, 0).v;	/* a trap says nothing in the carry flag */
	} else {
		put8(m, 8, at), put8(m, 10, n);
		r.v = send(m, w == M4801 ? 4801 : 3802, 48, 0);
	}
	if (r.err || (uint32_t)r.v)
		leave(12);
}

/* Memory from a message: the kernel chooses the place. Our own port, one descriptor with an address. */
static uint64_t mail(uint64_t n)
{
	static uint32_t port, m[64];
	if (!port && (uint32_t)SYS(-16, task, 1, &port, 0, 0, 0).v)
		leave(13);
	m[0] = 0x80000014, m[1] = 44, m[2] = port, m[3] = 0, m[4] = 0, m[5] = 77, m[6] = 1;
	put8(m, 7, (uint64_t)src);
	m[9] = 1u << 24 | 1u << 8, m[10] = (uint32_t)n;
	if ((uint32_t)SYS8(-47, m, 0x400000001, m[0] | (uint64_t)44 << 32, port, (uint64_t)77 << 32, 1, 0, 0).v)
		leave(14);
	if ((uint32_t)SYS8(-47, m, 0x400000002, 0, 0, 0, (uint64_t)port << 32, 200, 0).v || m[10] != n)
		leave(15);
	return m[7] | (uint64_t)m[8] << 32;
}

/* size freed first, then what must be so. dead: the guard must end the child. */
static const struct { char name[48]; int dead, no_munmap; } cases[] = {
	{ "4 KiB, freed as 16", 0, 0 }, { "4 KiB, freed as 16 less a few bytes", 0, 0 }, { "20 KiB, freed as 32", 0, 0 }, { "4 KiB, freed as 4", 0, 0 }, { "16 KiB of its own, freed as 16", 0, 0 },
	{ "8 KiB in two mappings, freed as 16", 0, 0 },
	{ "nothing there, freed as 16", 1, 0 }, { "a hole in the middle of the block", 1, 0 }, { "a hole in an earlier block", 1, 0 }, { "4 KiB, freed as 16 twice", 1, 0 },
	{ "16 KiB of its own, freed twice", 1, 0 }, { "only the rest", 1, 1 }, { "the start is not mapped", 1, 0 }, { "a block with nothing behind a whole one", 1, 0 },
	{ "4 KiB from a message, freed as 16", 0, 0 },
};
enum { NCASE = sizeof cases / sizeof *cases, MAIL = NCASE - 1, MIDDLE = 7 };
static void run(int c, int w)
{
	uint64_t a = AT(c);
	switch (c) {
	case 0: place(a, K4), give(w, a, K16); break;
	case 1: place(a, K4), give(w, a, K16 - 100); break;
	case 2: place(a, 5 * K4), give(w, a, 2 * K16); break;
	case 3: place(a, K4), give(w, a, K4); break;
	case 4: whole(a, K16), give(w, a, K16); break;
	case 5: place(a, K4), place(a + K4, K4), give(w, a, K16); break;
	case 6: give(w, a, K16); break;
	case 7: place(a, K4), place(a + 3 * K4, K4), give(w, a, K16); break;
	case 8: place(a, K4), whole(a + K16, K16), give(w, a, 2 * K16); break;
	case 9: place(a, K4), give(w, a, K16), give(w, a, K16); break;
	case 10: whole(a, K16), give(w, a, K16), give(w, a, K16); break;
	case 11: place(a, K4), give(w, a + 2 * K4, 2 * K4); break;
	case 12: place(a + K4, K4), give(w, a, K16); break;
	case 13: whole(a, K16), give(w, a, 2 * K16); break;
	case MAIL: a = mail(K4); if (a & (K16 - 1)) leave(16); give(w, a, K16); break;
	}
	leave(gone(a) && gone(a + K4) && gone(a + K16) ? 0 : 17);
}

static int split(uint64_t *pid)	/* 1 in the child */
{
	register uint64_t x0 __asm__("x0") = 0, x1 __asm__("x1") = 9, x16 __asm__("x16") = 2;
	uint64_t c;
	__asm__ volatile("svc #0x80\n\tcset %2, cs" : "+r"(x0), "+r"(x1), "=&r"(c) : "r"(x16) : "memory", "cc");
	*pid = x0;
	return c ? -1 : (int)x1;
}
static void ports(void) { task = (uint32_t)SYS(-28, 0, 0, 0, 0, 0, 0).v, reply = (uint32_t)SYS(-26, 0, 0, 0, 0, 0, 0).v; }
static void number(uint32_t v) { char b[12]; int i = 11; b[i] = 0; do b[--i] = (char)('0' + v % 10); while (v /= 10); out(b + i); }

/* This program's behaviour for memory guards, as the kernel has it: 1 delivered, 8 deadly (task_info.h). */
static uint32_t behaviour(uint32_t set)
{
	uint32_t m[40] = { 0 };
	if (set) {
		m[8] = set;
		if (send(m, 3453, 36, 0))
			return 1000;
	}
	for (int i = 0; i < 40; i++)
		m[i] = 0;
	return send(m, 3452, 24, 0) ? 1001 : m[9];
}

/* Memory anywhere, with an address given: for allocate the kernel does not look at it, mmap tries again from the start, map keeps it as a hint. */
static void anywhere(void)
{
	static const char how[][24] = { "allocate by trap", "allocate by message", "mmap", "map by trap" };
	static const uint64_t from[] = { 0x7fffffe00000, 0x2345678000 };
	for (int i = 0; i < 8; i++) {
		const int w = i & 3, high = i < 4;
		uint64_t at = from[!high];
		uint32_t m[40] = { 0 }, e;
		if (w == 0) {
			e = (uint32_t)SYS(-10, task, &at, K16, 1, 0, 0).v;
		} else if (w == 1) {
			put8(m, 8, at), put8(m, 10, K16);
			m[12] = 1;
			e = send(m, 4800, 52, 0);
			at = m[9] | (uint64_t)m[10] << 32;
		} else if (w == 2) {
			struct ret r = SYS(197, at, K16, 3, 0x1002, -1, 0);
			e = r.err ? (uint32_t)r.v : 0, at = r.v;
		} else {
			e = (uint32_t)SYS(-15, task, &at, K16, 0, 1, 3).v;
		}
		const int no = w == 3 && high, ok = no ? e == 3 : !e && at && at < from[0] && !(at & (K16 - 1));
		out(how[w]), out(high ? ", the address behind the end: " : ", an ordinary address: "), number(e), out(ok ? " ok\n" : " BAD\n");
		bad += !ok;
		if (ok && !no)
			*(volatile char *)at = 1, give(TRAP, at, K16);
	}
}

__attribute__((noreturn, used)) static void cmain(uint64_t *sp)
{
	/* as dyld gets it: the program's header, argc, argv */
	const int argc = (int)sp[1];
	char **argv = (char **)(sp + 2);
	const char *how = argc > 1 ? argv[1] : "";
	const int xnu = starts(how, "xnu"), behind = starts(how, "behind"), under = starts(how, "under"), cut = starts(how, "cut");
	ports();
	if (xnu) {
		uint32_t was = behaviour(0), now = was < 1000 ? behaviour((was & 0xff) | 9) : was;
		out("guard: was "), number(was), out(" now "), number(now);
		out(now < 1000 && (now & 9) == 9 ? " deadly ok\n" : " BAD\n");
		bad += !(now < 1000 && (now & 9) == 9);
	}
	if (!behind && !under && !cut)
		anywhere();
	for (int c = 0; c < NCASE; c++)
		for (int w = 0; w < WAYS; w++) {
			if ((w == MUNMAP && cases[c].no_munmap) || (xnu && w == M3802) || c == MAIL || (xnu && cases[c].dead && w != TRAP && c != MIDDLE) || ((behind || under) && c) || (cut && c != 4))
				continue;
			uint64_t pid;
			int32_t st = -1, dead = cases[c].dead;
			const int k = split(&pid);
			if (k == 1) {
				ports();
				if (behind) {		/* freed: only what was there; the 4 KiB of the other thread stay */
					place(AT(0), K4), give(w, AT(0), K16);
					leave(gone(AT(0)) && !gone(AT(0) + K4) && gone(AT(0) + 2 * K4) ? 0 : 17);
				}
				run(c, w);
			}
			if (under)
				dead = 1;
			struct ret r;
			do
				r = SYS(7, pid, &st, 0, 0, 0, 0);
			while (r.err && r.v == 4);
			const int ok = k == 0 && !r.err && r.v == pid && st == (dead ? 9 : 0);
			out(cases[c].name), out(", "), out(way[w]), out(st == 0 ? ": alive" : st == 9 ? ": killed" : ": status ");
			if (st && st != 9)
				number((uint32_t)st);
			out(ok ? " ok\n" : " BAD\n");
			bad += !ok;
		}
	out(bad ? "RT FAIL\n" : "RT PASS\n");
	leave(!!bad);
}
__asm__(".globl __start\n.p2align 2\n__start:\n\tmov x0, sp\n\tand sp, x0, #-16\n\tb _cmain\n");
