/* Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * Measuring, off unless asked for (-U, or the measuring build): places the kernel chose for this process which are not on a 16 KiB page, and
 * requests to free or protect memory whose 16 KiB pages hold somebody else's memory too. It only looks; no call and no memory changes.
 *
 * A place can come back in any form (an IOKit answer, a surface's record, a message), so nothing is read from answers: when the size of the
 * address space is another one after a call, the list of mappings is read and compared with the one before. The same is done before each call:
 * what is new there is reported as call 0. That is a64run's own memory, the native libraries', or what another thread's call mapped; the tag says
 * what kind of memory it is. With several threads the call can be the wrong one, but nothing is dropped.
 * One function here is always used: free_end(), by frees and by madvise.
 * Not seen: memory freed and other memory mapped, of the same size together, between two looks; and new memory exactly where the old was. */
#include "run.h"

#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

typedef unsigned long long ull;
#define P16 0x3fffull
#define NMAP 32768
#define NKEY 256
bool g_places = false;

/* A free of [lo, hi), whole 4 KiB pages: where it has to end. The kernel can give this process less than 16 KiB (memory in a message). On an arm64
 * kernel the rest of that 16 KiB block belongs to it, and the program may free it; here nothing is mapped there, and XNU raises a guard exception
 * for a free over a hole. So the unmapped rest of the LAST block is left out, when the block begins in the range and its first part is mapped.
 * An entry the kernel makes up for the rest of a guard object's slot, with no object and no rights, counts as unmapped (host_region, host_darwin.c).
 * Everything else stays as asked: a block with nothing in it, a hole with something mapped behind it, a hole in an earlier block.
 * The result is never above hi: a change by another thread between this look and the free can make it free less, not more. */
uint64_t free_end(uint64_t lo, uint64_t hi)
{
	const uint64_t block = (hi - 1) & ~P16;
	uint64_t end = block, next;
	int prot;
	if (hi <= lo || block < lo || host_region(hi - 4096, &prot))
		return hi;
	while (end < hi && host_region(end, &prot) && (next = host_region_end(end)) > end)
		end = next;
	if (end == block || end >= hi)
		return hi;
	for (uint64_t a = end; a < block + P16; a += 4096)
		if (host_region(a, &prot))
			return hi;
	return end;
}

static struct host_map g_maps[2][NMAP];
static int g_nmap, g_cur;
static uint64_t g_space, g_said;
static bool g_full, g_new;
static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;	/* only tried: a check that is left out is made up for by the next one */
static _Atomic uint64_t g_left_out;

static struct key {
	int nr;				/* system call, or trap below 0 */
	uint32_t id, tag;		/* Mach message; the kernel's tag of the memory */
	uint64_t off, bytes, shared, at, len;	/* off: does not start on 16 KiB; shared: in one 16 KiB page with another mapping, at its start or its end */
} g_key[NKEY];
static struct want {
	int nr;
	uint32_t id;
	uint64_t asked, touch, hole, at, len;	/* hole: a protect that failed, with nothing mapped at the end of its last 16 KiB page */
} g_want[NKEY];
static int g_nkey, g_nwant;

static void line_key(const struct key *k)
{
	say("place: new: %s %d message %u tag %u: %llu start off 16 KiB, %llu share a 16 KiB page, %llu bytes; the last %#llx size %#llx", k->nr < 0 ? "trap" : "call",
		abs(k->nr), k->id, k->tag, (ull)k->off, (ull)k->shared, (ull)k->bytes, (ull)k->at, (ull)k->len);
}

static void line_want(const struct want *w)
{
	say("place: free or protect: %s %d message %u: %llu reach another mapping only when rounded to 16 KiB, %llu as they are, %llu failed over a hole; the last %#llx size %#llx", w->nr < 0 ? "trap" : "call",
		abs(w->nr), w->id, (ull)w->touch, (ull)w->asked, (ull)w->hole, (ull)w->at, (ull)w->len);
}

