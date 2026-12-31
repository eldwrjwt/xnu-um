/* Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * Guest mappings: 16 KiB rules over a 4 KiB kernel, the list of ranges the guest may run code from, and the rule which
 * code that may be: only file pages inside what XNU accepted and covers with the file's signature. */
#define _GNU_SOURCE	/* for the fair lock below */
#include "run.h"

#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#ifdef PTHREAD_RWLOCK_WRITER_NONRECURSIVE_INITIALIZER_NP	/* glibc lets readers pass a waiting writer otherwise: a fork then waits for seconds */
#define FAIR PTHREAD_RWLOCK_WRITER_NONRECURSIVE_INITIALIZER_NP	/* no thread may enter twice */
#elif defined __linux__
#error "no fair lock"
#else
#define FAIR PTHREAD_RWLOCK_INITIALIZER
#endif
static pthread_rwlock_t g_busy = FAIR;

void mem_enter(void) { pthread_rwlock_rdlock(&g_busy); }
void mem_leave(void)
{
	pthread_rwlock_unlock(&g_busy);
	save_left();
}

struct range { uint64_t lo, hi; };
static pthread_rwlock_t g_lock = PTHREAD_RWLOCK_INITIALIZER;
struct set { struct range *r; size_t n, cap; };	/* sorted, not overlapping */
static struct set g_code;
/* Memory the kernel gave as MAP_JIT, with whatever rights it has now. Only with -G. Code there has no signature: the program made it. */
static struct set g_made;
/* -R: code of the shared region. The kernel's list gives the right, the mapping itself has none to execute: nothing here runs it directly. */
static struct set g_regcode;
/* The 16 KiB pages a64run mapped for the program, whole ones only. Nothing else can lie in one of them. What is mapped and not here was placed
 * by the kernel itself (memory that came with a message), on 4 KiB pages, and its neighbours may be somebody else's. */
static struct set g_own;
#define g_exec g_code.r
#define g_n g_code.n

static void put(struct set *s, size_t i, uint64_t lo, uint64_t hi)
{
	if (s->n == s->cap) {
		s->cap = s->cap ? s->cap * 2 : 64;
		s->r = realloc(s->r, s->cap * sizeof *s->r);
		if (!s->r)
			quit("out of memory");
	}
	memmove(s->r + i + 1, s->r + i, (s->n - i) * sizeof *s->r);
	s->r[i] = (struct range){ lo, hi };
	s->n++;
}

/* Takes [lo, hi) out and, if asked, puts it in again as one range. True: some of it was in. */
static bool replace(struct set *s, uint64_t lo, uint64_t hi, bool in)
{
	bool was = false;
	size_t i = 0;
	while (i < s->n && s->r[i].hi <= lo)
		i++;
	while (i < s->n && s->r[i].lo < hi) {
		struct range r = s->r[i];
		was = true;
		memmove(s->r + i, s->r + i + 1, (s->n - i - 1) * sizeof *s->r);
		s->n--;
		if (r.lo < lo)
			put(s, i++, r.lo, lo);
		if (r.hi > hi)
			put(s, i, hi, r.hi);
	}
	if (in)
		put(s, i, lo, hi);
	return was;
}

static bool in_set(const struct set *s, uint64_t lo, uint64_t hi, bool all)	/* all of it, or any of it; g_lock is held */
{
	bool any = false;
	uint64_t at = lo;
	for (size_t i = 0; i < s->n; i++) {
		if (s->r[i].lo < hi && s->r[i].hi > lo)
			any = true;
		if (s->r[i].lo <= at && at < s->r[i].hi)
			at = s->r[i].hi;
	}
	return all ? at >= hi : any;
}

static bool is_made(uint64_t lo, uint64_t hi, bool all)
{
	pthread_rwlock_rdlock(&g_lock);
	bool yes = in_set(&g_made, lo, hi, all);
	pthread_rwlock_unlock(&g_lock);
	return yes;
}

/* The kernel can take memory away without a call we see (reclamation buffer, out-of-line memory in a message) and use the place again. So
 * before code of a page is translated for the first time, the kernel is asked what the page is now. Pages already asked for are kept
 * here until the list of code changes. Code translated before such a hidden change keeps running: known limit. */
static _Atomic uint64_t g_asked[4096];
_Atomic uint64_t g_pages_asked;
/* SHA-256 of pages that saved translations were compared with, for the next unit of the same page. A sum counts exactly as long as an answer in g_asked:
 * list is that of g_list, which changes where g_asked is emptied. A write to the file, or through another mapping, is not seen, as for code translated here. */
static struct { uint64_t page, list; uint8_t sum[32]; } g_sums[4096];
static uint64_t g_list = 1;
static uint64_t g_every[1 << 16];	/* the first of them, only with -c */

/* [lo, hi) becomes executable or not. Returns true when some of it was executable before. */
static bool set_exec(uint64_t lo, uint64_t hi, bool exec)
{
	pthread_rwlock_wrlock(&g_lock);
	bool was = replace(&g_code, lo, hi, exec);
	if (was || exec) {
		for (size_t k = 0; k < sizeof g_asked / sizeof *g_asked; k++)
			g_asked[k] = 0;
		g_list++;
	}
	pthread_rwlock_unlock(&g_lock);
	return was;
}

static bool page_now(uint64_t page, bool must)	/* must: end the process instead of false */
{
	int prot = 0;
	if (g_jit || g_asked[page >> 12 & 4095] == page)
		return true;
	if (g_regcode.n && in_set(&g_regcode, page, page + 4096, true)) {
		if (!host_region_inner(page, &prot) || (prot & (1 | G_PROT_WRITE)) != 1) {
			if (!must)
				return false;
			quit("the page at %#llx is code of the shared region, but the kernel now has something else there or gives it protection %d, so it is not run", (unsigned long long)page, prot);
		}
	} else if (!host_region(page, &prot) || !(prot & G_PROT_EXEC) || ((prot & G_PROT_WRITE) && !in_set(&g_made, page, page + 4096, true))) {
		if (!must)
			return false;
		quit("the page at %#llx was mapped as code, but the kernel now has it with protection %d, so it is not run", (unsigned long long)page, prot);
	}
	g_asked[page >> 12 & 4095] = page;
	const uint64_t n = ++g_pages_asked;
	if (g_check && n <= sizeof g_every / sizeof *g_every)
		g_every[n - 1] = page;
	if (n == 1 && g_check)
		say("check: before its first translation: the page at %#llx is still code, protection %d", (unsigned long long)page, prot);
	return true;
}

static int by_page(const void *a, const void *b)
{
	const uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
	return (x > y) - (x < y);
}

/* A page is asked about again when the list of code has changed since, or when another page has taken its place in g_asked. */
void mem_say_pages(void)
{
	const uint64_t all = g_pages_asked, room = sizeof g_every / sizeof *g_every, n = all < room ? all : room;
	uint64_t *s = malloc(n * 8 + 8), different = 0;
	if (s) {
		memcpy(s, g_every, n * 8);
		qsort(s, n, 8, by_page);
		for (uint64_t i = 0; i < n; i++)
			different += !i || s[i] != s[i - 1];
		free(s);
	}
	say("check: pages the kernel was asked about before their first translation: %llu, %llu different ones", (unsigned long long)all, (unsigned long long)different);
}

static void still_code(uint64_t a) { page_now(a & ~0xfffull, true); }

bool mem_page_ok(uint64_t page)
{
	if (g_entry_waits)	/* entry_code is asked for each block that is translated; a block from a file can be entered by a link, so until then none is used */
		return false;
	pthread_rwlock_rdlock(&g_lock);
	bool yes = in_set(&g_code, page, page + 4096, true) && !in_set(&g_made, page, page + 4096, false) && page_now(page, false);
	pthread_rwlock_unlock(&g_lock);
	return yes;
}

/* After mem_page_ok said yes. False: not known; then read the page, and give its sum to mem_sum_keep with the same *list. */
bool mem_sum_known(uint64_t page, uint8_t sum[32], uint64_t *list)
{
	pthread_rwlock_rdlock(&g_lock);
	const uint64_t k = page >> 12 & 4095;
	const bool yes = g_sums[k].page == page && g_sums[k].list == g_list;
	if (yes)
		memcpy(sum, g_sums[k].sum, 32);
	*list = g_list;
	pthread_rwlock_unlock(&g_lock);
	return yes;
}

/* Not kept if the list of code changed since *list was taken: the page was perhaps read before that. */
void mem_sum_keep(uint64_t page, const uint8_t sum[32], uint64_t list)
{
	pthread_rwlock_wrlock(&g_lock);
	const uint64_t k = page >> 12 & 4095;
	if (list == g_list) {
		g_sums[k].page = page;
		g_sums[k].list = list;
		memcpy(g_sums[k].sum, sum, 32);
	}
	pthread_rwlock_unlock(&g_lock);
}

