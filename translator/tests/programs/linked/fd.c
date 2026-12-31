/* Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * Our own stand-in for a dynamic linker (a64run -d fd program): checks what the kernel side owes dyld at its start (stack,
 * commpage, Mach memory traps, sysctl, shared region calls), then starts the program's main. No Apple code.
 * With the arguments "rwx" or "codewrite" it asks for writable code, with "unsigned FILE" it maps FILE as code without registering a signature: a64run must stop.
 * With "oolmessage" it sends itself eight pieces of 4 KiB in one message. The kernel puts them on 4 KiB pages, several in one 16 KiB page:
 * giving one back or protecting it must leave its neighbours alone.
 * With "message" it changes its memory with Mach messages instead of traps, which must work the same; with "oldmessage" (old form) a64run must stop;
 * with "unknownmessage", "codemessage", "wxmessage" and "entrymessage" a64run must stop.
 * With "writeopen", "writeshared", "writefirst", "writemapped" or "writecut" (only where the stand-in kernel cuts nothing) and a signed FILE of our own it gets the right to write to a file it also
 * runs as code, in both orders: a64run must stop. It never writes. */
#include "sv.h"

static int bad;
static void check(const char *name, int ok)
{
	out(name);
	out(ok ? " ok\n" : " BAD\n");
	bad += !ok;
}

__attribute__((naked, used)) void _start(void)
{
	__asm__("mov x0, sp\n\tmov x29, #0\n\tmov x30, #0\n\tb _go");
}

struct lc { uint32_t cmd, size; };

static int sysctl_name(const char *name, void *v, uint64_t *n)
{
	struct ret r = SYS(274, name, len(name), v, n, 0, 0);
	return r.err ? (int)r.v : 0;
}

/* Memory requests as MIG sends them: 32-bit words, 8-byte values unaligned; the answer comes in the same buffer. */
static void put8(uint32_t *m, int w, uint64_t v) { m[w] = (uint32_t)v; m[w + 1] = (uint32_t)(v >> 32); }
static uint64_t get8(const uint32_t *m, int w) { return m[w] | (uint64_t)m[w + 1] << 32; }

static uint32_t send(uint32_t *m, uint32_t task, int old, uint32_t id, uint32_t size, int object)
{
	static uint32_t reply;
	if (!reply)
		reply = (uint32_t)SYS(-26, 0, 0, 0, 0, 0, 0).v;
	m[0] = 0x1513 | (object ? 0x80000000 : 0);
	m[1] = size;
	m[2] = task;
	m[3] = reply;
	m[4] = 0;
	m[5] = id;
	if (object) {	/* one port descriptor, copy send */
		m[6] = 1;
		m[8] = 0;
		m[9] = 0x130000;
	}
	int n = object ? 10 : 6;
	m[n] = 0;
	m[n + 1] = 1;
	struct ret r = old ? SYS8(-31, m, 3, size, 160, reply, 0, 0, 0)
		: SYS8(-47, m, 0x200000003, m[0] | (uint64_t)size << 32, task | (uint64_t)reply << 32, (uint64_t)id << 32,
			(object ? 1 : 0) | (uint64_t)reply << 32, 160, 0);
	return (uint32_t)r.v ? (uint32_t)r.v : m[8];
}

/* In two 16 KiB pages at the same place inside the page, so that one can take the place of the other. */
__attribute__((naked, noinline, aligned(16384))) static int forty_two(void) { __asm__("mov w0, #42\n\tret"); }
__attribute__((naked, noinline, aligned(16384))) static int forty_three(void) { __asm__("mov w0, #43\n\tret"); }

/* Registers the signature of a thin file, as dyld does (fcntl F_ADDFILESIGS_RETURN). */
static int add_signature(uint64_t fd)
{
	struct { int64_t start; uint64_t blob, size; } s = { 0, 0, 0 };
	struct ret r = SYS(197, 0, 0x4000, 1, 2, fd, 0);
	if (r.err)
		return 0;
	const uint32_t *h = (const uint32_t *)r.v;
	const struct lc *c = (const struct lc *)(h + 8);
	for (uint32_t i = 0; i < h[4]; i++, c = (const struct lc *)((const char *)c + c->size))
		if (c->cmd == 0x1d) {	/* LC_CODE_SIGNATURE */
			s.blob = ((const uint32_t *)(c + 1))[0];
			s.size = ((const uint32_t *)(c + 1))[1];
		}
	return s.size && !SYS(92, fd, 97, &s, 0, 0, 0).err;
}