/* Failed system calls. A call that fails inside a function that then succeeds still leaves its number in errno, and some callers look there (CoreSVG after
 * strtod_l). One entry for each kind of call, error and 8 callers (the inner ones alone would hide who called malloc); the first of a kind is printed with 12 callers, all of them are counted. */
#define NERR 2048
static struct err { int nr, e; uint64_t from[8], n; } g_err[NERR];
static int g_nerr;
static bool g_err_full;
static pthread_mutex_t g_err_mu = PTHREAD_MUTEX_INITIALIZER;	/* waited for: each failure counts */

/* Over a fork this lock is the last one taken: who has it waits for no other. g_mu and the lock in place_end are left out, their owner can wait for a lock of
 * mem.c, which the fork has: a child made while another thread had one of them does not look for new mappings, or not for pages, any more. */
void place_fork_before(void) { pthread_mutex_lock(&g_err_mu); }
void place_fork_after(bool child)
{
	if (child)
		g_err_mu = (pthread_mutex_t)PTHREAD_MUTEX_INITIALIZER;
	else
		pthread_mutex_unlock(&g_err_mu);
}

static bool ranged(int nr) { return nr == 65 || nr == 74 || nr == 75 || nr == 78 || nr == 203 || nr == 204 || nr == 250; }	/* msync, mprotect, madvise, mincore, mlock, munlock, minherit */

void place_error(int nr, int e, const uint64_t a[8])
{
	uint64_t c[12], n = 0;
	int k = 0;
	guest_stack(c, 12);
	pthread_mutex_lock(&g_err_mu);
	while (k < g_nerr && (g_err[k].nr != nr || g_err[k].e != e || memcmp(g_err[k].from, c, sizeof g_err[k].from)))
		k++;
	const bool first = k == g_nerr && k < NERR;
	if (first)
		g_nerr++, g_err[k].nr = nr, g_err[k].e = e, memcpy(g_err[k].from, c, sizeof g_err[k].from);
	if (k < NERR)
		n = ++g_err[k].n;
	else
		g_err_full = true;
	pthread_mutex_unlock(&g_err_mu);
	if (n == 10 || n == 100 || n == 1000 || n == 10000)
		say("place: failed call %d error %d kind %d: %llu times so far", nr, e, k, (ull)n);
	if (first)
		say("place: FAILED call %d error %d (%#llx %#llx %#llx %#llx) kind %d from %#llx %#llx %#llx %#llx %#llx %#llx %#llx %#llx %#llx %#llx %#llx %#llx", nr, e, (ull)a[0], (ull)a[1], (ull)a[2], (ull)a[3], k, (ull)c[0],
			(ull)c[1], (ull)c[2], (ull)c[3], (ull)c[4], (ull)c[5], (ull)c[6], (ull)c[7], (ull)c[8], (ull)c[9], (ull)c[10], (ull)c[11]);
	if (!first || !ranged(nr) || !a[1] || a[0] + a[1] < a[0] || a[0] + a[1] > UINT64_MAX - 2 * P16)
		return;
	const uint64_t end = (a[0] + a[1] + P16) & ~P16;	/* as an arm64 kernel sees the range; looked at now, after the call */
	uint64_t at = a[0] & ~P16;
	for (int i = 0; i < 12 && at < end; i++) {
		char b[200];
		const uint64_t next = host_describe(at, b, sizeof b);
		say("place:   kind %d, in its range from %#llx to %#llx: %s", k, (ull)at, (ull)next, b);
		if (next <= at)
			break;
		at = next;
	}
}

/* This process's own pages: the program's, and a64run's with the native libraries' by range. Neighbours of the same kind can be one mapping for the kernel;
 * then the first page says whose it is. */
static void pages(void)
{
	static struct host_page p[NMAP];
	const int n = host_pages(p, NMAP);
	uint64_t theirs = 0, ours = 0, small = 0;
	int more = 0;
	for (int i = 0; i < n; i++) {
		if (guest_memory(p[i].lo)) {
			theirs += p[i].dirty;
			continue;
		}
		ours += p[i].dirty;
		if (p[i].dirty >= 16)
			say("place: pages: %u at %#llx size %#llx tag %u", p[i].dirty, (ull)p[i].lo, (ull)(p[i].hi - p[i].lo), p[i].tag);
		else
			small += p[i].dirty, more++;
	}
	say("place: pages: the program's %llu, a64run's with the native libraries' %llu (of them %llu in %d small ranges)%s", (ull)theirs, (ull)ours, (ull)small, more, n == NMAP ? ", THE LIST WAS FULL" : "");
}