bool mem_may_exec(uint64_t a)
{
	bool yes = false;
	if (g_entry_waits)
		entry_code(a);
	pthread_rwlock_rdlock(&g_lock);
	size_t lo = 0, hi = g_n;
	while (lo < hi) {
		size_t m = (lo + hi) / 2;
		if (g_exec[m].hi <= a)
			lo = m + 1;
		else
			hi = m;
	}
	yes = lo < g_n && g_exec[lo].lo <= a && a + 4 <= g_exec[lo].hi;
	if (yes)
		still_code(a);
	pthread_rwlock_unlock(&g_lock);
	return yes;
}

/* The rights of [lo, hi) changed: translations made from old code there must go. */
static void changed(uint64_t lo, uint64_t hi, bool exec)
{
	int prot = 0;
	if (exec && g_made.n && is_made(lo, hi, false))		/* what the kernel really gave, not what was asked for */
		exec = host_region(lo, &prot) && (prot & G_PROT_EXEC);
	if (set_exec(lo, hi, exec)) {
		save_leaving(lo, hi);
		a64_invalidate(lo, hi - lo);
		save_gone(lo, hi);
	}
}

static bool is_code(uint64_t lo, uint64_t hi, bool all);

static void own(uint64_t lo, uint64_t hi, bool in)
{
	if (in)
		hi &= ~(GPAGE - 1);	/* a small object can end inside its last page */
	if (lo >= hi)
		return;
	pthread_rwlock_wrlock(&g_lock);
	replace(&g_own, lo, hi, false);
	if (in) {	/* joined with its neighbours: the list stays short */
		size_t i = 0;
		while (i < g_own.n && g_own.r[i].hi < lo)
			i++;
		while (i < g_own.n && g_own.r[i].lo <= hi) {
			if (g_own.r[i].lo < lo)
				lo = g_own.r[i].lo;
			if (g_own.r[i].hi > hi)
				hi = g_own.r[i].hi;
			memmove(g_own.r + i, g_own.r + i + 1, (g_own.n - i - 1) * sizeof *g_own.r);
			g_own.n--;
		}
		put(&g_own, i, lo, hi);
	}
	pthread_rwlock_unlock(&g_lock);
}

/* What a request for [at, at + len) means: whole 16 KiB pages where the program has its own, else whole 4 KiB pages. len is not 0. */
static void span(uint64_t at, uint64_t len, uint64_t *lo, uint64_t *hi)
{
	uint64_t first = at & ~(GPAGE - 1), last = (at + len - 1) & ~(GPAGE - 1);
	*lo = at & ~0xfffull;
	*hi = (at + len + 0xfff) & ~0xfffull;
	pthread_rwlock_rdlock(&g_lock);
	if (in_set(&g_own, first, first + GPAGE, true))
		*lo = first;
	if (in_set(&g_own, last, last + GPAGE, true))
		*hi = last + GPAGE;
	pthread_rwlock_unlock(&g_lock);
}

bool mem_owns(uint64_t a)
{
	a &= ~(GPAGE - 1);
	pthread_rwlock_rdlock(&g_lock);
	const bool yes = in_set(&g_own, a, a + GPAGE, true);
	pthread_rwlock_unlock(&g_lock);
	return yes;
}

static void request(int nr, uint32_t id, uint64_t at, uint64_t len)	/* measuring (place.c); before the call is made */
{
	bool mine[2];
	if (!len || at + len < at || at + len > UINT64_MAX - GPAGE)
		return;
	const uint64_t first = at & ~(GPAGE - 1), last = (at + len - 1) & ~(GPAGE - 1);
	pthread_rwlock_rdlock(&g_lock);
	mine[0] = in_set(&g_own, first, first + GPAGE, true);
	mine[1] = in_set(&g_own, last, last + GPAGE, true);
	pthread_rwlock_unlock(&g_lock);
	place_request(nr, id, at, len, mine);
}

static _Atomic uint64_t g_shortened;
uint64_t mem_shortened(void) { return g_shortened; }

/* How much of [lo, lo + n) a free passes on: free_end() in place.c. Asked once, before the lists change; lists and call then use the answer.
 * Asked also when the list says that the last block is all the program's own: the kernel can have put other memory there since, on a way that is not
 * seen here, and the kernel's guard ends a program that frees over a hole. Such a block is taken off the list. */
static bool stale(uint64_t last)
{
	pthread_rwlock_rdlock(&g_lock);
	const bool mine = in_set(&g_own, last, last + GPAGE, true);
	pthread_rwlock_unlock(&g_lock);
	if (mine)
		own(last, last + GPAGE, false);
	return mine;
}

static uint64_t free_size(int nr, uint32_t id, uint64_t at, uint64_t len, uint64_t lo, uint64_t n)
{
	if (!n || lo + n < lo)
		return n;	/* the kernel answers it */
	const uint64_t end = free_end(lo, lo + n);
	if (end != lo + n) {
		const uint64_t k = ++g_shortened;
		if (stale((lo + n - 1) & ~(GPAGE - 1)) && g_places)
			say("place: STALE: the list had the block at %#llx as the program's own", (unsigned long long)((lo + n - 1) & ~(GPAGE - 1)));
		if (g_places)
			place_short(k, nr, id, at, len, lo, end, lo + n);
	}
	if (g_places)
		place_note(nr, id, at, len, lo, end - lo);
	return end - lo;
}

static _Atomic uint64_t g_advised;
uint64_t mem_advised(void) { return g_advised; }

/* The same for madvise, where XNU answers EINVAL for a hole: what an arm64 kernel has in the whole block is here only its first part. free_end() says
 * what may be left out; a wholly unmapped block and every other hole stay in the request. The kernel gets the program's own start and at most its
 * length, also when another thread changes the memory between this look and the call. */
uint64_t mem_advice(uint64_t at, uint64_t len)
{
	const uint64_t lo = at & ~0xfffull, hi = (at + len + 0xfff) & ~0xfffull;
	if (!len || at + len < at || hi <= lo)
		return len;	/* the kernel answers it */
	const uint64_t end = free_end(lo, hi);
	if (end >= at + len || end <= at)
		return len;
	const uint64_t k = ++g_advised;
	if (g_places)
		place_short(k, 75, 0, at, len, at, end, hi);
	return end - at;
}

/* A free takes its pages off the list first. When a signal comes before the call is made, the program sends it again and must get the same
 * answer from span(): only the first and the last page matter there. */
struct ends { bool first, last; };
static struct ends disown(uint64_t lo, uint64_t hi)
{
	struct ends e;
	uint64_t first = lo & ~(GPAGE - 1), last = (hi - 1) & ~(GPAGE - 1);
	pthread_rwlock_rdlock(&g_lock);
	e.first = in_set(&g_own, first, first + GPAGE, true);
	e.last = in_set(&g_own, last, last + GPAGE, true);
	pthread_rwlock_unlock(&g_lock);
	own(lo, hi, false);
	return e;
}

static void own_again(uint64_t lo, uint64_t hi, struct ends e)
{
	uint64_t first = lo & ~(GPAGE - 1), last = (hi - 1) & ~(GPAGE - 1);
	if (e.first)
		own(first, first + GPAGE, true);
	if (e.last)
		own(last, last + GPAGE, true);
}

static void stays(uint64_t lo, uint64_t hi, struct ends e, bool whole)
{
	if (whole)
		own(lo, hi, true);
	else
		own_again(lo, hi, e);
}

/* A message is in the program's buffer at at. Memory that came with it lies where the kernel wanted, on 4 KiB pages, and that can be in a page of
 * ours which the kernel took away without a call we see (sent with the deallocate flag, reclamation buffer). Layout: message.h, 64-bit. */
static void arrived(uint64_t at)
{
	uint32_t h[7], d[4];
	if (!a64_copy_in(h, at, sizeof h) || !(h[0] >> 31))
		return;
	at += sizeof h;
	for (uint32_t i = 0; i < h[6] && i < 16384; i++) {	/* more than IPC_KMSG_MAX_DESCRIPTORS lets through */
		if (!a64_copy_in(d, at, 12))
			return;
		uint32_t type = d[2] >> 24;
		at += type ? 16 : 12;		/* a port, or one of the three with an address or a guard */
		if (type < 1 || type > 3 || !a64_copy_in(d + 3, at - 4, 4))
			continue;
		uint64_t lo = d[0] | (uint64_t)d[1] << 32, len = type == 2 ? 4ull * d[3] : d[3];	/* type 2: a list of port names */
		if (lo && len)
			own(lo & ~(GPAGE - 1), GROUND(lo + len), false);
	}
}

