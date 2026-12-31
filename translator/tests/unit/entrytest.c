/* Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * entrytest.c: the app sandbox's rule (static/as/entry.c) by itself. A made-up dyld from the file and a made-up shared cache with a dyld of its own stand in for the program's
 * memory; the kernel's answers, a64run's memory reads and its stop are stand-ins too. Each case runs in its own process: the rule is asked once in a process. */
#include "run.h"
#include "as.h"
#include "um_a64sr.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

enum { SLIDE = 0x14000, FILE_AT = 0x10000000, OWN_AT = 0x20000000, SIZE = 0x40000 };
enum { MH = 0x8000, ENTRY = 0x9000, STATE = 0x30100 };		/* in the cache */
#define CACHE (UM_A64SR_BASE + SLIDE)
static struct { uint64_t lo, hi; } g_mem[3];
static bool g_kernel_says = true;
static char g_text[1024];
static int g_pipe;
const char *g_path = "prog";

bool a64_copy_in(void *to, uint64_t a, size_t n)
{
	for (int i = 0; i < 3; i++)
		if (a >= g_mem[i].lo && a < g_mem[i].hi && n <= g_mem[i].hi - a)
			return memcpy(to, (void *)a, n);
	return false;
}
bool region_in(void) { return g_mem[1].hi; }
uint64_t region_at(void) { return g_mem[1].lo; }
uint64_t region_size(void) { return UM_A64SR_SIZE27; }
int st_sys(uint32_t nr, uint64_t a, uint64_t b, uint64_t c, uint64_t d, uint64_t e, uint64_t f, uint64_t r[2])
{
	(void)a, (void)d, (void)e, (void)f, (void)r;
	if (nr != 381 || b != 2)
		return 78;
	*(uint64_t *)*(uint64_t *)c = g_kernel_says;
	return 0;
}
static _Noreturn void stop(void)
{
	if (write(g_pipe, g_text, strlen(g_text)) < 0)
		_exit(9);
	_exit(126);
}
void st_die(const char *what, long number) { snprintf(g_text, sizeof g_text, "%s %ld", what, number); stop(); }
void quit(const char *fmt, ...)
{
	va_list v;
	va_start(v, fmt);
	vsnprintf(g_text, sizeof g_text, fmt, v);
	va_end(v);
	stop();
}