void place_end(void)
{
	static pthread_mutex_t one = PTHREAD_MUTEX_INITIALIZER;
	if (!pthread_mutex_trylock(&one)) {
		pages();
		pthread_mutex_unlock(&one);
	}
	for (int i = 0; i < g_nerr; i++)
		if (g_err[i].n > 1)
			say("place: failed call %d error %d kind %d: %llu times", g_err[i].nr, g_err[i].e, i, (ull)g_err[i].n);
	if (g_err_full)
		say("place: failed calls: THE LIST WAS FULL");
	for (int i = 0; i < g_nkey; i++)
		line_key(&g_key[i]);
	for (int i = 0; i < g_nwant; i++)
		line_want(&g_want[i]);
	say("place: %s, started by %s: %d kinds of new mappings, %d kinds of requests, %d mappings now, %llu checks left out%s", g_path ? g_path : "?", g_started ? "the kernel" : "hand", g_nkey, g_nwant, g_nmap, (ull)g_left_out, g_full ? ", A LIST WAS FULL" : "");
}

/* [lo, hi) is new. Its neighbours are looked for in the list m of what is there now. */
static void found(const struct host_map *m, int n, int i, uint64_t lo, uint64_t hi, int nr, uint32_t id)
{
	const uint64_t low = lo & ~P16, high = (hi + P16) & ~P16;
	const bool off = lo != low, below = off && (m[i].lo < lo || (i && m[i - 1].hi > low)), above = hi != high && (m[i].hi > hi || (i + 1 < n && m[i + 1].lo < high));
	int k = 0;
	if (!off && !above)
		return;
	while (k < g_nkey && (g_key[k].nr != nr || g_key[k].id != id || g_key[k].tag != m[i].tag))
		k++;
	if (k == NKEY) {
		g_full = true;
		return;
	}
	const bool first = k == g_nkey;
	if (first)
		g_key[g_nkey++] = (struct key){ .nr = nr, .id = id, .tag = m[i].tag };
	g_key[k].off += off;
	g_key[k].bytes += hi - lo;
	g_key[k].shared += below || above;
	g_key[k].at = lo;
	g_key[k].len = hi - lo;
	g_new = true;
	if (first)
		line_key(&g_key[k]);
}

static void look(bool tell, int nr, uint32_t id)
{
	const uint64_t s = host_space();
	if (s == g_space && g_nmap)
		return;
	const struct host_map *was = g_maps[g_cur];
	struct host_map *m = g_maps[!g_cur];
	const int n = host_maps(m, NMAP);
	if (n == NMAP)
		g_full = true;
	for (int i = 0, j = 0; tell && i < n; i++) {
		uint64_t at = m[i].lo;
		while (j < g_nmap && was[j].hi <= at)
			j++;
		for (int k = j; at < m[i].hi; k++) {
			const bool any = k < g_nmap && was[k].lo < m[i].hi;
			const uint64_t end = any ? was[k].lo : m[i].hi;
			if (at < end)
				found(m, n, i, at, end, nr, id);
			if (!any)
				break;
			at = was[k].hi;
		}
	}
	g_cur = !g_cur;
	g_nmap = n;
	g_space = s;
}

void place_before(void)
{
	if (pthread_mutex_trylock(&g_mu)) {
		g_left_out++;
		return;
	}
	look(g_nmap > 0, 0, 0);	/* the first list has nothing before it */
	pthread_mutex_unlock(&g_mu);
}