void mem_received(int nr, const uint64_t a[8], uint32_t result)
{
	uint64_t at = a[0], v[2];
	if ((nr != -31 && nr != -32 && nr != -47) || !(a[1] & 2) || (result && (result & ~0x3e00u) != 0x1000400c))	/* MACH_RCV_MSG, MACH_RCV_BODY_ERROR */
		return;
	if (nr == -32 && a[7])
		at = a[7];
	if (nr == -47 && a[1] >> 32 & 1) {	/* vector: the first entry, data and place to receive at */
		if (!a64_copy_in(v, a[0], sizeof v))
			return;
		at = v[1] ? v[1] : v[0];
	}
	arrived(at);
}

/* Events (struct kevent_qos_s) can bring a message with them: EVFILT_MACHPORT, result in fflags, buffer in ext[0], size in ext[1]. */
void mem_events(uint64_t list, int n)
{
	uint64_t e[9];
	for (int i = 0; list && i < n && a64_copy_in(e, list + (uint64_t)i * sizeof e, sizeof e); i++)
		if ((int16_t)e[1] == -8 && !(uint32_t)e[3] && e[5] && e[6] >= 24)
			arrived(e[5]);
}

/* The same for munmap and mprotect, where at is on a 16 KiB page: the length that is meant. */
static uint64_t span_len(uint64_t at, uint64_t len)
{
	uint64_t lo, hi;
	if (!len || at + len < at || at + len > UINT64_MAX - GPAGE)
		return GROUND(len);	/* the kernel answers it */
	span(at, len, &lo, &hi);
	return hi - at;
}

/* What was at [lo, hi) is gone: other memory is there now, or none. */
static void renewed(uint64_t lo, uint64_t hi, bool made)
{
	if (!g_made.n && !g_regcode.n && !made)
		return;
	pthread_rwlock_wrlock(&g_lock);
	replace(&g_made, lo, hi, made);
	replace(&g_regcode, lo, hi, false);
	pthread_rwlock_unlock(&g_lock);
}

void mem_region(uint64_t lo, uint64_t hi, bool code)
{
	mem_enter();
	changed(lo, hi, false);
	renewed(lo, hi, false);
	if (code) {
		pthread_rwlock_wrlock(&g_lock);
		replace(&g_regcode, lo, hi, true);
		pthread_rwlock_unlock(&g_lock);
		set_exec(lo, hi, true);
	}
	mem_leave();
}

/* XNU decides at fork whether MAP_JIT memory stays executable in the child (VM_MAP_POLICY_ALLOW_JIT_COPY). The translations came along, so
 * they are kept only where the kernel says that the child may still execute. The child has one thread. */
void mem_fork_made(void)
{
	for (size_t i = 0; i < g_made.n; i++) {
		uint64_t at = g_made.r[i].lo, hi = g_made.r[i].hi, end;
		for (; at < hi; at = end) {
			int prot = 0;
			end = host_region(at, &prot) ? host_region_end(at) : 0;
			if (!end)
				prot = 0, end = at + GPAGE;	/* nothing there */
			if (end > hi)
				end = hi;
			if (!(prot & G_PROT_EXEC) && is_code(at, end, false))
				changed(at, end, false);
		}
	}
}

/* ---- signature rule ---- */

/* Where a file's signature is, as it was registered. Only that: what the kernel holds now is asked again for every mapping. */
struct sig { uint64_t dev, ino, lo, blob, blob_size; };
static struct sig *g_sig;
static size_t g_nsig;
static pthread_mutex_t g_sig_lock = PTHREAD_MUTEX_INITIALIZER;

/* Order: g_busy, save.c's lock, the engine's locks, g_lock, g_sig_lock. In the child the threads that could hold or wait for them are gone. */
void mem_fork_before(void)
{
	pthread_rwlock_wrlock(&g_busy);
	save_fork_before();
}
void mem_fork_locks(void)
{
	pthread_rwlock_wrlock(&g_lock);
	pthread_mutex_lock(&g_sig_lock);
}

void mem_fork_after(bool child)
{
	if (child) {
		g_busy = (pthread_rwlock_t)FAIR;
		save_fork_after(true);
		g_lock = (pthread_rwlock_t)PTHREAD_RWLOCK_INITIALIZER;
		g_sig_lock = (pthread_mutex_t)PTHREAD_MUTEX_INITIALIZER;
	} else {
		pthread_mutex_unlock(&g_sig_lock);
		pthread_rwlock_unlock(&g_lock);
		save_fork_after(false);
		pthread_rwlock_unlock(&g_busy);
	}
}

static void keep_sig(struct sig s);

void mem_signed(int fd, uint64_t slice, uint64_t blob, uint64_t blob_size)
{
	struct stat st;
	if (fstat(fd, &st))
		return;		/* no entry: its code will be refused */
	keep_sig((struct sig){ (uint64_t)st.st_dev, (uint64_t)st.st_ino, slice, blob, blob_size });
}

static void keep_sig(struct sig s)
{
	pthread_mutex_lock(&g_sig_lock);
	size_t i = 0;
	while (i < g_nsig && !(g_sig[i].dev == s.dev && g_sig[i].ino == s.ino && g_sig[i].lo == s.lo))
		i++;
	if (i == g_nsig) {
		if (!(g_nsig & 63))
			g_sig = realloc(g_sig, (g_nsig + 64) * sizeof *g_sig);
		if (!g_sig)
			quit("out of memory");
		g_nsig++;
	}
	g_sig[i] = s;
	pthread_mutex_unlock(&g_sig_lock);
}

static _Noreturn void no_code(int fd, uint64_t off, uint64_t len, const char *why)
{
	char path[1024] = "?";
	host_fd_path(fd, path);
	quit("%s: code at file offset %#llx, %#llx bytes: %s", path, (unsigned long long)off, (unsigned long long)len, why);
}

/* ---- files the program can write and also run ---- */

/* The signature is compared once, the pages later: a file that changes in between, or after its code was translated, is not followed.
 * So a file with a registered signature is not opened for writing and not mapped shared from such a descriptor, and a file that is
 * open for writing, or was ever mapped that way, does not become code. Only this process is seen, others are not: known limit. */
static struct file { uint64_t dev, ino; } *g_shared;	/* files mapped shared with the right to write; never taken off the list */
static size_t g_nshared;
static _Atomic uint64_t g_searches, g_searched, g_search_time;

static bool can_write(int fd)
{
	int f = fcntl(fd, F_GETFL);
	return f >= 0 && (f & O_ACCMODE) != O_RDONLY;
}

static struct file file_of(const struct stat *st) { return (struct file){ (uint64_t)st->st_dev, (uint64_t)st->st_ino }; }
static bool same(struct file a, struct file b) { return a.dev == b.dev && a.ino == b.ino; }

static bool is_signed(const struct stat *st)	/* g_sig_lock is held */
{
	for (size_t i = 0; i < g_nsig; i++)
		if (g_sig[i].dev == (uint64_t)st->st_dev && g_sig[i].ino == (uint64_t)st->st_ino)
			return true;
	return false;
}

void mem_opened(int fd, bool cut)
{
	struct stat st;
	char path[1024] = "?";
	if ((!cut && !can_write(fd)) || fstat(fd, &st))
		return;
	pthread_mutex_lock(&g_sig_lock);
	bool yes = is_signed(&st);
	pthread_mutex_unlock(&g_sig_lock);
	if (yes) {
		host_fd_path(fd, path);
		quit("%s: the program opened this file %s, and its signature is registered to run it as code, which is not supported yet", path,
			cut ? "and cut it to nothing" : "for writing");
	}
}

void mem_truncated(const char *path)
{
	struct stat st;
	if (stat(path, &st))
		return;
	pthread_mutex_lock(&g_sig_lock);
	bool yes = is_signed(&st);
	pthread_mutex_unlock(&g_sig_lock);
	if (yes)
		quit("%s: the program changed the length of this file, and its signature is registered to run it as code, which is not supported yet", path);
}

static void map_shared(int fd, uint64_t off, uint64_t len)	/* before the mapping; the right to write can also be used later */
{
	struct stat st;
	if (!can_write(fd) || fstat(fd, &st) || !S_ISREG(st.st_mode))
		return;
	pthread_mutex_lock(&g_sig_lock);
	bool yes = is_signed(&st);
	size_t i = 0;
	while (i < g_nshared && !same(g_shared[i], file_of(&st)))
		i++;
	if (i == g_nshared) {
		if (!(g_nshared & 63))
			g_shared = realloc(g_shared, (g_nshared + 64) * sizeof *g_shared);
		if (!g_shared)
			quit("out of memory");
		g_shared[g_nshared++] = file_of(&st);
	}
	pthread_mutex_unlock(&g_sig_lock);
	if (yes)
		no_code(fd, off, len, "mapped shared with the right to write, and its signature is registered to run it as code, which is not supported yet");
}