/* open() with the place as its path: EFAULT means that nothing is mapped there */
static int gone(uint64_t at) { struct ret r = SYS(5, at, 0, 0, 0, 0, 0); return r.err && r.v == 14; }
/* May the kernel write there? */
static int writes(uint64_t at) { int mib[2] = { 6, 7 }; uint64_t n = 4; return !SYS(202, mib, 2, at, &n, 0, 0).err; }

static uint32_t map_object(uint32_t *m, uint32_t task, uint32_t object, uint64_t size, uint64_t mask)
{
	for (int i = 0; i < 40; i++)
		m[i] = 0;
	m[7] = object;
	put8(m, 14, size);
	put8(m, 16, mask);
	m[18] = 1;	/* anywhere */
	m[22] = 3;
	m[23] = 3;
	m[24] = 2;
	return send(m, task, 0, 4811, 100, 1);
}

/* A memory entry of one or three 4 KiB pages, as an x86_64 program makes it, mapped with 16 KiB. a = our own page. */
static void short_object(uint32_t task, uint64_t a)
{
	uint32_t m[40];
	for (int k = 1; k <= 3; k += 2) {
		uint64_t have = (uint64_t)k * 0x1000;
		for (int i = 0; i < 40; i++)
			m[i] = 0;
		put8(m, 12, have);
		put8(m, 14, a);
		m[16] = 3;
		send(m, task, 0, 4817, 68, 1);
		uint32_t object = m[7];
		check("short object: made with 4 KiB pages", m[5] == 4917 && m[0] >> 31 && object && get8(m, 12) == have);
		*(volatile char *)(a + have - 1) = (char)(0x40 + k);
		uint32_t e = map_object(m, task, object, 0x4000, k == 1 ? 0 : 0xfffff);
		uint64_t b = get8(m, 9);
		check("short object: mapped with 16 KiB", !e && b && !(b & (k == 1 ? 0x3fff : 0xfffff)));
		if (e || !b)
			continue;
		const volatile char *c = (const volatile char *)b;
		check("short object: its memory is there, zero behind it", c[have - 1] == 0x40 + k && !c[have] && !c[0x3fff]);
		check("short object: can be written, not behind its end", writes(b + have - 8) && !writes(b + have) && !writes(b + 0x3ff0));
		out(*(volatile uint32_t *)(a + have - 8) == 0x4000 ? "short object: shared\n" : "short object: a copy, only right in the stand-in\n");
		check("short object: given back as a whole", !(uint32_t)SYS(-12, task, b, 0x4000, 0, 0, 0).v && gone(b) && gone(b + 0x3000));
		check("short object: a mapping of 32 KiB stays refused", map_object(m, task, object, 0x8000, 0) == 4 && m[5] == 4911);
		/* asked for with its own size, then mapped a second time: LaunchServices does so with the page it gets from an x86_64 program */
		e = map_object(m, task, object, have, 0);
		b = get8(m, 9);
		check("short object, own size: mapped, zero behind it", !e && b && !(b & 0x3fff) && *(volatile char *)(b + have - 1) == 0x40 + k && !gone(b + 0x3000)
			&& !*(volatile char *)(b + 0x3fff));
		if (e || !b)
			continue;
		check("short object, own size: can be written, not behind its end", writes(b + have - 8) && !writes(b + have));
		for (int i = 0; i < 40; i++)
			m[i] = 0;
		m[7] = task;
		put8(m, 14, have);
		m[18] = 1;
		put8(m, 19, b);
		e = send(m, task, 0, 4813, 92, 1);
		uint64_t d = get8(m, 9);
		check("short object, own size: a second mapping", !e && d && d != b && *(volatile char *)(d + have - 1) == 0x40 + k);
		if (!e && d) {
			*(volatile char *)(b + have - 2) = 0x17;
			out(*(volatile char *)(d + have - 2) == 0x17 ? "short object, own size: shared\n" : "short object, own size: a copy, only right in the stand-in\n");
			check("short object, own size: second mapping given back", !(uint32_t)SYS(-12, task, d, have, 0, 0, 0).v && gone(d) && gone(d + 0x3000));
		}
		check("short object, own size: given back", !(uint32_t)SYS(-12, task, b, have, 0, 0, 0).v && gone(b) && gone(b + 0x3000));
	}
	/* the same with shm_open: 5000 bytes are two 4 KiB pages */
	struct ret r = SYS(266, "/a64-fd-short", 0xa02, 0600, 0, 0, 0);	/* create, exclusive, read and write */
	if (r.err && r.v == 78) {
		out("shm_open: not in the stand-in, NOT TESTED\n");
		return;
	}
	uint64_t fd = r.v;
	int made = !r.err;
	SYS(267, "/a64-fd-short", 0, 0, 0, 0, 0);
	check("short shm: made", made && !SYS(201, fd, 5000, 0, 0, 0, 0).err);
	struct ret p = SYS(197, 0, 5000, 3, 1, fd, 0), q = SYS(197, 0, 0x4000, 3, 1, fd, 0);
	check("short shm: mapped twice", !p.err && !q.err);
	if (!p.err && !q.err) {
		*(volatile char *)(p.v + 4999) = 9;
		check("short shm: shared, zero behind it", *(volatile char *)(q.v + 4999) == 9 && !*(volatile char *)(q.v + 0x3fff));
		check("short shm: can be written, not behind its end", writes(q.v + 0x1ff8) && !writes(q.v + 0x2000));
		SYS(73, p.v, 0x4000, 0, 0, 0, 0);
		SYS(73, q.v, 0x4000, 0, 0, 0, 0);
	}
	SYS(6, fd, 0, 0, 0, 0, 0);
}

