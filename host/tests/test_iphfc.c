/*
 * test_iphfc.c - the heap file made by 2 MiB chunk (user/fast/iphfc.h), on a memfd as the host has it.
 * First one thread, with every check after each step; then four threads at once on pages of shared chunks (each
 * page has one owner, as each kernel page has one user), with chunk calls that fail at times. Always: a page in use
 * exists, a page reads as zero when it comes into use, the count of each chunk is its map, a page in use is made, the
 * file holds exactly the pages made, and never more than its chunks with a page in use. Freeing one page of a chunk
 * in use and taking it again makes that page alone, not the chunk. The pages made ahead stay within the bound (with
 * four threads, up to the pieces being made at that moment). First of all the room: a fill only reads the last
 * value, asks for a new one when it is old, and takes a value that is too old, or none, as no room.
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include "um_falloc.h"
#include "iphfc.h"

#define NCH   32u                                   /* chunks */
#define NPG   (NCH * UM_HFC_NPG)
#define BLK   16u                                   /* pages of a block; block b belongs to thread b % NT */
#define NT    4
static int fd;
static struct um_hfc_chunk ch[NCH];
static struct um_hfc_st st;
static unsigned char used[NPG];                     /* the model */
static _Atomic unsigned fails, calls, nofail, chunk_calls;

static int make(void *ctx, uint64_t off, uint64_t size)
{
	(void)ctx;
	atomic_fetch_add(&calls, 1);
	if (size == UM_HFC_SIZE)
		atomic_fetch_add(&chunk_calls, 1);
	if (size == UM_HFC_SIZE && !atomic_load(&nofail) && atomic_fetch_add(&calls, 0) % 7 == 0)
		return ENOMEM;                          /* the chunk is not there at once: the pages alone must do */
	return um_fallocate(fd, FALLOC_FL_KEEP_SIZE, off, size, NULL);
}
static int punch(void *ctx, uint64_t off, uint64_t size)
{
	(void)ctx;
	return um_fpunch(fd, off, size);
}
#define AHEAD (3 * UM_HFC_NPG)                       /* pages made ahead at most: 3 chunks, reached at times */
static const struct um_hfc_ops ops = { make, punch, NULL, AHEAD };

static unsigned char *view;                         /* the file, mapped for mincore; it and SEEK_DATA see a made page
                                                       only once it was written: every page in use here is */