static void not_written(int fd, const struct stat *st, uint64_t off, uint64_t len)	/* after the signature was registered */
{
	pthread_mutex_lock(&g_sig_lock);
	bool yes = false;
	for (size_t i = 0; i < g_nshared; i++)
		yes |= same(g_shared[i], file_of(st));
	pthread_mutex_unlock(&g_sig_lock);
	if (yes)
		no_code(fd, off, len, "the program mapped this file shared with the right to write, so it is not run");
	struct stat s;
	uint64_t t = host_counter();
	int n = getdtablesize();
	for (int i = 0; i < n; i++)
		if (can_write(i) && !fstat(i, &s) && same(file_of(&s), file_of(st)))
			no_code(fd, off, len, "the program has this file open for writing, so it is not run");
	g_searches++;
	g_searched += (uint64_t)n;
	g_search_time += host_counter() - t;
}

/* A program started by exec, or its dynamic linker. The kernel has checked and mapped it; the rules about writing are the same as for every other file. */
void mem_known(uint64_t dev, uint64_t ino, uint64_t slice, uint64_t blob, uint64_t blob_size)
{
	struct file f = { dev, ino };
	struct stat s;
	keep_sig((struct sig){ dev, ino, slice, blob, blob_size });
	for (int i = 0, n = getdtablesize(); i < n; i++)
		if (can_write(i) && !fstat(i, &s) && same(file_of(&s), f))
			no_code(i, slice, 0, "this file is the program or its dynamic linker, and it came with a descriptor open for writing, so it is not run");
}

void mem_adopt(uint64_t at, uint64_t len, uint64_t code)
{
	own(at, at + len, true);
	if (code)
		set_exec(at, at + ((code + 0xfff) & ~0xfffull), true);
}

void mem_say_search(void)
{
	say("check: %llu searches for writable descriptors, %llu descriptors asked, %llu us together", (unsigned long long)g_searches,
		(unsigned long long)g_searched, (unsigned long long)(g_search_time * 1000000 / host_counter_hz()));
}

/* May the file bytes off to off + len become code? Returns true when they must be compared with the file after mapping.
 * The kernel's record may have gone since the first registration, with the file's vnode: it is registered again on this very
 * fd, which then, and the mapping after it, keep the vnode. With a record in place the kernel answers from that. */
static bool check_code(int fd, uint64_t off, uint64_t len, uint64_t *slice, struct code_id *what)
{
	struct stat st;
	struct sig s = { 0 };
	struct code_id id = { .type = -1 }, mine = { .type = -1 };
	static _Atomic unsigned compared;
	bool found = false, k16;
	uint64_t end = 0;
	if (fstat(fd, &st))
		no_code(fd, off, len, "fstat failed");
	int q = host_quarantined(fd);	/* the kernel's own check of downloaded files sees a64run, not this file. The mark alone counts, also after a user's consent. */
	if (q)
		no_code(fd, off, len, q > 0 ? "marked as downloaded (com.apple.quarantine), so it is not run"
			: "the kernel does not say whether it is marked as downloaded, so it is not run");
	pthread_mutex_lock(&g_sig_lock);
	for (size_t i = 0; i < g_nsig; i++)	/* the slice that starts last before off */
		if (g_sig[i].dev == (uint64_t)st.st_dev && g_sig[i].ino == (uint64_t)st.st_ino && g_sig[i].lo <= off && (!found || g_sig[i].lo > s.lo)) {
			s = g_sig[i];
			found = true;
		}
	pthread_mutex_unlock(&g_sig_lock);
	if (!found)
		no_code(fd, off, len, "no signature was registered for this file, so it is not run");
	not_written(fd, &st, off, len);
	int e = s.blob >> 32 || s.blob_size >> 32 ? G_EINVAL : host_register_code(fd, s.lo, (uint32_t)s.blob, (uint32_t)s.blob_size, &end, &id);
	if (e) {
		char why[80];
		snprintf(why, sizeof why, "the kernel does not accept its signature (any more): error %d", e);
		no_code(fd, off, len, why);
	}
	if (off - s.lo > end || len > end - (off - s.lo))
		no_code(fd, off, len, "not inside what the kernel says the signature covers, so it is not run");
	const char *bad = sig_check(fd, s.lo + s.blob, s.blob_size, end, &k16, &id, &mine);
	if (bad)
		no_code(fd, off, len, bad);
	compared++;
	if (g_check) {
		char h[2][41];
		for (int i = 0; i < 20; i++) {
			snprintf(h[0] + 2 * i, 3, "%02x", id.cdhash[i]);
			snprintf(h[1] + 2 * i, 3, "%02x", mine.cdhash[i]);
		}
		say("check: comparison %u: cdhash of the kernel %s type %d, of the file %s type %d: %s", compared, h[0], id.type, h[1], mine.type,
			strcmp(h[0], h[1]) || id.type != mine.type ? "BAD" : "equal");
	}
	*slice = s.lo;
	*what = id;
	what->at = (uint32_t)s.blob;
	what->size = (uint32_t)s.blob_size;
	return !k16;
}

/* The kernel may show an x86_64 page of a file with small changes (um_sidt.c). Such a page must not be taken for arm64 code. */
static void compare(int fd, uint64_t off, uint64_t len, uint64_t at)
{
	static _Thread_local unsigned char b[0x4000];
	while (len) {
		size_t n = len < sizeof b ? len : sizeof b;
		if (pread(fd, b, n, (off_t)off) != (ssize_t)n)
			no_code(fd, off, n, "cannot be read to compare it with the mapping");
		if (memcmp(b, (const void *)at, n))
			no_code(fd, off, n, "the mapped page differs from the file");
		off += n, at += n, len -= n;
	}
}

/* ---- mappings ---- */

static uint64_t g_ours_lo, g_ours_hi, g_saved_lo, g_saved_hi;	/* set once, before the program runs */
static bool g_strict;			/* the program may run signed code only (CS_ENFORCEMENT) */
void mem_ours(uint64_t at, uint64_t len, bool strict) { g_ours_lo = at, g_ours_hi = at + len, g_strict = strict; }
void mem_ours_saved(uint64_t at, uint64_t len) { g_saved_lo = at, g_saved_hi = at + len; }

/* The translated code lies in the program's own address space. A call that takes it away, replaces it or changes its rights would end or change
 * code that runs. On hardware nothing is there, so no program has a reason to name these addresses. */
static void not_ours(uint64_t lo, uint64_t len)
{
	const bool endless = len > UINT64_MAX - lo;
	if (len && ((lo < g_ours_hi && (endless || lo + len > g_ours_lo)) || (lo < g_saved_hi && (endless || lo + len > g_saved_lo))))
		quit("the program changes memory at %#llx (%#llx bytes), and its translated code is there", (unsigned long long)lo, (unsigned long long)len);
}

void mem_not_ours(uint64_t at, uint64_t len) { not_ours(at, len); }

/* A program that may run signed code only and asks for executable memory without signed code: the request goes to the kernel as it is, and the kernel's
 * answer goes back, so a refusal looks as it does natively. Nothing in such memory is ever translated: if the kernel says yes, a64run stops here. */
static _Noreturn void granted(uint64_t at, bool jit)
{
	if (jit)
		quit("the kernel gave the program memory for generated code (MAP_JIT) at %#llx; that is not turned on (-G)", (unsigned long long)at);
	quit("the kernel gave the program executable memory at %#llx, although it may run signed code only; nothing there is translated", (unsigned long long)at);
}

/* Code that can be written would be changed after the kernel's check. */
static void no_write_exec(uint64_t at, uint64_t len, int prot)
{
	if ((prot & 2) && (prot & G_PROT_EXEC) && !g_jit && !(g_made.n && len && is_made(at, at + len, true)))
		quit("the program asks for memory that is writable and executable at once (address %#llx), which is not supported yet", (unsigned long long)at);
}