void place_after(int nr, uint32_t id)
{
	if (pthread_mutex_trylock(&g_mu)) {
		g_left_out++;
		return;
	}
	look(true, nr, id);
	g_new |= g_nmap && !g_said;
	const uint64_t now = host_counter() / host_counter_hz();
	if (g_new && now >= g_said + 10) {	/* a program that is killed has no end */
		place_end();
		g_new = false;
		g_said = now;
	}
	pthread_mutex_unlock(&g_mu);
}

static struct want *want(int nr, uint32_t id, bool *first)
{
	int k = 0;
	while (k < g_nwant && (g_want[k].nr != nr || g_want[k].id != id))
		k++;
	if (k == NKEY) {
		g_full = true;
		return NULL;
	}
	*first = k == g_nwant;
	if (*first)
		g_want[g_nwant++] = (struct want){ .nr = nr, .id = id };
	g_new = true;
	return &g_want[k];
}

/* The last requests, for the time after a deadly signal: a fixed list, written without a lock. A line that two threads write at once can be wrong;
 * seq is written last and says which request the line belongs to. */
#define NLAST 8192
static struct last { _Atomic uint64_t seq; int nr; uint32_t id; uint64_t at, len, to, n, from[4]; } g_last[NLAST];
static _Atomic uint64_t g_seq;

/* A free of [to, to + n) is about to be made: is all of it mapped? XNU raises a guard exception for a hole, and it is deadly for Apple's programs
 * (vm_map.c, kGUARD_EXC_DEALLOC_GAP). asked says whether the hole lies in what the program asked for, or only in what a64run added. */
static void place_hole(int nr, uint32_t id, uint64_t at, uint64_t len, uint64_t to, uint64_t n)
{
	const uint64_t end = to + n;
	uint64_t a = to, z, c[4];
	int prot;
	if (end < to || end > UINT64_MAX - P16)
		return;
	while (a < end && host_region(a, &prot) && (z = host_region_end(a)) > a)
		a = z;
	if (a >= end)
		return;
	for (z = a + 4096; z < end && z - a < 16 << 20 && !host_region(z, &prot); z += 4096)
		;
	guest_callers(c);
	say("place: HOLE in a free: %s %d message %u: asked %#llx size %#llx, passed on %#llx size %#llx, nothing mapped from %#llx to %s%#llx, %s, from %#llx %#llx %#llx %#llx; pid %d", nr < 0 ? "trap" : "call",
		abs(nr), id, (ull)at, (ull)len, (ull)to, (ull)n, (ull)a, z - a < 16 << 20 ? "" : "at least ", (ull)z, a < at + len && z > at ? "in what was asked" : "only in what a64run added", (ull)c[0], (ull)c[1], (ull)c[2], (ull)c[3], (int)getpid());
}

/* free_end() has left out [end, hi) of a free or an advice */
void place_short(uint64_t k, int nr, uint32_t id, uint64_t at, uint64_t len, uint64_t lo, uint64_t end, uint64_t hi)
{
	uint64_t c[4];
	if (k > 200 && k % 100) /* the k-th */
		return;
	guest_callers(c);
	say("place: REPAIRED %s: %s %d message %u: asked %#llx size %#llx, passed on %#llx size %#llx, left out %#llx to %#llx, from %#llx %#llx %#llx %#llx; pid %d, repaired so far %llu", nr == 75 ? "madvise" : "free", nr < 0 ? "trap" : "call",
		abs(nr), id, (ull)at, (ull)len, (ull)lo, (ull)(end - lo), (ull)end, (ull)hi, (ull)c[0], (ull)c[1], (ull)c[2], (ull)c[3], (int)getpid(), (ull)k);
}

/* Before the program's first instruction: a file without this line has lost its output. */
void place_on(uint64_t program, uint64_t cache)
{
	say("place: on, pid %d, %s, started by %s, program at %#llx, shared cache at %#llx", (int)getpid(), g_path ? g_path : "?", g_started ? "the kernel" : "hand", (ull)program, (ull)cache);
}