static void by_message(uint32_t task, int old)
{
	uint32_t m[40] = { 0 };
	put8(m, 10, 100);
	m[12] = 1;
	uint32_t e = send(m, task, old, 4800, 52, 0);
	uint64_t a = get8(m, 9);
	check("message allocate: 16 KiB page", !e && a && !(a & 0x3fff));
	if (!e && a) {
		*(volatile char *)(a + 0x3fff) = 1;
		put8(m, 8, a + 0x1000);
		put8(m, 10, 0x1000);
		m[12] = 0;
		m[13] = 1;
		check("message protect: read only", !send(m, task, old, 4802, 56, 0) && *(volatile char *)(a + 0x3fff) == 1);
		put8(m, 8, a);
		put8(m, 10, 0x4000);
		m[12] = 0;
		m[13] = 3;
		e = send(m, task, old, 4802, 56, 0);
		*(volatile char *)a = 2;
		check("message protect: writable again", !e);
	}
	for (int i = 0; i < 40; i++)
		m[i] = 0;
	put8(m, 12, 0x4000);	/* a memory entry over data: only over code a64run stops */
	put8(m, 14, a);
	m[16] = 3;
	send(m, task, old, 4817, 68, 1);
	check("message memory entry over data: passed on", m[5] == 4917 && m[0] >> 31 && m[7]);
	if (!old)
		short_object(task, a);
	for (int i = 0; i < 40; i++)
		m[i] = 0;
	put8(m, 14, 0x5000);	/* mach_vm_map without an object, larger alignment */
	put8(m, 16, 0xfffff);
	m[18] = 1;
	m[22] = 3;
	m[23] = 7;
	m[24] = 1;
	e = send(m, task, old, 4811, 100, 1);
	uint64_t b = get8(m, 9);
	check("message map: alignment", !e && b && !(b & 0xfffff));
	if (!e && b)
		*(volatile char *)(b + 0x7fff) = 1;
	/* our own code a second time, as Objective-C does for its trampolines */
	uint64_t f42 = (uint64_t)forty_two, f43 = (uint64_t)forty_three;
	__asm__("" : "+r"(f42), "+r"(f43));	/* the linker keeps only 4 KiB of the alignment; the compiler must not count on it */
	uint64_t in = f42 & 0x3fff, page = f42 - in;
	check("message test: same place inside the page", (f43 & 0x3fff) == in);
	for (int i = 0; i < 40; i++)
		m[i] = 0;
	m[7] = task;
	put8(m, 14, 0x4000);
	m[18] = 1;
	put8(m, 19, page);
	m[22] = 1;
	e = send(m, task, old, 4813, 92, 1);
	uint64_t c = get8(m, 9);
	check("message remap: 16 KiB page", !e && c && !(c & 0x3fff) && c != page);
	if (!e && c)
		check("the second mapping of the code runs", ((int (*)(void))(c + in))() == 42);
	if (!e && c) {	/* other code in the same place, with the overwrite flag: the old translation must be gone */
		for (int i = 0; i < 40; i++)
			m[i] = 0;
		m[7] = task;
		put8(m, 12, c);
		put8(m, 14, 0x1000);
		m[18] = 0x4000;
		put8(m, 19, f43);
		m[22] = 1;
		check("message remap over it: same place", !send(m, task, old, 4813, 92, 1) && get8(m, 9) == c);
		check("the new code runs there, not the old", ((int (*)(void))(c + in))() == 43);
	}
	if (!e && c && !SYS(-14, task, c, 0x4000, 0, 3, 0).v) {	/* the second mapping as data: writing there must not reach the first */
		*(volatile uint32_t *)(c + in) = 0x52800580;	/* mov w0, #44 */
		check("message remap: a write to the second mapping leaves the first alone",
			*(volatile uint32_t *)(c + in) == 0x52800580 && *(volatile uint32_t *)f43 == 0x52800560 && ((int (*)(void))f43)() == 43);
	}
	put8(m, 8, c);
	put8(m, 10, 0x4000);
	check("message deallocate", !send(m, task, old, 4801, 48, 0));
}