int mem_map(uint64_t *addr, uint64_t len, int prot, int flags, int fd, uint64_t off)
{
	uint64_t glen = GROUND(len), at = *addr;
	int e;
	const bool made = g_makes && (flags & G_MAP_JIT);
	if (g_strict && !g_jit && !made && (prot & G_PROT_EXEC) && ((prot & 2) || (flags & (G_MAP_ANON | G_MAP_JIT)))) {
		if (flags & G_MAP_FIXED)
			not_ours(at, len);
		e = host_mmap(&at, len, prot, flags, fd, off);
		if (e)
			return e;
		granted(at, flags & G_MAP_JIT);
	}
	if (!len || glen < len)
		return G_EINVAL;
	if (!made)
		no_write_exec(at, 0, prot);
	uint64_t code = 0, slice = 0;	/* code: bytes of the file that become code */
	struct code_id id = { .type = -1 };
	bool cmp = false;
	if (prot & G_PROT_EXEC) {
		if (flags & (G_MAP_ANON | G_MAP_JIT)) {
			if (!g_jit && !made)
				quit("the program asks for %#llx bytes of memory for generated code%s, which is not supported yet", (unsigned long long)len,
					g_makes ? " without MAP_JIT" : "");
		} else {
			struct stat st;
			if (fstat(fd, &st))
				return 9; /* EBADF */
			if (off & (GPAGE - 1) || off >= (uint64_t)st.st_size)
				return G_EINVAL;
			code = (uint64_t)st.st_size - off < glen ? (uint64_t)st.st_size - off : glen;
			cmp = check_code(fd, off, code, &slice, &id);
		}
	}
	if ((flags & G_MAP_SHARED) && !(flags & G_MAP_ANON))
		map_shared(fd, off, len);
	if (flags & G_MAP_FIXED) {
		if (at & (GPAGE - 1))
			return G_EINVAL;
		not_ours(at, glen);
	} else {
		e = host_reserve(at & ~(GPAGE - 1), glen, GPAGE, &at);
		if (e == G_ENOMEM && at)	/* no room behind the address: from the start, as XNU does */
			e = host_reserve(0, glen, GPAGE, &at);
		if (e)
			return e;
	}
	if (flags & G_MAP_JIT) {
		/* XNU refuses MAP_JIT together with MAP_FIXED: give the aligned place back and ask for it as a hint. */
		if (flags & G_MAP_FIXED)
			return G_EINVAL;
		for (int i = 0;; i++) {
			uint64_t want = at;
			munmap((void *)at, glen);
			e = host_mmap(&at, glen, prot, flags, fd, off);
			if (e)
				return e;
			if (!(at & (GPAGE - 1)))
				break;
			munmap((void *)at, glen);
			if (i == 8)
				return G_ENOMEM;
			at = want;
			e = host_reserve(0, glen, GPAGE, &at);
			if (e)
				return e;
		}
	} else {
		/* A file's last page: the part of the 16 KiB page after the file's last 4 KiB page reads as zero on arm64. The
		 * reserved zero pages stay there for a new mapping; with MAP_FIXED it is not repaired (docs/DESIGN.md). */
		uint64_t mlen = glen;
		struct stat st;
		bool shm = false;	/* shm_open: XNU shows it without a file type, and refuses a mapping longer than its 4 KiB pages (posix_shm.c, pshm_mmap) */
		if (!(flags & (G_MAP_ANON | G_MAP_FIXED)) && !fstat(fd, &st) && (S_ISREG(st.st_mode) || (shm = !(st.st_mode & S_IFMT)))) {
			uint64_t end = ((uint64_t)st.st_size + 0xfff) & ~0xfffull;
			if (off < end && end - off < glen && glen - (end - off) < GPAGE)
				mlen = end - off;
		}
		uint64_t to = at;
		e = host_mmap(&to, mlen, prot, flags | G_MAP_FIXED, fd, off);
		if (e) {
			if (!(flags & G_MAP_FIXED))
				munmap((void *)at, glen);
			return e;
		}
		if (shm && mlen < glen && host_protect(at + mlen, glen - mlen, prot & 1))	/* a write there would reach nobody */
			quit("the memory behind the end of a shared memory object can not be protected");
	}
	if (cmp)
		compare(fd, off, code, at);
	renewed(at, at + glen, made);
	changed(at, at + glen, prot & G_PROT_EXEC);
	own(at, at + glen, true);
	if (code)
		save_code(fd, at, glen, off, slice, &id);
	*addr = at;
	return 0;
}

static uint64_t not_code(uint64_t lo, uint64_t hi)	/* the first address that is not code; hi or more: all of it is */
{
	pthread_rwlock_rdlock(&g_lock);
	uint64_t at = lo;
	for (size_t i = 0; i < g_n && at < hi; i++)
		if (g_exec[i].lo <= at && at < g_exec[i].hi)
			at = g_exec[i].hi;
	pthread_rwlock_unlock(&g_lock);
	return at;
}

/* Must the kernel answer this change of rights (see granted)? */
static bool asks(uint64_t lo, uint64_t len, int prot)
{
	return g_strict && !g_jit && (prot & G_PROT_EXEC) && !(g_made.n && is_made(lo, lo + len, true)) && ((prot & 2) || not_code(lo, lo + len) < lo + len);
}

/* Only what is code already may stay code: a late change to executable would be generated or unchecked code. */
static void check_exec(uint64_t lo, uint64_t hi)
{
	if (g_jit || (g_made.n && is_made(lo, hi, true)))
		return;
	const uint64_t at = not_code(lo, hi);
	if (at < hi)
		quit("the program makes memory at %#llx executable that was not mapped as code, which is not supported yet", (unsigned long long)at);
}

int mem_protect(uint64_t addr, uint64_t len, int prot)
{
	uint64_t a[8] = { addr, span_len(addr, len), (uint64_t)prot }, r[2];
	if (g_places)
		request(74, 0, addr, len);
	if (addr & (GPAGE - 1))
		return G_EINVAL;
	not_ours(addr, a[1]);
	if (g_places)
		place_note(74, 0, addr, len, addr, a[1]);
	const bool ask = asks(addr, a[1], prot);
	if (!ask) {
		no_write_exec(addr, a[1], prot);
		if (prot & G_PROT_EXEC)
			check_exec(addr, addr + a[1]);
	}
	int e = call_now(74, a, r);
	if (e && g_places)
		place_failed(74, 0, addr, a[1]);
	if (!e && ask && a[1])
		granted(addr, false);
	if (!e)
		changed(addr, addr + a[1], prot & G_PROT_EXEC);
	return e;
}

int mem_unmap(uint64_t addr, uint64_t len)
{
	uint64_t a[8] = { addr, span_len(addr, len) }, r[2];
	if (g_places)
		request(73, 0, addr, len);
	if ((addr & (GPAGE - 1)) || !len)
		return G_EINVAL;
	not_ours(addr, a[1]);
	a[1] = free_size(73, 0, addr, len, addr, a[1]);
	changed(addr, addr + a[1], false);
	renewed(addr, addr + a[1], false);
	own(addr, addr + a[1], false);
	return call_now(73, a, r);	/* the lists above are changed already: the call must follow before a signal does */
}

/* ---- Mach memory traps ---- */

/* The same requests can be sent as messages to the task port (mach_vm.defs, vm_map.defs; libsystem_kernel does so for what the traps can not
 * express). They follow the rules of the traps below: 16 KiB rounding, no writable code, no code that was not mapped as code, and the
 * code list follows. The program's own message buffer is rounded in place, the kernel answers it, and the answer is read back.
 * Layout: the packed structures MIG makes from the .defs files, same for both sets of numbers. */
enum { R_ALLOCATE = 1, R_FREE, R_PROTECT, R_COPY, R_MAP, R_REMAP, R_REMAP_NEW, R_ENTRY, R_REALLOCATE, R_PASS, R_UNKNOWN };

static int memory_request(uint32_t id)
{
	switch (id) {
	case 4800: case 3801: return R_ALLOCATE;
	case 4801: case 3802: return R_FREE;
	case 4802: case 3803: return R_PROTECT;
	case 4807: case 3808: return R_COPY;
	case 4811: case 3812: case 3826: return R_MAP;
	case 4813: case 3814: return R_REMAP;
	case 4821: case 3832: return R_REMAP_NEW;
	case 4817: case 3816: case 3825: return R_ENTRY;
	case 4829: return R_REALLOCATE;
	/* Change no mapping, or only later and seen by still_code (4822 and 4826, the reclamation buffer): inherit, read, read_list, write,
	 * read_overwrite, msync, behavior_set, machine_attribute, page and region queries, purgable_control, range_create,
	 * flush and query of the reclamation buffer; update_pointers_with_remote_tags (4827: only for memory with tags, KERN_FAILURE here); the same
	 * and task_wire in the old set. The libsystem_kernel of macOS 27 sends 4800 to 4829 but 4824, and none of the old set (scripts/mig27.py). */
	case 4803: case 4804: case 4805: case 4806: case 4808: case 4809: case 4810: case 4812: case 4814: case 4815: case 4816:
	case 4818: case 4819: case 4820: case 4822: case 4823: case 4825: case 4826: case 4827: case 4828:
	case 3800: case 3804: case 3805: case 3806: case 3807: case 3809: case 3810: case 3811: case 3813: case 3815: case 3817:
	case 3818: case 3819: case 3821: case 3822: case 3823: case 3824: case 3830:
		return R_PASS;
	}
	return (id >= 4800 && id < 4900) || (id >= 3800 && id < 3900) ? R_UNKNOWN : R_PASS;
}