static int exists(uint64_t pg)
{
	unsigned char mc = 0;
	return mincore(view + pg * UM_HFC_PG, UM_HFC_PG, &mc) == 0 && (mc & 1);
}
static uint64_t xs(uint64_t *s)
{
	*s ^= *s << 13, *s ^= *s >> 7, *s ^= *s << 17;
	return *s;
}
/* one step on pages [p, p + n) of one owner: fill (checks zero, then writes) or punch */
static void step(uint64_t p, unsigned n, int fill, uint64_t *s)
{
	if (fill) {
		if (um_hfc_fill(ch, &ops, &st, p * UM_HFC_PG, n * UM_HFC_PG, xs(s) % 4 != 0))
			atomic_fetch_add(&fails, 1);
		for (unsigned i = 0; i < n; i++) {
			uint64_t v = 0;
			if (!used[p + i] && (pread(fd, &v, 8, (off_t)((p + i) * UM_HFC_PG + 8)) != 8 || v != 0))
				atomic_fetch_add(&fails, 1);    /* a page must come into use as zero */
			v = p + i + 1;
			if (pwrite(fd, &v, 8, (off_t)((p + i) * UM_HFC_PG + 8)) != 8)
				atomic_fetch_add(&fails, 1);
			used[p + i] = 1;
		}
	} else {
		if (um_hfc_punch(ch, &ops, &st, p * UM_HFC_PG, n * UM_HFC_PG))
			atomic_fetch_add(&fails, 1);
		for (unsigned i = 0; i < n; i++)
			used[p + i] = 0;
	}
}
/* everything, with nothing running; over: pages made ahead the bound may be passed by */
static int check_over(const char *when, uint64_t over)
{
	struct stat sb;
	uint64_t live = 0, made = 0, all = 0;
	int bad = 0;
	for (unsigned c = 0; c < NCH; c++) {
		unsigned n = 0, m = 0;
		for (unsigned i = 0; i < UM_HFC_NPG; i++) {
			const uint64_t pg = (uint64_t)c * UM_HFC_NPG + i;
			const int mk = !!(atomic_load(&ch[c].made[i / 64]) >> (i % 64) & 1);
			n += used[pg];
			m += !!(atomic_load(&ch[c].map[i / 64]) >> (i % 64) & 1);
			made += mk;
			if (used[pg] && (!exists(pg) || !mk))
				bad |= 1;
		}
		const uint32_t w = atomic_load(&ch[c].w);
		if ((w & UM_HFC_CNT) != n || m != n || (w & UM_HFC_LOCK))
			bad |= 2;
		live += n != 0;
		all += n;
	}
	if (fstat(fd, &sb) || (uint64_t)sb.st_blocks * 512 > live * UM_HFC_SIZE ||
	    (uint64_t)sb.st_blocks * 512 != made * UM_HFC_PG)
		bad |= 4;
	if (atomic_load(&st.made) != made || atomic_load(&st.used) != all || made - all > AHEAD + over)
		bad |= 128;
	if (bad)
		printf("test_iphfc: %s: wrong (%d): %llu KiB in the file, %llu chunks in use, %llu pages made (counted %llu), "
		       "%llu in use (counted %llu)\n", when, bad, (unsigned long long)sb.st_blocks / 2, (unsigned long long)live,
		       (unsigned long long)made, (unsigned long long)atomic_load(&st.made), (unsigned long long)all,
		       (unsigned long long)atomic_load(&st.used));
	return bad;
}
static int check(const char *when)
{
	return check_over(when, 0);
}
static void *worker(void *arg)
{
	const unsigned t = (unsigned)(uintptr_t)arg;
	uint64_t s = 0x9e3779b97f4a7c15ull * (t + 1);
	for (int k = 0; k < 20000; k++) {
		const unsigned b = (unsigned)(xs(&s) % (NPG / BLK / NT)) * NT + t, a = (unsigned)(xs(&s) % BLK);
		const unsigned n = 1 + (unsigned)(xs(&s) % (BLK - a));
		const uint64_t p = (uint64_t)b * BLK + a;
		int all_used = 1, none = 1;
		for (unsigned i = 0; i < n; i++)
			all_used &= used[p + i], none &= !used[p + i];
		/* as the kernel does: a piece is filled while unused and punched while in use */
		if (none)
			step(p, n, 1, &s);
		else if (all_used)
			step(p, n, 0, &s);
	}
	return NULL;
}
/* the room as the fills see it; times in ns */
static int room_check(void)
{
	static struct um_hfc_room r;
	const uint64_t every = 100, old = 1000;
	int bad = 0;
	bad |= um_hfc_room_ok(&r, 5000, every, old, 10) != 0;          /* none yet: no room, and it asks */
	bad |= um_hfc_room_due(&r) != 1;
	bad |= um_hfc_room_due(&r) != 0;                               /* asked once, read once */
	um_hfc_room_put(&r, 50, 5010);
	bad |= um_hfc_room_ok(&r, 5005, every, old, 10) != 1;          /* read after this fill's clock: not old */
	bad |= um_hfc_room_ok(&r, 5100, every, old, 10) != 1 || um_hfc_room_due(&r) != 0;
	bad |= um_hfc_room_ok(&r, 5200, every, old, 10) != 1 || um_hfc_room_due(&r) != 1; /* older than every: asks */
	bad |= um_hfc_room_ok(&r, 5200, every, old, 60) != 0;          /* below the bar */
	bad |= um_hfc_room_ok(&r, 6100, every, old, 10) != 0;          /* older than old: no room */
	um_hfc_room_put(&r, 5, 6100);
	bad |= um_hfc_room_ok(&r, 6150, every, old, 10) != 0;
	if (bad)
		printf("test_iphfc: the room: wrong\n");
	return bad;
}
int main(void)
{
	uint64_t s = 1;
	fd = memfd_create("hfc", MFD_CLOEXEC);
	if (fd < 0 || ftruncate(fd, (off_t)(NPG * UM_HFC_PG)))
		return 2;
	view = mmap(NULL, NPG * UM_HFC_PG, PROT_NONE, MAP_SHARED, fd, 0);
	if (view == MAP_FAILED)
		return 2;
	int bad = room_check() ? 1024 : 0;
	/* boot: pages copied in count with no call */
	for (uint64_t p = 0; p < 7; p++) {               /* as the boot copies them: written */
		const uint64_t v = p + 1;
		if (pwrite(fd, &v, 8, (off_t)(p * UM_HFC_PG + 8)) != 8)
			return 2;
	}
	um_hfc_note(ch, &st, 0, 7 * UM_HFC_PG);
	memset(used, 1, 7);
	bad |= check("noted");
	atomic_store(&nofail, 1);
	/* free one, take one: chunk 9 made whole by its first page, then pages go and come again; no chunk call after the
	   first, and a page given back is made alone when it comes again */
	{
		const uint64_t c9 = 9 * UM_HFC_NPG;
		const unsigned k0 = atomic_load(&chunk_calls);
		if (um_hfc_fill(ch, &ops, &st, c9 * UM_HFC_PG, UM_HFC_PG, 1))
			bad |= 256;
		used[c9] = 1;
		(void)!pwrite(fd, &c9, 8, (off_t)(c9 * UM_HFC_PG + 8));
		const uint64_t pm0 = atomic_load(&st.page_made), nc0 = atomic_load(&st.no_call);
		for (unsigned r = 0; r < 100; r++) {
			step(c9 + 1 + r % 7, 1, 1, &s);
			step(c9 + 1 + r % 7, 1, 0, &s);
		}
		if (atomic_load(&chunk_calls) != k0 + 1 || atomic_load(&st.page_made) - pm0 != 100 - 7 ||
		    atomic_load(&st.no_call) - nc0 != 7)
			bad |= 256;
		bad |= check("free one, take one");
		step(c9, 1, 0, &s);
		bad |= check("free one, take one, all freed");
		if (bad & 256)
			printf("test_iphfc: free one, take one: %u chunk calls (want 1), %llu pieces made (want 93), %llu with no call "
			       "(want 7)\n", atomic_load(&chunk_calls) - k0, (unsigned long long)(atomic_load(&st.page_made) - pm0),
			       (unsigned long long)(atomic_load(&st.no_call) - nc0));
	}
	atomic_store(&nofail, 0);
	for (int k = 0; k < 3000 && !bad; k++) {
		const uint64_t p = xs(&s) % (NPG - 16);
		const unsigned n = 1 + (unsigned)(xs(&s) % 16);
		int all_used = 1, none = 1;
		for (unsigned i = 0; i < n; i++)
			all_used &= used[p + i], none &= !used[p + i];
		if (none)
			step(p, n, 1, &s);
		else if (all_used)
			step(p, n, 0, &s);
		bad |= check("one thread");
	}
	pthread_t th[NT];
	for (uintptr_t t = 0; t < NT; t++)
		if (pthread_create(&th[t], NULL, worker, (void *)t))
			return 2;
	for (int t = 0; t < NT; t++)
		pthread_join(th[t], NULL);
	bad |= check_over("four threads", NT * BLK);
	/* all pages go: nothing may stay in the file */
	atomic_store(&nofail, 1);
	for (uint64_t p = 0; p < NPG; p++)
		if (used[p])
			step(p, 1, 0, &s);
	struct stat sb;
	if (fstat(fd, &sb) || sb.st_blocks != 0)
		bad |= 8;
	bad |= check("all free");
	/* the bound: the first page of five empty chunks; three are made whole (511 pages ahead each), two alone */
	{
		const uint64_t cut0 = atomic_load(&st.ahead_cut);
		for (uint64_t c = 10; c < 15; c++)
			if (um_hfc_fill(ch, &ops, &st, c * UM_HFC_NPG * UM_HFC_PG, UM_HFC_PG, 1))
				bad |= 512;
			else
				used[c * UM_HFC_NPG] = 1, (void)!pwrite(fd, &c, 8, (off_t)(c * UM_HFC_SIZE + 8));
		if (atomic_load(&st.ahead_cut) - cut0 != 2 || fstat(fd, &sb) || (uint64_t)sb.st_blocks != (3 * UM_HFC_NPG + 2) * 8)
			bad |= 512;
		bad |= check("the bound");
		for (uint64_t c = 10; c < 15; c++)
			step(c * UM_HFC_NPG, 1, 0, &s);
		bad |= check("the bound, freed");
	}
	printf("test_iphfc: chunks made %llu, pieces made alone %llu, fills with no call %llu, chunks punched %llu, pieces "
	       "punched %llu, chunks not made for the bound %llu, %u failures, %s\n",
	       (unsigned long long)st.chunk_made,
	       (unsigned long long)st.page_made, (unsigned long long)st.no_call, (unsigned long long)st.whole_punched,
	       (unsigned long long)st.page_punched,
	       (unsigned long long)st.ahead_cut, atomic_load(&fails), bad ? "WRONG" : "right");
	return bad || atomic_load(&fails) || !st.chunk_made || !st.page_made || !st.no_call || !st.whole_punched ||
	       !st.ahead_cut;
}
