/* Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * entry.c: programs whose entitlements ask for the app sandbox (static a64run only; takes the place of sbox.c). The arm64 libSystem's initializer enters the sandbox, as natively;
 * nothing here enters, answers or hides anything. The rule is only: no code of the program runs unless the process is in its sandbox.
 * - app-sandbox: the program's own entry call must have returned 0. That it was in some sandbox before is not enough.
 * - app-sandbox and inherit: it makes no entry of its own; the process must have been in a sandbox with a container when a64run started.
 * When: arm64 dyld sets libSystemInitialized in its dyld_all_image_infos directly after libSystem's initializer and before any other. That byte is looked at whenever the
 * program stops (call, trap, fault) until it is set, and before the first code outside dyld and the shared region is read. Anything unclear ends the program.
 * Which dyld: the one from the file starts, and may go on in the shared region's copy of dyld, which unmaps the file's and has a state of its own. The header of the
 * shared cache says where that copy lies and where it starts. From its first instruction on only its state counts, and the file's addresses are no longer dyld's. */
#include "run.h"
#include "as.h"
#include "um_a64sr.h"

#include <string.h>
#include <unistd.h>

bool g_entry_waits;			/* the rule is not met yet */
static bool g_inherit, g_was_in, g_entered;
static const struct image *g_dyld;
static uint64_t g_infos;		/* the state of the dyld that runs */
static uint64_t g_next, g_next_infos;	/* the shared region's dyld: its first instruction and its state; 0: none */

static int sandbox_ms(int what, void *q) { return st_sys(381, (uint64_t)"Sandbox", (uint64_t)what, (uint64_t)q, 0, 0, 0, NULL); }

static bool in_sandbox(void)		/* as sandbox_check(pid, NULL, 0) asks; true only for a clear yes */
{
	uint64_t answer = 0, q[32] = { (uint64_t)&answer, (uint64_t)getpid() };
	return !sandbox_ms(2, q) && answer;
}

static bool in_container(void)		/* the container's path, as __sandbox_in_a_container asks for it */
{
	char path[1025] = "";
	uint64_t q[3] = { (uint64_t)getpid(), (uint64_t)path, sizeof path - 1 };
	return in_sandbox() && !sandbox_ms(4, q) && path[0] == '/';
}

/* Before anything else of a64run and of the program: later the program could change what is asked for here. */
void as_sandbox_rule(bool told)
{
	if (!told)
		return;		/* by hand the process is a64run's own, with a64run's (no) entitlements */
	const struct um_a64_who *w = (const struct um_a64_who *)UM_A64_WHO;
	if (w->version != UM_A64_WHO_VERSION || w->size < offsetof(struct um_a64_who, app_inherit) + sizeof w->app_inherit)
		st_die("exec's page does not say whether this program belongs into the app sandbox, size", (long)w->size);
	if (w->app_sandbox == UM_A64_NO)
		return;
	if (w->app_sandbox != UM_A64_YES || (w->app_inherit != UM_A64_NO && w->app_inherit != UM_A64_YES))
		st_die("it is unclear whether this program belongs into the app sandbox, answers", (long)(w->app_sandbox * 10 + w->app_inherit));
	g_inherit = w->app_inherit == UM_A64_YES;
	g_was_in = g_inherit && in_container();
	g_entry_waits = true;
}

static bool in_region(uint64_t a) { return region_in() && a >= UM_A64SR_BASE && a - UM_A64SR_BASE < region_size(); }