void place_note(int nr, uint32_t id, uint64_t at, uint64_t len, uint64_t to, uint64_t n)
{
	if (nr == 73 || nr == -12 || id == 4801 || id == 3802)	/* munmap; the trap; mach_vm_deallocate; vm_deallocate */
		place_hole(nr, id, at, len, to, n);
	const uint64_t s = ++g_seq;
	struct last *l = &g_last[s % NLAST];
	l->seq = 0;
	l->nr = nr, l->id = id, l->at = at, l->len = len, l->to = to, l->n = n;
	guest_callers(l->from);
	l->seq = s;
}

void place_last(uint64_t far)
{
	const uint64_t page = far & ~P16, now = g_seq;
	int said = 0;
	for (uint64_t s = now; s && now - s < NLAST && said < 8; s--) {
		const struct last *l = &g_last[s % NLAST];
		if (l->seq != s || l->to > page + P16 || l->to + l->n <= page)
			continue;
		said++;
		say("place: %llu requests before the end: %s %d message %u: asked %#llx size %#llx, passed on %#llx size %#llx, from %#llx %#llx %#llx %#llx", (ull)(now - s), l->nr < 0 ? "trap" : "call",
			abs(l->nr), l->id, (ull)l->at, (ull)l->len, (ull)l->to, (ull)l->n, (ull)l->from[0], (ull)l->from[1], (ull)l->from[2], (ull)l->from[3]);
	}
	say("place: %d of the last %llu requests to free or protect touched the 16 KiB page at %#llx", said, (ull)(now < NLAST ? now : NLAST), (ull)page);
}

/* A protect of [at, at + len) failed with "nothing there". An arm64 kernel has no hole behind the last 4 KiB of a mapping. */
void place_failed(int nr, uint32_t id, uint64_t at, uint64_t len)
{
	const uint64_t hi = (at + len + 0xfff) & ~0xfffull, page = (hi - 1) & ~P16;
	bool first, there = false;
	int prot;
	if (!len || hi <= at || host_region(hi - 4096, &prot))
		return;
	for (uint64_t a = page; a < hi - 4096; a += 4096)
		there |= host_region(a, &prot);
	if (!there)
		return;
	if (pthread_mutex_trylock(&g_mu)) {
		g_left_out++;
		return;
	}
	struct want *w = want(nr, id, &first);
	if (w) {
		w->hole++;
		w->at = at;
		w->len = len;
		if (first)
			line_want(w);
	}
	pthread_mutex_unlock(&g_mu);
}

/* A request for [at, at + len), before it is made. own: that end's 16 KiB page is wholly the program's (mem.c). */
void place_request(int nr, uint32_t id, uint64_t at, uint64_t len, const bool own[2])
{
	const uint64_t lo = at & ~0xfffull, hi = (at + len + 0xfff) & ~0xfffull, page[2] = { at & ~P16, (at + len - 1) & ~P16 };
	bool asked = false, touch = false, first;
	if (!len || hi <= lo)
		return;
	if (pthread_mutex_trylock(&g_mu)) {
		g_left_out++;
		return;
	}
	for (int e = 0; e < 2; e++) {
		if (own[e] || (e && page[1] == page[0]))
			continue;
		int in = 0, prot;
		for (uint64_t a = page[e], end; a < page[e] + P16 + 1; a = end) {
			end = host_region(a, &prot) ? host_region_end(a) : 0;
			if (end <= a) {		/* nothing there */
				end = a + 4096;
				continue;
			}
			if (a < hi && end > lo)
				in++;
			else
				touch = true;
		}
		asked |= in > 1;
	}
	/* Memory the kernel placed off a 16 KiB page, given back with a length the program rounded to 16 KiB itself: that reaches the next mapping,
	 * also one that is wholly the program's own. */
	int prot;
	if ((lo & P16) && host_region(lo, &prot) && host_region_end(lo) < hi && host_region(hi - 4096, &prot))
		asked = true;
	struct want *w = asked || touch ? want(nr, id, &first) : NULL;
	if (w) {
		w->asked += asked;
		w->touch += touch && !asked;
		w->at = at;
		w->len = len;
		if (first)
			line_want(w);
	}
	pthread_mutex_unlock(&g_mu);
}