enum { PIECES = 8, PIECE = 4096 };
static int whole(const uint64_t *at, int i) { return *(volatile uint8_t *)at[i] == 0x31 + i && *(volatile uint8_t *)(at[i] + PIECE - 1) == 0x31 + i; }
/* Sends n pieces from from to port and receives them again; at gets their places. take: they are taken away from the sender. */
static int round_trip(uint32_t port, uint64_t from, int n, int take, uint64_t *at)
{
	uint32_t m[64] = { 0 }, size = 28 + 16 * (uint32_t)n;
	m[0] = 0x80000014;	/* complex, make send */
	m[1] = size;
	m[2] = port;
	m[5] = 77;
	m[6] = (uint32_t)n;
	for (int i = 0; i < n; i++) {
		put8(m, 7 + 4 * i, from + (uint64_t)i * PIECE);
		m[9 + 4 * i] = 0x01000100 | (take != 0);	/* out of line, virtual copy */
		m[10 + 4 * i] = PIECE;
	}
	struct ret r = SYS8(-47, m, 0x400000003, m[0] | (uint64_t)size << 32, port, (uint64_t)77 << 32, (uint32_t)n | (uint64_t)port << 32, sizeof m, 0);
	if ((uint32_t)r.v || m[5] != 77 || !(m[0] >> 31) || m[6] != (uint32_t)n)
		return 0;
	for (int i = 0; i < n; i++) {
		at[i] = get8(m, 7 + 4 * i);
		if (!at[i] || at[i] & 0xfff || m[10 + 4 * i] != PIECE)
			return 0;
	}
	return 1;
}