static bool is_code(uint64_t lo, uint64_t hi, bool all)	/* all of it, or any of it, is on the list */
{
	pthread_rwlock_rdlock(&g_lock);
	bool yes = in_set(&g_code, lo, hi, all);
	pthread_rwlock_unlock(&g_lock);
	return yes;
}

/* Generated code seen at a second address, or by another process, is not followed when it is changed there. */
static void no_second(uint64_t at, uint64_t len, uint32_t id)
{
	if (g_made.n && is_made(at & ~(GPAGE - 1), at + len < at || at + len > UINT64_MAX - GPAGE ? UINT64_MAX : GROUND(at + len), false))
		quit("the program copies, shares or maps a second time its memory for generated code at %#llx (Mach message %u), which is not supported yet", (unsigned long long)at, id);
}

void mem_inherit(uint64_t at, uint64_t len, int how)
{
	not_ours(at, len);
	if (how == 0)		/* VM_INHERIT_SHARE */
		no_second(at, len, 0);
}

static uint64_t get(const unsigned char *m, int off, int n)
{
	uint64_t v = 0;
	memcpy(&v, m + off, (size_t)n);
	return v;
}

/* May a mapping of an object take the rest of its last 16 KiB page? Only with a port the message copies, and at a place the kernel chooses. */
static bool fills(const unsigned char *m)
{
	uint64_t mask = get(m, 64, 8);
	uint32_t flags = (uint32_t)get(m, 72, 4);
	return get(m, 28, 4) && m[38] == 19 && (flags & 1) && !(flags & 0x900000) && !(mask & (mask + 1)) && !(mask >> 40);
}

/* XNU refuses to map more than an object has (vm_map_enter_mem_object), and an x86_64 program makes objects of 4 KiB pages. For an arm64 program
 * every object fills its last 16 KiB page. So a refused mapping is asked for again with 4 KiB less, down to the first 4 KiB of its last 16 KiB page, over held
 * memory. What the object does not have reads as zero and, unless the mapping is a private copy, can not be written. False: nothing left to ask. m is the request, *room what is held. */
static bool shorter(unsigned char *m, uint64_t *held, uint64_t *room, uint64_t *all)
{
	uint64_t mask = get(m, 64, 8), n = ((*all + 0xfff) & ~0xfffull) - 0x1000;
	uint32_t flags = (uint32_t)get(m, 72, 4);
	if (!*room) {		/* the first refusal */
		if (!fills(m))
			return false;
		uint64_t full = GROUND(*all);
		if (n <= full - GPAGE || host_reserve(get(m, 48, 8), full, mask + 1, held))
			return false;
		*room = full;
		flags = (flags & ~1u) | 0x4000;		/* not anywhere: over what is held */
		mask = 0;
		memcpy(m + 48, held, 8);
		memcpy(m + 64, &mask, 8);
		memcpy(m + 72, &flags, 4);
	} else if (n <= *room - GPAGE) {
		return false;
	}
	*all = n;
	memcpy(m + 56, &n, 8);
	return true;
}

/* mach_vm_page_range_query(address, size, dispositions, count) to the own task: the kernel answers for each 4 KiB, an arm64 program wants one number for
 * each 16 KiB and has room for no more. The kernel gets the program's message with the count 0: it checks the request and writes no number. The
 * numbers are then asked for here and joined (query16 in run.h), and the count goes into the answer. False: send it as it is. */
static bool page_query(int nr, const uint64_t a[8], uint64_t r[2], const volatile uint32_t *pending, bool *skipped)
{
	enum { ID = 4820, SIZE = 64, STEP = 64 };
	unsigned char m[SIZE], q[36];
	uint32_t part[4 * STEP], page[STEP], kr = 0;
	const uint64_t none = 0;
	if (!a64_copy_in(m, a[0], SIZE))
		return false;
	const uint64_t at = get(m, 32, 8), len = get(m, 40, 8), count = get(m, 56, 8), lo = at & ~(GPAGE - 1), end = GROUND(at + len);
	uint64_t to = get(m, 48, 8), done = 0;
	if (!len || !count || at + len < at || end <= lo || count > UINT64_MAX / 4 || to + 4 * count < to)
		return false;		/* nothing to write, or the kernel refuses it */
	if (!a64_copy_out(a[0] + 56, &none, 8))
		quit("the program's Mach message %u can not be written", ID);
	host_trap(nr, a, r, pending, skipped);
	if (*skipped || (uint32_t)r[0]) {
		if (!*skipped && ((uint32_t)r[0] & 0xffffc000) != 0x10000000)	/* only a send error says that nothing was sent (message.h) */
			say("Mach message %u was sent, but its answer was not received (%#x)", ID, (uint32_t)r[0]);
		else if (!a64_copy_out(a[0] + 56, m + 56, 8))	/* the program sends the same buffer again; its header can be the kernel's by now */
			quit("the program's Mach message %u can not be written", ID);
		return true;
	}
	if (!a64_copy_in(q, a[0], 36) || get(q, 20, 4) != ID + 100)
		quit("Mach message %u got another message as its answer", ID);
	if (get(q, 32, 4))
		return true;		/* refused */
	const uint64_t pages = (end - lo) / GPAGE, want = count < pages ? count : pages;
	while (done < want && !kr) {
		const uint64_t n = want - done < STEP ? want - done : STEP;
		kr = (uint32_t)host_page_query(lo + done * GPAGE, (uint32_t)(4 * n), part);
		if (kr)
			break;
		for (uint64_t i = 0; i < n; i++)
			page[i] = query16(part + 4 * i);
		if (!a64_copy_out(to, page, 4 * n))
			kr = 14;	/* the kernel gives copyout's EFAULT as it is */
		to += 4 * n, done += n;
	}
	const uint32_t size = 36;	/* an error is the short answer of MIG */
	if (kr ? !a64_copy_out(a[0] + 4, &size, 4) || !a64_copy_out(a[0] + 32, &kr, 4) : !a64_copy_out(a[0] + 36, &done, 8))
		quit("the answer to Mach message %u can not be written", ID);
	return true;
}