/* Where the section __all_image_info of the loaded image at header lies; 0: none. */
static uint64_t infos_of(uint64_t header)
{
	struct { uint32_t magic, cputype, cpusubtype, filetype, ncmds, size, flags, reserved; } h;
	struct { uint32_t cmd, size; char name[16]; uint64_t addr, len, off, filelen; uint32_t max, prot, nsects, flags; } s;
	struct { char name[16], seg[16]; uint64_t addr, len; uint32_t rest[8]; } c;
	uint64_t text = 0, found = 0, at = header + sizeof h;
	_Static_assert(sizeof h == 32 && sizeof s == 72 && sizeof c == 80, "as in mach-o/loader.h");
	if (!a64_copy_in(&h, header, sizeof h) || h.magic != 0xfeedfacf || h.size > 0x8000)
		return 0;
	for (uint32_t i = 0; i < h.ncmds; i++, at += s.size) {
		if (at + 8 > header + sizeof h + h.size || !a64_copy_in(&s, at, 8) || s.size < 8)
			return 0;
		if (s.cmd != 0x19)			/* LC_SEGMENT_64 */
			continue;
		if (s.size < sizeof s || !a64_copy_in(&s, at, sizeof s) || s.nsects > (s.size - sizeof s) / sizeof c)
			return 0;
		if (!strncmp(s.name, "__TEXT", 16))
			text = s.addr;
		for (uint32_t k = 0; k < s.nsects; k++) {
			if (!a64_copy_in(&c, at + sizeof s + k * sizeof c, sizeof c))
				return 0;
			if (!strncmp(c.name, "__all_image_info", 16) && c.len > 32)
				found = c.addr;
		}
	}
	return found ? found - text + header : 0;
}

/* dyld_cache_header in dyld_cache_format.h: magic, sharedRegionStart, dyldInCacheMH and dyldInCacheEntry; the last three are addresses without the slide. */
static void find_next(void)
{
	char magic[8];
	uint64_t start, mh, entry, cache = region_at();
	if (!cache || !a64_copy_in(magic, cache, sizeof magic) || memcmp(magic, "dyld_v1 ", sizeof magic))
		return;
	if (!a64_copy_in(&start, cache + 0xe0, 8) || !a64_copy_in(&mh, cache + 0x78, 8) || !a64_copy_in(&entry, cache + 0x80, 8) || !mh || !entry)
		return;
	mh += cache - start;
	entry += cache - start;
	if (!in_region(mh) || !in_region(entry))
		return;
	g_next_infos = infos_of(mh);
	g_next = entry;
}

void entry_begin(const struct image *dyld)
{
	if (!g_entry_waits)
		return;
	g_dyld = dyld;
	g_infos = infos_of(dyld->header);
	if (!g_infos)
		quit("%s belongs into the app sandbox, but the place where dyld says that libSystem is ready is not known", g_path);
	find_next();		/* now: later the program could change what is read */
}

static bool libsystem_ready(void)
{
	uint8_t b = 0;
	if (!a64_copy_in(&b, g_infos + 25, 1))		/* libSystemInitialized */
		quit("%s belongs into the app sandbox, but the state of dyld %s at %#llx can not be read", g_path, g_dyld ? "from the file" : "in the shared region",
			(unsigned long long)g_infos);
	return b;
}

/* The program has stopped and nothing is done for it yet. */
void entry_look(void)
{
	if (!libsystem_ready())
		return;
	if (g_inherit ? !g_was_in : !g_entered)
		quit("%s belongs into the app sandbox and %s, so it is not run", g_path,
			g_inherit ? "takes it from the program that started it, but this process was not in one with a container" : "its libSystem has not entered it");
	if (!in_sandbox())
		quit("%s belongs into the app sandbox, but the kernel does not confirm that this process is in one, so it is not run", g_path);
	g_entry_waits = false;
}

/* The program's call 381 has returned e. */
void entry_call(const uint64_t a[8], int e)
{
	char policy[8];
	if (!a[1] && !e && a64_copy_in(policy, a[0], sizeof policy) && !memcmp(policy, "Sandbox", 8))
		g_entered = true;
}

/* Code at addr is about to be read for the first time. */
void entry_code(uint64_t addr)
{
	if (g_next && addr == g_next) {		/* dyld changes over */
		if (!g_next_infos)
			quit("%s belongs into the app sandbox, but the state of the shared region's dyld is not found", g_path);
		g_infos = g_next_infos;
		g_dyld = NULL;
		g_next = 0;
	}
	if (in_region(addr) || (g_dyld && addr >= g_dyld->lo && addr < g_dyld->hi))
		return;
	entry_look();
	if (g_entry_waits)
		quit("%s belongs into the app sandbox, but its own code would run before libSystem is ready, so it is not run", g_path);
}