static void out_of_line(uint64_t task)
{
	uint32_t port = 0;
	uint64_t from = 0, at[PIECES];
	int have[PIECES], shared = 0, ok = 1;
	check("ool: port and memory", !SYS(-16, task, 1, &port, 0, 0, 0).v && port && !SYS(-10, task, &from, PIECES * PIECE, 1, 0, 0).v && from);
	for (int i = 0; i < PIECES * PIECE; i++)
		((volatile uint8_t *)from)[i] = (uint8_t)(0x31 + i / PIECE);
	int sent = round_trip(port, from, PIECES, 0, at);
	check("ool: sent and received", sent);
	if (!sent)
		return;
	for (int i = 0; i < PIECES; i++) {
		have[i] = 1;
		ok &= whole(at, i);
		for (int k = 0; k < i; k++)
			shared += at[i] >> 14 == at[k] >> 14;
	}
	check("ool: the pieces are right", ok);
	check("ool test: some pieces share a 16 KiB page", shared > 0);
	if (!ok)
		return;
	/* one after another, each time in another way: trap, message, munmap (only on a 16 KiB page); the others are looked at each time */
	int first = -1, trap = 0, message = 0, bsd = 0;
	for (int i = 0; i < PIECES; i++)
		if (!(at[i] & 0x3fff) && first < 0)
			first = i;
	for (int n = 0; n < PIECES; n++) {
		int i = n == 0 && first >= 0 ? first : 0;
		while (!have[i])
			i++;
		if (n == 0) {	/* protect it first: its neighbours stay writable, and it can be made writable again */
			ok &= !(uint32_t)SYS(-14, task, at[i], PIECE, 0, 1, 0).v;
			for (int k = 0; k < PIECES; k++)
				if (k != i)
					*(volatile uint8_t *)at[k] = (uint8_t)(0x31 + k);
			ok &= !(uint32_t)SYS(-14, task, at[i], PIECE, 0, 3, 0).v;
			*(volatile uint8_t *)at[i] = (uint8_t)(0x31 + i);
			check("ool: protect changes one piece only", ok);
		}
		if (n == 0 && first >= 0) {
			ok &= !SYS(73, at[i], PIECE, 0, 0, 0, 0).err;
			bsd++;
		} else if (n & 1) {
			ok &= !(uint32_t)SYS(-12, task, at[i], PIECE, 0, 0, 0).v;
			trap++;
		} else {
			uint32_t q[40] = { 0 };
			put8(q, 8, at[i]);
			put8(q, 10, PIECE);
			ok &= !send(q, (uint32_t)task, 0, 4801, 48, 0);
			message++;
		}
		have[i] = 0;
		ok &= gone(at[i]);
		for (int k = 0; k < PIECES; k++)
			ok &= !have[k] || whole(at, k);
	}
	check("ool: given back one by one, the others stay", ok && trap && message);
	out(bsd ? "ool: munmap tried as well\n" : "ool: no piece on a 16 KiB page, munmap not tried\n");
	/* A page of the program's own, its first 4 KiB sent away: the kernel may put new pieces there. Giving such a piece back must leave the rest. */
	uint64_t mine = 0, got[8 * PIECES];
	int n = 0, landed = -1;
	ok = !SYS(-10, task, &mine, 0x4000, 1, 0, 0).v && mine;
	for (int i = 0; ok && i < 0x4000; i++)
		((volatile uint8_t *)mine)[i] = 0x5a;
	ok = ok && round_trip(port, mine, 1, 1, got);
	n = ok;
	for (int k = 0; ok && k < 7 && landed < 0; k++) {
		for (int i = 0; i < n; i++)
			if (got[i] >> 14 == mine >> 14)
				landed = i;
		if (landed < 0) {
			ok = round_trip(port, from, PIECES, 0, got + n);
			n += PIECES;
		}
	}
	check("ool: memory sent away", ok);
	if (ok && landed >= 0) {
		ok = !(uint32_t)SYS(-12, task, got[landed], PIECE, 0, 0, 0).v && gone(got[landed]);
		for (int i = 0x1000; ok && i < 0x4000; i++)
			ok = !gone(mine + (uint64_t)(i & ~0xfff)) && ((volatile uint8_t *)mine)[i] == 0x5a;
		check("ool: a piece in the program's own page goes alone", ok);
	} else {
		out("ool: no piece came into the program's own page, NOT TESTED\n");
	}
	/* the program's own memory still goes in whole 16 KiB pages */
	check("ool: own memory goes as a whole", !(uint32_t)SYS(-12, task, from + 0x1000, 100, 0, 0, 0).v && gone(from) && gone(from + 0x3000) && !gone(from + 0x4000));
}