static bool mem_message(int nr, const uint64_t a[8], uint64_t r[2], const volatile uint32_t *pending, bool *skipped, struct map_line *line)
{
	enum { ANYWHERE = 1, OVERWRITE = 0x4000, SEND_RCV = 3, SIZE = 100 };
	unsigned char m[SIZE] = { 0 };
	uint32_t port, id, size, h[6];
	if ((nr != -31 && nr != -32 && nr != -47) || !(a[1] & 1))	/* MACH_SEND_MSG */
		return false;
	if (nr == -47) {	/* mach_msg2: the header is in the arguments, for the vector form as well (mach_msg.c, mach_msg2_trap) */
		port = (uint32_t)a[3];
		id = (uint32_t)(a[4] >> 32);
		size = (uint32_t)(a[2] >> 32);
	} else {
		if (!a64_copy_in(h, a[0], sizeof h))
			return false;		/* the kernel can not read it either */
		port = h[2];
		id = h[5];
		size = (uint32_t)a[2];
	}
	int what = memory_request(id);
	if (port == host_task_port() && (id == 4803 || id == 3804) && a64_copy_in(m, a[0], 52))	/* inherit(address, size, how) */
		mem_inherit(get(m, 32, 8), get(m, 40, 8), (int)get(m, 48, 4));
	if (port == host_task_port() && (id == 4810 || id == 3811) && a64_copy_in(m, a[0], 52))	/* behavior_set(address, size, what), as madvise */
		not_ours(get(m, 32, 8), get(m, 40, 8));
	if (port == host_task_port() && id == 4820 && nr == -47 && (a[1] & SEND_RCV) == SEND_RCV && !(a[1] >> 32 & 1) && size == 64)
		return page_query(nr, a, r, pending, skipped);
	if (port != host_task_port() || what == R_PASS)
		return false;
	static const int need[] = { [R_ALLOCATE] = 52, [R_FREE] = 48, [R_PROTECT] = 56, [R_COPY] = 56, [R_MAP] = 100, [R_REMAP] = 92, [R_REMAP_NEW] = 100, [R_ENTRY] = 68, [R_REALLOCATE] = 80 };
	/* One buffer for request and answer, both in one call, no vector: the form of every MIG caller. The old traps 31 and 32 are not
	 * sent on: XNU kills a 64-bit program for a request that changes memory there (ipc_policy.c, ipc_policy_allow_legacy_send_trap). */
	if (what == R_UNKNOWN || nr != -47 || (a[1] & SEND_RCV) != SEND_RCV || a[1] >> 32 & 1 || size != (uint32_t)need[what])
		quit("the program changes its memory with Mach message %u (trap %d, options %#llx, %u bytes) to its own task, which is not supported yet",
			id, -nr, (unsigned long long)a[1], size);
	if (!a64_copy_in(m, a[0], size))
		return false;
	unsigned char asked[SIZE], refusal[SIZE];
	memcpy(asked, m, SIZE);
	/* where the fields are: address, size, flags; the current protection in the request */
	int f = what == R_MAP || what == R_REMAP || what == R_REMAP_NEW || what == R_ENTRY ? 48 : 32;	/* R_ENTRY has the size there */
	uint64_t at = get(m, f, 8), len = get(m, f + 8, 8), lo = at & ~(GPAGE - 1), all = GROUND(at + len) - lo, src = 0, held = 0, room = 0;
	bool code = false, ask = false, whole = false, zeros = false, over = false, over_whole = false;
	uint32_t flags = 0, prot = 0;
	struct ends was = { false, false }, over_was = was;
	if (line && (what == R_ALLOCATE || what == R_MAP || what == R_REMAP || what == R_REMAP_NEW))
		*line = (struct map_line){ .seen = true, .id = id, .asked = at, .size = len, .mask = what == R_ALLOCATE ? 0 : get(m, 64, 8),
			.flags = (uint32_t)get(m, what == R_ALLOCATE ? 48 : 72, 4) };
	if (at + len < at && what != R_MAP && what != R_REMAP && what != R_REMAP_NEW && what != R_ALLOCATE && what != R_ENTRY)
		return false;			/* the kernel refuses it */
	switch (what) {
	case R_ENTRY:	/* size, offset (= address), permission. A handle on memory: it could be mapped a second time, writable */
		len = at;
		at = get(m, 56, 8);
		no_second(at, len, id);
		if (is_code(at & ~(GPAGE - 1), at + len < at || at + len > UINT64_MAX - GPAGE ? UINT64_MAX : GROUND(at + len), false))
			quit("the program makes a memory entry over its code at %#llx with Mach message %u, which is not supported yet", (unsigned long long)at, id);
		return false;
	case R_COPY:	/* writes, so the kernel refuses it over code; nothing to round */
		at = get(m, 48, 8);
		no_second(at, len, id);
		if (is_code(at, at + len, false))
			quit("the program copies memory over its code at %#llx with Mach message %u, which is not supported yet", (unsigned long long)at, id);
		return false;
	case R_REALLOCATE:	/* source, size, destination, size, alignment, options, flags: moves the pages, or makes more room behind them */
		src = at;
		lo = get(m, 48, 8);
		all = get(m, 56, 8);
		flags = (uint32_t)get(m, 76, 4);
		if (!len || all < len || lo + all < lo)
			return false;		/* the kernel refuses it */
		if ((src | len | all | (flags & ANYWHERE ? 0 : lo)) & (GPAGE - 1))	/* an arm64 kernel refuses it, ours would not */
			quit("the program moves %#llx bytes at %#llx, not whole 16 KiB pages, with Mach message %u, which is not supported yet", (unsigned long long)len, (unsigned long long)src, id);
		not_ours(src, len);
		no_second(src, len, id);
		if (is_code(src, src + len, false))
			quit("the program moves its code at %#llx with Mach message %u, which is not supported yet", (unsigned long long)src, id);
		if (flags & ANYWHERE) {
			uint64_t mask = get(m, 64, 8) | (GPAGE - 1);
			memcpy(m + 64, &mask, 8);
		} else {
			not_ours(lo, all);
			over = flags & OVERWRITE;
		}
		if (g_places)
			place_note(nr, id, src, len, src, len);
		zeros = get(m, 72, 4) & 1;	/* VM_REALLOCATE_ZERO_FILL_SOURCE: the source is mapped at every moment, with zeros after a move, so it stays on the list */
		pthread_rwlock_rdlock(&g_lock);
		whole = in_set(&g_own, src, src + len, true);
		over_whole = over && in_set(&g_own, lo, lo + all, true);
		pthread_rwlock_unlock(&g_lock);
		renewed(src, src + len, false);	/* no generated code is there, no_second() has looked */
		if (!zeros)
			was = disown(src, src + len);	/* before the place can be used again */
		if (over)	/* what is there can be gone even if the kernel then refuses (vm_map_relocate, overwrite_dst_first): it stays off the list then */
			changed(lo, lo + all, false), renewed(lo, lo + all, false), over_was = disown(lo, lo + all);
		break;
	case R_FREE:
	case R_PROTECT:
		if (!len)
			return false;
		if (g_places)
			request(nr, id, at, len);
		prot = what == R_PROTECT ? (uint32_t)get(m, 52, 4) : 0;
		span(at, len, &lo, &all);
		all -= lo;
		not_ours(lo, all);
		if (what == R_FREE)
			all = free_size(nr, id, at, len, lo, all);
		else if (g_places)
			place_note(nr, id, at, len, lo, all);
		if (what == R_PROTECT && !get(m, 48, 4) && !(ask = asks(lo, all, (int)prot))) {
			no_write_exec(lo, all, (int)prot);
			if (prot & G_PROT_EXEC)
				check_exec(lo, lo + all);
		}
		memcpy(m + f, &lo, 8);
		memcpy(m + f + 8, &all, 8);
		if (what == R_FREE)
			changed(lo, lo + all, false), renewed(lo, lo + all, false), was = disown(lo, lo + all);
		break;
	case R_ALLOCATE:	/* has no alignment: an aligned place is held for it, and the kernel puts the new memory over that */
		flags = (uint32_t)get(m, 48, 4);
		if (!len || GROUND(len) < len)
			return false;
		all = GROUND(len);
		if (flags & ANYWHERE) {
			if (host_reserve(0, all, GPAGE, &held))	/* the address is no hint */
				held = 0;	/* no room: the kernel says so itself */
			else
				lo = held, room = all, flags = (flags & ~(uint32_t)ANYWHERE) | OVERWRITE;
		} else if (flags & OVERWRITE) {		/* without it the kernel says that the place is taken */
			not_ours(lo, all);
		}
		memcpy(m + 32, &lo, 8);
		memcpy(m + 40, &all, 8);
		memcpy(m + 48, &flags, 4);
		break;
	default:	/* map(object, offset, copy, protections), remap(source task, source address, copy) */
		flags = (uint32_t)get(m, 72, 4);
		if (!len || GROUND(len) < len)
			return false;
		if (what == R_MAP) {
			prot = (uint32_t)get(m, 88, 4);
			ask = g_strict && !g_jit && (prot & G_PROT_EXEC);
			if ((prot & G_PROT_EXEC) && !ask)
				quit("the program maps memory as code with Mach message %u, which is not supported yet", id);
			/* The arm64 kernel maps whole 16 KiB pages, whatever size is asked for: a hole behind an x86_64 program's object would make a later
			 * remap or protect of the same range fail. */
			all = get(m, 28, 4) && !fills(m) ? len : GROUND(len);
		} else {
			src = get(m, 76, 8);
			uint64_t from = src & ~(GPAGE - 1);
			all = GROUND(src + len) - from;
			code = (uint32_t)get(m, 28, 4) == host_task_port() && is_code(from, from + all, true);
			prot = what == R_REMAP_NEW ? (uint32_t)get(m, 88, 4) : 0;
			if ((uint32_t)get(m, 28, 4) == host_task_port())
				no_second(src, len, id);
			ask = g_strict && !g_jit && (prot & G_PROT_EXEC) && (!code || (prot & 2));
			if (!ask)
				no_write_exec(from, 0, (int)prot);
			if (!ask && (((prot & G_PROT_EXEC) && !code) || (!code && is_code(from, from + all, false))))
				quit("the program maps memory at %#llx a second time as code with Mach message %u, and not all of it is code", (unsigned long long)src, id);
			if (code) {	/* a shared second mapping, made writable, would change the first under the kernel's check: copy on write */
				uint32_t yes = 1;
				memcpy(m + 84, &yes, 4);
			}
			if (!(flags & 0x900000))	/* VM_FLAGS_RETURN_DATA_ADDR, ..._4K_DATA_ADDR: the answer has the place inside the page */
				memcpy(m + 76, &from, 8), memcpy(m + 56, &all, 8);
		}
		if (what == R_MAP)
			memcpy(m + 56, &all, 8);
		if (flags & ANYWHERE) {
			uint64_t mask = get(m, 64, 8) | (GPAGE - 1);
			memcpy(m + 64, &mask, 8);
		} else if (flags & OVERWRITE) {
			not_ours(lo, all + GPAGE);
		}
		if (ask) {	/* as the program sent it */
			memcpy(m, asked, SIZE);
			break;
		}
		if (!(flags & 0x900000) || (flags & ANYWHERE))
			memcpy(m + 48, &lo, 8);
		break;
	}
	bool again = false;
ask:	/* the header as well: after a refusal the answer is there */
	if (!a64_copy_out(a[0], m, size))
		quit("the program's Mach message %u can not be written", id);
	host_trap(nr, a, r, pending, skipped);
	if (*skipped || (uint32_t)r[0]) {
		if (!*skipped && ((uint32_t)r[0] & 0xffffc000) != 0x10000000)	/* only a send error says that nothing was done (message.h) */
			quit("Mach message %u was sent, but its answer was not received (%#x): the state of the memory is not known", id, (uint32_t)r[0]);
		/* The program sends the same buffer again. The held place is given back, so the request must not name it any more. */
		if (!a64_copy_out(a[0], asked, size))
			quit("the program's Mach message %u can not be written", id);
		if (held)
			munmap((void *)held, room);
		if (what == R_FREE)
			own_again(lo, lo + all, was);
		if (over)	/* nothing was done */
			stays(lo, lo + all, over_was, over_whole);
		if (what == R_REALLOCATE && !zeros)
			stays(src, src + len, was, whole);
		return true;
	}
	unsigned char q[52] = { 0 };
	if (!a64_copy_in(q, a[0], 36) || get(q, 20, 4) != id + 100)
		quit("Mach message %u got another message as its answer (%llu)", id, (unsigned long long)get(q, 20, 4));
	if (get(q, 32, 4)) {	/* the kernel refused the request */
		if (what == R_REALLOCATE && !zeros)	/* and changed nothing at the source (vm_map_relocate) */
			stays(src, src + len, was, whole);
		if (what == R_MAP && !ask && (again || get(q, 32, 4) == 4 || all > len)) {	/* KERN_INVALID_ARGUMENT, or more was asked for than the program did */
			if (!again && !a64_copy_in(refusal, a[0], size))
				return true;
			if (shorter(m, &held, &room, &all)) {
				again = true;
				goto ask;
			}
			if (again && !a64_copy_out(a[0], refusal, size))	/* the size was not the reason: the first answer counts */
				quit("the answer to Mach message %u can not be written", id);
		}
		if (line)
			line->done = true, line->kr = (uint32_t)get(again ? refusal : q, 32, 4);
		if (g_places && what == R_PROTECT)
			place_failed(nr, id, lo, all);
		if (held)
			munmap((void *)held, room);
		return true;
	}
	if (ask)
		granted(lo, false);
	if (again) {
		if (host_protect(held + all, room - all, get(m, 84, 4) ? (int)prot & 3 : (int)prot & 1))	/* a private copy may be written there too */
			quit("the memory behind the end of an object can not be protected (Mach message %u)", id);
		all = room;
	}
	if (what == R_FREE)
		return true;
	if (what == R_PROTECT) {
		if (!get(m, 48, 4))
			changed(lo, lo + all, prot & G_PROT_EXEC);
		return true;
	}
	if (!a64_copy_in(q + 36, a[0] + 36, what == R_ALLOCATE || what == R_MAP || what == R_REALLOCATE ? 8 : 16))
		quit("the answer to Mach message %u can not be read", id);
	at = get(q, 36, 8);
	if (line)
		line->done = true, line->got = at;
	if (what == R_REMAP || what == R_REMAP_NEW) {
		prot = (uint32_t)get(q, 44, 4);
		if ((prot & G_PROT_EXEC) && (!code || (prot & G_PROT_WRITE)))
			quit("Mach message %u made memory at %#llx executable that is not known as code (protection %u)", id, (unsigned long long)at, prot);
	} else {
		prot = 0;
	}
	if ((at & (GPAGE - 1)) && !(flags & 0x900000))
		quit("Mach message %u gave memory at %#llx, which is not on a 16 KiB page", id, (unsigned long long)at);
	lo = at & ~(GPAGE - 1);
	renewed(lo, GROUND(lo + all), false);
	changed(lo, GROUND(lo + all), prot & G_PROT_EXEC);
	own(lo, GROUND(lo + all), false);
	if (!(flags & 0x900000))	/* there the kernel maps only the 4 KiB pages around the data */
		own(lo, lo + all, true);
	return true;
}

