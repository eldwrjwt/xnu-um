/* Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * -R: the arm64 shared cache lies in the kernel's second shared region, one for all arm64 programs (um_a64sr.h). The program's own calls 294 and
 * 536 go there, and every error comes back to it unchanged. Without -R, or with a kernel that has it switched off, dyld gets a private cache as before. */
#include "run.h"
#include "um_a64sr.h"

#include <pthread.h>
#include <stddef.h>
#include <string.h>
#include <unistd.h>

bool g_region;
static bool g_in;		/* ENTER worked and nobody has left */
static uint64_t g_keys[4];	/* IA low, high; DA low, high */
static bool g_signs;
/* What exec says. By hand: the larger one until ENTER, then what the kernel has taken of it. */
static uint64_t g_size = UM_A64SR_SIZE27;
static char g_program[1024];	/* and where it lies: for hints */
static uint64_t g_slice;
static uint64_t g_at;		/* where the cache starts, once the kernel has said it */
static bool g_listed;		/* the kernel's list was taken */
static const struct um_a64_who *g_told;	/* what exec has told us; NULL: started by hand */
static _Atomic bool g_asks;	/* the program has made its own call 536: what exec said about the region may be old, the kernel is asked */
static pthread_mutex_t g_list_lock = PTHREAD_MUTEX_INITIALIZER;

static int ask(uint32_t action, int fd, uint64_t slice, const uint64_t a[4], struct um_a64sr_rep *rep)
{
	struct um_a64sr_req q = { .version = UM_A64SR_VERSION, .action = action, .fd = fd, .slice = slice };
	if (a) {
		q.files_count = (uint32_t)a[0];
		q.files = a[1];
		q.mappings_count = (uint32_t)a[2];
		q.mappings = a[3];
	}
	memset(rep, 0, sizeof *rep);
	int e = host_region_call(&q, sizeof q, rep, sizeof *rep);
	if (!e && (rep->version != UM_A64SR_VERSION || rep->nmap > UM_A64SR_MAPS))
		quit("the kernel's answer about the shared region has version %u and %u mappings", rep->version, rep->nmap);
	if (g_check)
		say("check: shared region: request %u: error %d, %u mappings, start %#llx, signed %u", action, e, rep->nmap, (unsigned long long)rep->start, rep->signs);
	return e;
}

static void keep_free(void)
{
	int e = host_claim(UM_A64SR_BASE, g_size);
	if (e)
		quit("the shared cache's addresses can not be kept free again (error %d)", e);
}

/* The program's signature is registered and nothing of the program is mapped yet. */
void region_enter(int fd, uint64_t slice, bool arm64e)
{
	static struct um_a64sr_rep rep;
	if (!g_region)
		return;
	int e = host_unmap(UM_A64SR_BASE, g_size);	/* arm_setup keeps exactly this range */
	if (e)
		quit("the shared cache's addresses do not become free (error %d)", e);
	e = ask(UM_A64SR_ENTER, fd, slice, NULL, &rep);
	if (e == 45 || e == 2) {	/* ENOTSUP: switched off; ENOENT: a kernel without it */
		keep_free();
		return;
	}
	if (e)
		quit("the kernel refused the shared region for arm64 programs: machdep.um.a64sr, ENTER, error %d", e);
	if ((rep.signs != 0) != signs_pointers(arm64e))	/* one region for all: its form and this program's must be the same */
		quit("the pointers in the kernel's shared region are %s, but this program runs with pointer signing %s", rep.signs ? "signed" : "plain",
			rep.signs ? "off" : "on (-K)");
	/* Nobody tells the size here. What lies behind 6 GiB is the kernel's, or it stays empty and is not the region's. Nothing else runs yet. */
	e = host_claim(UM_A64SR_BASE + UM_A64SR_SIZE, UM_A64SR_SIZE27 - UM_A64SR_SIZE);
	if (e && e != G_ENOMEM)
		quit("the addresses behind the shared region can not be kept free (error %d)", e);
	if (!e)
		g_size = UM_A64SR_SIZE;
	if (g_check)
		say("check: the shared region has %#llx bytes", (unsigned long long)g_size);
	g_in = true;
	g_signs = rep.signs;
	region_program(fd, slice);
	memcpy(g_keys, rep.ia, 16);
	memcpy(g_keys + 2, rep.da, 16);
}

void region_program(int fd, uint64_t slice)
{
	g_slice = slice;
	if (hint_wanted() && !host_fd_path(fd, g_program))
		g_program[0] = 0;
}

bool region_in(void) { return g_in; }
uint64_t region_at(void) { return g_in ? g_at : 0; }
uint64_t region_size(void) { return g_size; }