__attribute__((noreturn, used)) void go(uint64_t *sp)
{
	const uint32_t *h = (const uint32_t *)sp[0];
	uint64_t argc = sp[1];
	char **argv = (char **)(sp + 2), **envp = argv + argc + 1, **apple = envp;
	int priv = 0, seen = 0;
	check("stack: header of the program", !((uintptr_t)sp & 15) && h[0] == 0xfeedfacf && h[1] == 0x0100000c && h[3] == 2);
	check("stack: arguments", argc >= 1 && argc < 100 && !argv[argc]);
	for (; *apple; apple++)
		priv += starts(*apple, "DYLD_SHARED_REGION=private");
	apple++;
	/* a64run -R leaves the variable out: the cache comes from the kernel's region. The argument "region" says that this is such a run. */
	if (argc == 2 && starts(argv[1], "region"))
		check("stack: no private shared region with -R", priv == 0);
	else
		check("stack: private shared region", priv == 1);
	static const char *const want[] = { "executable_path=", "stack_guard=0x", "malloc_entropy=0x", "ptr_munge=0x", "main_stack=0x",
		"executable_file=0x", "dyld_file=0x", "th_port=0x", "security_config=0x0" };
	for (int i = 0; apple[i]; i++)
		for (int k = 0; k < 9; k++)
			seen |= starts(apple[i], want[k]) << k;
	check("stack: the kernel's strings", seen == 0x1ff && starts(apple[0], "executable_path="));

	const volatile uint8_t *cp = (const uint8_t *)0xFFFFFC000, *ro = (const uint8_t *)0xFFFFF4000;
	uint64_t cap = *(const volatile uint64_t *)(cp + 0x10);
	check("commpage: version and page size", *(const volatile uint16_t *)(cp + 0x1e) == 3 && cp[0x25] == 14 && ro[0x25] == 14 && ro[0x37] == 14);
	check("commpage: features and CPUs", (cap >> 25 & 1) && (cap >> 51 & 1) && !(cap >> 59 & 7) && cp[0x22] && (cap >> 16 & 0xff) == cp[0x22]);
	check("commpage: no TPRO", !cp[0x10c]);
	uint64_t t0, t1, f;
	__asm__ volatile("isb\n\tmrs %0, cntvct_el0\n\tmrs %1, cntvct_el0\n\tmrs %2, cntfrq_el0" : "=r"(t0), "=r"(t1), "=r"(f));
	check("counter", t1 >= t0 && t0 && f);

	uint64_t task = SYS(-28, 0, 0, 0, 0, 0, 0).v, a = 0, b = 0;
	check("trap allocate", !SYS(-10, task, &a, 100, 1, 0, 0).v && a && !(a & 0x3fff));
	if (a) {
		*(volatile char *)(a + 0x3fff) = 1;
		check("trap protect", !SYS(-14, task, a, 0x4000, 0, 1, 0).v && *(volatile char *)(a + 0x3fff) == 1);
		check("trap deallocate", !SYS(-12, task, a, 100, 0, 0, 0).v);
	}
	check("trap map with a larger alignment", !SYS(-15, task, &b, 0x5000, 0xfffff, 1, 3).v && b && !(b & 0xfffff));
	if (b) {
		*(volatile char *)(b + 0x7fff) = 1;
		SYS(-12, task, b, 0x8000, 0, 0, 0);
	}

	uint64_t v = 0, n = 8;
	uint32_t w = 9;
	check("sysctl hw.pagesize", !sysctl_name("hw.pagesize", &v, &n) && n == 8 && v == 0x4000);
	n = 4;
	check("sysctl arm feature there", !sysctl_name("hw.optional.arm.FEAT_LSE", &w, &n) && n == 4 && w == 1);
	n = 4;
	check("sysctl arm feature not there", !sysctl_name("hw.optional.arm.FEAT_SME", &w, &n) && w == 0);
	int mib[2] = { 6, 7 };
	w = 0;
	n = 4;
	check("sysctl by number", !SYS(202, mib, 2, &w, &n, 0, 0).err && w == 0x4000);
	struct ret r = SYS(294, &v, 0, 0, 0, 0, 0);
	check("no native shared cache", r.err && r.v == 22 && !SYS(294, 0, 0, 0, 0, 0, 0).err);
	r = SYS(550, 0, 0, 0, 0, 0, 0);
	check("no page linking in the kernel", r.err && r.v == 45);

	uint64_t p = 0x123456789abcull, q = p;
	__asm__ volatile("pacia %0, %1" : "+r"(q) : "r"((uint64_t)7));
	check((h[2] & 0xffffff) == 2 ? "arm64e: pointers are signed" : "arm64: pointer keys are off", (p != q) == ((h[2] & 0xffffff) == 2));

	if (argc == 3 && starts(argv[1], "unsigned")) {
		r = SYS(5, argv[2], 0, 0, 0, 0, 0);
		out("mapping a file as code without a registered signature: a64run must stop now\n");
		r = SYS(197, 0, 0x4000, 5, 2, r.v, 0);
		check("a64run stopped", 0);
	}

	if (argc == 2 && starts(argv[1], "undefined"))
		__asm__ volatile("udf #0");
	if (argc == 2 && starts(argv[1], "nomemory"))
		*(volatile char *)16 = 1;
	if (argc == 2 && starts(argv[1], "rwx")) {
		SYS(-10, task, &a, 0x4000, 1, 0, 0);
		SYS(-14, task, a, 0x4000, 0, 7, 0);
		check("a64run stopped", 0);
	}
	if (argc == 2 && starts(argv[1], "codewrite")) {	/* the program's own accepted code, made writable as well */
		SYS(74, h, 0x4000, 7, 0, 0, 0);
		check("a64run stopped", 0);
	}
	if (argc == 2 && starts(argv[1], "oolmessage")) {
		bad = 0;	/* only this part counts here */
		out_of_line(task);
		out(bad ? "OOL FAIL\n" : "OOL PASS\n");
		SYS(1, bad != 0, 0, 0, 0, 0, 0);
	}
	if (argc == 2 && (starts(argv[1], "message") || starts(argv[1], "oldmessage"))) {
		by_message((uint32_t)task, argv[1][0] == 'o');
		out(bad ? "MESSAGE FAIL\n" : "MESSAGE PASS\n");
		SYS(1, bad != 0, 0, 0, 0, 0, 0);
	}
	if (argc == 2 && starts(argv[1], "unknownmessage")) {	/* mach_vm_reallocate: not handled */
		uint32_t m[40] = { 0 };
		send(m, (uint32_t)task, 0, 4829, 88, 0);
		check("a64run stopped", 0);
	}
	if (argc == 2 && starts(argv[1], "entrymessage")) {	/* mach_make_memory_entry over our own code */
		uint32_t m[40] = { 0 };
		put8(m, 12, 0x4000);
		put8(m, 14, (uint64_t)forty_two);
		m[16] = 1;
		send(m, (uint32_t)task, 0, 4817, 68, 1);
		check("a64run stopped", 0);
	}
	if (argc == 2 && (starts(argv[1], "codemessage") || starts(argv[1], "wxmessage"))) {	/* data made executable; code made writable */
		uint32_t m[40] = { 0 };
		SYS(-10, task, &a, 0x4000, 1, 0, 0);
		put8(m, 8, argv[1][0] == 'c' ? a : (uint64_t)forty_two);
		put8(m, 10, 0x4000);
		m[12] = 0;
		m[13] = argv[1][0] == 'c' ? 5 : 7;
		send(m, (uint32_t)task, 0, 4802, 56, 0);
		check("a64run stopped", 0);
	}
	if (argc == 3 && starts(argv[1], "write")) {
		int k = argv[1][5] == 'o' ? 0 : argv[1][5] == 's' ? 1 : argv[1][5] == 'f' ? 2 : argv[1][5] == 'm' ? 3 : 4;
		struct ret w = { 0, 0 }, f = { 0, 0 };
		if (k && k < 4)
			w = SYS(5, argv[2], 2, 0, 0, 0, 0);
		if (k == 3) {
			r = SYS(197, 0, 0x4000, 1, 1, w.v, 0);
			check("write: shared mapping", !r.err);
			SYS(6, w.v, 0, 0, 0, 0, 0);
		}
		f = SYS(5, argv[2], 0, 0, 0, 0, 0);
		check("write: files open, signature registered", !w.err && !f.err && add_signature(f.v));
		if (k == 0 || k == 4)
			SYS(5, argv[2], k ? 0x400 : 2, 0, 0, 0, 0);
		else if (k == 1)
			SYS(197, 0, 0x4000, 1, 1, w.v, 0);
		else
			SYS(197, 0, 0x4000, 5, 2, f.v, 0);
		check("a64run stopped", 0);
	}
	r = SYS(26, 0, 0, 0, 0, 0, 0);
	check("no tracing", r.err && r.v == 1);

	const struct lc *c = (const struct lc *)(h + 8);
	uint64_t entry = 0;
	for (uint32_t i = 0; i < h[4]; i++, c = (const struct lc *)((const char *)c + c->size))
		if (c->cmd == 0x80000028)
			entry = *(const uint64_t *)(c + 1) + (uint64_t)h;
	check("the program's main found", entry != 0);
	int e = entry ? ((int (*)(int, char **, char **, char **))entry)((int)argc, argv, envp, apple) : 1;
	check("main came back with 42", e == 42);
	out(bad ? "FD FAIL\n" : "FD PASS\n");
	SYS(1, bad != 0, 0, 0, 0, 0, 0);
	__builtin_trap();
}