bool mem_trap(int nr, const uint64_t a[8], uint64_t r[2], const volatile uint32_t *pending, bool *skipped, struct map_line *line)
{
	enum { ANYWHERE = 1, KR_ARGUMENT = 4, KR_ADDRESS = 1 };
	uint64_t b[8], at, lo;
	if (mem_message(nr, a, r, pending, skipped, line))
		return true;
	if ((nr != -10 && nr != -12 && nr != -14 && nr != -15) || (uint32_t)a[0] != host_task_port())
		return false;
	memcpy(b, a, sizeof b);
	if (nr == -12 || nr == -14) {	/* deallocate(task, address, size), protect(task, address, size, maximum, protection) */
		if (a[1] + a[2] < a[1]) {
			r[0] = KR_ARGUMENT;
			return true;
		}
		if (g_places)
			request(nr, 0, a[1], a[2]);
		lo = a[1] & ~(GPAGE - 1);
		b[2] = 0;
		if (a[2]) {
			span(a[1], a[2], &lo, &b[2]);
			b[2] -= lo;
			not_ours(lo, b[2]);
		}
		b[1] = lo;
		if (nr == -12)
			b[2] = free_size(nr, 0, a[1], a[2], lo, b[2]);
		else if (g_places && b[2])
			place_note(nr, 0, a[1], a[2], lo, b[2]);
		const bool ask = nr == -14 && !a[3] && asks(lo, b[2], (int)a[4]);
		if (nr == -14 && !a[3] && !ask) {
			no_write_exec(lo, b[2], (int)a[4]);
			if (a[4] & G_PROT_EXEC)
				check_exec(lo, lo + b[2]);
		}
		struct ends was = { false, false };
		if (nr == -12 && b[2])
			changed(lo, lo + b[2], false), renewed(lo, lo + b[2], false), was = disown(lo, lo + b[2]);	/* before the place can be used again */
		host_trap(nr, b, r, pending, skipped);
		if (nr == -12 && b[2] && *skipped)
			own_again(lo, lo + b[2], was);
		if (g_places && nr == -14 && !*skipped && r[0])
			place_failed(nr, 0, lo, b[2]);
		if (ask && !*skipped && !r[0] && b[2])
			granted(lo, false);
		if (nr == -14 && !*skipped && !r[0] && !a[3] && b[2])
			changed(lo, lo + b[2], a[4] & G_PROT_EXEC);
		return true;
	}
	/* allocate(task, &address, size, flags) as map(task, &address, size, mask, flags, protection) */
	if (nr == -10) {
		b[3] = 0;
		b[4] = a[3];
		b[5] = 3;
	}
	if (line)
		*line = (struct map_line){ .seen = true, .unread = true, .size = a[2], .mask = b[3], .flags = (uint32_t)b[4] };
	if (!a64_copy_in(&at, a[1], 8)) {
		r[0] = KR_ADDRESS;
		return true;
	}
	if (line)
		line->unread = false, line->asked = at;
	if (nr == -10 && (b[4] & ANYWHERE))
		at = 0;		/* no hint: the kernel does not look at the address then */
	if (nr == -10 && !a[2]) {
		at = 0;
		r[0] = a64_copy_out(a[1], &at, 8) ? 0 : KR_ADDRESS;
		return true;
	}
	if ((b[5] & G_PROT_EXEC) && !g_jit && g_strict) {
		if ((b[4] & 0x4001) == 0x4000)
			not_ours(at, b[2]);
		host_trap(nr, a, r, pending, skipped);
		if (*skipped || r[0])
			return true;
		granted(a64_copy_in(&at, a[1], 8) ? at : 0, false);
	}
	if ((b[5] & G_PROT_EXEC) && !g_jit)
		quit("the program asks for %#llx bytes of memory for generated code, which is not supported yet", (unsigned long long)a[2]);
	at &= ~(GPAGE - 1);
	b[1] = (uint64_t)&at;
	b[2] = GROUND(a[2]);
	b[3] |= GPAGE - 1;
	if (!(b[4] & ANYWHERE))
		b[3] = 0;
	if (b[2] < a[2]) {
		r[0] = KR_ARGUMENT;
		return true;
	}
	if ((b[4] & 0x4001) == 0x4000)		/* fixed, over what is there */
		not_ours(at, b[2]);
	host_trap(-15, b, r, pending, skipped);
	if (*skipped || r[0])
		return true;
	renewed(at, at + b[2], false);
	changed(at, at + b[2], b[5] & G_PROT_EXEC);
	own(at, at + b[2], true);
	if (line)
		line->got = at;
	if (!a64_copy_out(a[1], &at, 8))
		r[0] = KR_ADDRESS;
	return true;
}