const struct um_a64_who *region_who(char **apple)
{
	static struct um_a64_who who;
	int e;
	if (!host_exec_told(apple)) {
		struct um_a64sr_req q = { .version = UM_A64SR_VERSION, .action = UM_A64SR_WHO, .fd = -1 };
		struct um_a64sr_rep rep = { 0 };
		e = host_region_call(&q, sizeof q, &rep, sizeof rep);
		if (e == G_EINVAL || e == 45 || e == 2)		/* started by hand; switched off (ENOTSUP); a kernel without it (ENOENT) */
			return NULL;
		if (e)
			quit("the kernel does not say how this process was started: machdep.um.a64sr, WHO, error %d", e);
		quit("the kernel has started this program through a64run but does not hand over what a64run must know: it is older than this a64run");
	}
	memcpy(&who, (const void *)UM_A64_WHO, sizeof who);	/* once: later the program could put something else there */
	const size_t least = offsetof(struct um_a64_who, app_sandbox);	/* what follows is newer; what the kernel does not have is 0 */
	if (who.version != UM_A64_WHO_VERSION || who.size < least)
		quit("the kernel's page about the start has version %u and %u bytes, not %u and at least %zu", who.version, who.size, UM_A64_WHO_VERSION, least);
	if (who.size < sizeof who)
		memset((char *)&who + who.size, 0, sizeof who - who.size);
	g_size = who.size >= offsetof(struct um_a64_who, sr_size) + sizeof who.sr_size ? who.sr_size : UM_A64SR_SIZE;
	if (g_size != UM_A64SR_SIZE && g_size != UM_A64SR_SIZE27)
		quit("the kernel's page about the start gives the shared region %#llx bytes", (unsigned long long)g_size);
	if (!who.program.header || !who.dyld.header || who.sr_in > 1 || who.sr_nmap > UM_A64SR_MAPS || (who.sr_in && (!who.sr_start || !who.sr_nmap)))
		quit("the kernel's page about the start is not complete");
	if (who.sr_signs)
		quit("the pointers in the kernel's shared region are signed, but this program runs with pointer signing off");
	e = host_protect(UM_A64_WHO, UM_A64_WHO_SIZE, 0);	/* nothing lies there on arm64 */
	if (e)
		quit("the kernel's page about the start can not be hidden (error %d)", e);
	/* Exec gives the region only when it is filled. Without it the program takes a private cache, and nothing of ours may land there. */
	g_region = g_in = who.sr_in;
	g_at = who.sr_start;	/* region_at() says 0 when we are not in it */
	if (!g_in)
		keep_free();
	return g_told = &who;
}

void region_keys(struct a64_pac_keys *k)
{
	if (g_in && g_signs) {
		memcpy(k->k[A64_IA], g_keys, 16);
		memcpy(k->k[A64_DA], g_keys + 2, 16);
	}
}

/* shared_region_check_np. A null pointer takes the view away. */
static int check(uint64_t out, bool list_only)
{
	struct um_a64sr_rep rep;
	if (!g_in)
		return out ? G_EINVAL : 0;
	int e;
	if (out && g_told && !g_asks) {
		e = 0;
		rep.start = g_told->sr_start;
		rep.nmap = g_told->sr_nmap;
		memcpy(rep.map, g_told->sr_map, sizeof rep.map);
	} else {
		e = ask(out ? UM_A64SR_CHECK : UM_A64SR_LEAVE, -1, 0, NULL, &rep);
		if (out && e == G_EPERM)	/* our question, not the program's, is refused in a sandbox. The program sees what call 294 gives when no region can be used */
			e = G_EINVAL;
	}
	if (e)
		return e;
	if (!out) {
		mem_region(UM_A64SR_BASE, UM_A64SR_BASE + g_size, false);
		g_in = false;
		keep_free();		/* for the program's private cache: nothing of ours may land there */
		return 0;
	}
	/* Once: the list never changes, other threads may be running there, and what the program has mapped over it since stays out. */
	uint64_t first = ~0ull, last = 0;
	pthread_mutex_lock(&g_list_lock);
	for (uint32_t i = 0; i < rep.nmap && !g_listed; i++) {	/* only what the kernel's checks passed as code is translated */
		uint64_t lo = rep.map[i].addr, n = rep.map[i].size;
		if (lo < UM_A64SR_BASE || lo - UM_A64SR_BASE > g_size || n > UM_A64SR_BASE + g_size - lo || ((lo | n) & (GPAGE - 1)))
			quit("the kernel's list of the shared region has a mapping at %#llx, %#llx bytes", (unsigned long long)lo, (unsigned long long)n);
		if ((rep.map[i].prot & G_PROT_EXEC) && (rep.map[i].prot & G_PROT_WRITE))
			quit("the shared region has code that can be written at %#llx", (unsigned long long)lo);
		if (n && (rep.map[i].prot & G_PROT_EXEC)) {
			mem_region(lo, lo + n, true);
			first = lo < first ? lo : first;
			last = lo + n > last ? lo + n : last;
		}
	}
	if (first < last)
		save_region(rep.start, first, last, g_program[0] ? g_program : NULL, g_slice);
	g_listed = true;
	g_at = rep.start;
	pthread_mutex_unlock(&g_list_lock);
	return list_only || a64_copy_out(out, &rep.start, 8) ? 0 : G_EFAULT;
}

int region_check(uint64_t out) { return check(out, false); }
int region_list(void) { return check(1, true); }

/* shared_region_map_and_slide_2_np. dyld asks again with 294 afterwards, whatever this returns, and gets the list then. */
int region_map(const uint64_t a[4])
{
	struct um_a64sr_rep rep;
	g_asks = true;
	return ask(UM_A64SR_MAP, -1, 0, a, &rep);
}