static void *map(uint64_t at, size_t n)
{
	void *p = mmap((void *)at, n, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
	if (p != (void *)at)
		exit(8);
	return p;
}

/* A dyld with its header at at, and its state at state; the addresses in it are without slide. */
static void dyld(uint64_t at, uint64_t slide, uint64_t state)
{
	struct { uint32_t h[8]; struct { uint32_t cmd, size; char name[16]; uint64_t v[4]; uint32_t max, prot, nsects, flags; } s[2];
		struct { char name[16], seg[16]; uint64_t addr, len; uint32_t rest[8]; } c; } m = {
		.h = { 0xfeedfacf, 0x100000c, 2, 7, 2, 2 * 72 + 80 },
		.s = { { .cmd = 0x19, .size = 72, .name = "__TEXT", .v = { at - slide } }, { .cmd = 0x19, .size = 72 + 80, .name = "__DATA_DIRTY", .nsects = 1 } },
		.c = { .name = "__all_image_info", .seg = "__DATA_DIRTY", .addr = state - slide, .len = 0x170 } };
	memcpy((void *)at, &m, sizeof m);
}

enum { NO_CACHE = 1, NO_STATE = 2, NOT_ENTERED = 4, KERNEL_NO = 8, NO_CHANGE = 16, REUSED = 32, TOO_EARLY = 64, OLD_CACHE = 128 };

static void run(int how)
{
	static const struct um_a64_who yes = { .version = UM_A64_WHO_VERSION, .size = sizeof yes, .app_sandbox = UM_A64_YES, .app_inherit = UM_A64_NO };
	memcpy(map(UM_A64_WHO, UM_A64_WHO_SIZE), &yes, sizeof yes);
	map(FILE_AT, SIZE), g_mem[0].lo = FILE_AT, g_mem[0].hi = FILE_AT + SIZE;
	map(OWN_AT, SIZE), g_mem[2].lo = OWN_AT, g_mem[2].hi = OWN_AT + SIZE;
	dyld(FILE_AT, FILE_AT, FILE_AT + 0x20000);
	if (!(how & NO_CACHE)) {
		map(CACHE, SIZE), g_mem[1].lo = CACHE, g_mem[1].hi = CACHE + SIZE;
		memcpy((void *)CACHE, "dyld_v1  arm64e", 16);
		if (!(how & OLD_CACHE)) {
			*(uint64_t *)(CACHE + 0x78) = UM_A64SR_BASE + MH;
			*(uint64_t *)(CACHE + 0x80) = UM_A64SR_BASE + ENTRY;
		}
		*(uint64_t *)(CACHE + 0xe0) = UM_A64SR_BASE;
		dyld(CACHE + MH, SLIDE, CACHE + STATE);
		if (how & NO_STATE)
			*(uint32_t *)(CACHE + MH) = 0;
	}
	g_kernel_says = !(how & KERNEL_NO);
	uint8_t *state = (uint8_t *)FILE_AT + 0x20000;

	as_sandbox_rule(true);
	const struct image im = { .header = FILE_AT, .lo = FILE_AT, .hi = FILE_AT + SIZE };
	entry_begin(&im);
	entry_code(FILE_AT + 0x1000);
	entry_look();
	if (!(how & NO_CHANGE)) {
		entry_code(CACHE + ENTRY);
		entry_look();
		munmap((void *)FILE_AT, SIZE);
		g_mem[0].hi = 0;
		state = (uint8_t *)CACHE + STATE;
	}
	if (how & REUSED) {		/* the program's own code lies where the file's dyld was, and a byte that looks like "ready" */
		memset(map(FILE_AT, SIZE), 1, SIZE);
		g_mem[0].hi = FILE_AT + SIZE;
		entry_look();
		entry_code(FILE_AT + 0x1000);
	}
	entry_look();
	if (!(how & NOT_ENTERED)) {
		strcpy((char *)OWN_AT, "Sandbox");
		entry_call((const uint64_t[8]){ OWN_AT }, 0);
	}
	if (!g_entry_waits)
		_exit(7);
	if (!(how & TOO_EARLY))
		state[25] = 1;
	entry_code(OWN_AT + 0x1000);
	_exit(g_entry_waits ? 6 : 0);
}

int main(void)
{
	static const struct { const char *name; int how, rc; const char *text; } t[] = {
		{ "dyld goes on in the cache, the file's is unmapped", 0, 0, "" },
		{ "a cache, but the file's dyld goes on", NO_CHANGE, 0, "" },
		{ "no cache", NO_CHANGE | NO_CACHE, 0, "" },
		{ "a cache without a dyld", NO_CHANGE | OLD_CACHE, 0, "" },
		{ "the cache's dyld has no state", NO_STATE, 126, "shared region's dyld is not found" },
		{ "the header names no dyld and the file's is unmapped", OLD_CACHE, 126, "the state of dyld from the file at" },
		{ "own code where the file's dyld was", REUSED, 126, "before libSystem is ready" },
		{ "own code before libSystem is ready", TOO_EARLY, 126, "before libSystem is ready" },
		{ "libSystem did not enter", NOT_ENTERED, 126, "has not entered it" },
		{ "the kernel says no", KERNEL_NO, 126, "does not confirm" },
	};
	int bad = 0;
	for (size_t i = 0; i < sizeof t / sizeof *t; i++) {
		int p[2], st = 0;
		char b[1024];
		if (pipe(p))
			return 2;
		pid_t c = fork();
		if (!c) {
			g_pipe = p[1];
			run(t[i].how);
		}
		close(p[1]);
		ssize_t n = read(p[0], b, sizeof b - 1);
		b[n > 0 ? n : 0] = 0;
		close(p[0]);
		waitpid(c, &st, 0);
		const bool ok = WIFEXITED(st) && WEXITSTATUS(st) == t[i].rc && (*t[i].text ? strstr(b, t[i].text) != NULL : !*b);
		printf("entry: %s: %s, rc %d %s\n", t[i].name, ok ? "ok" : "WRONG", WIFEXITED(st) ? WEXITSTATUS(st) : -WTERMSIG(st), b);
		bad += !ok;
	}
	return bad != 0;
}
