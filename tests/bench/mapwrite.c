/*
 * mapwrite CASE PROGRAMS N: many programs change the same files, and no change may get lost or come late.
 *   map PROGRAMS N    all programs map one file shared. Each has two records of its own in every page, next to those of
 *                     the others. N times, page by page: it writes one record with pwrite and must see it in its mapping
 *                     at once, and it stores the other through the mapping and must read it back with pread. Both
 *                     records must still hold the value of the round before.
 *   grow PROGRAMS N   each program has a few files. N times: open one by name, append a number, close. A second program
 *                     asks for the size by name all the time: it must never get smaller.
 *   older 1 N         N files: what a private mapping shows while a shared one of the same file is written and locked.
 * In the end every byte is checked with pread, and for "map" in a new mapping too.
 * Lines: "@@MW ..."; the last one has PASS or FAIL.
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#include "darwin.h"
int unlink(const char *);
int rmdir(const char *);
ssize_t pread(int, void *, size_t, off_t);
ssize_t pwrite(int, const void *, size_t, off_t);
int mlock(const void *, size_t);
int msync(void *, size_t, int);
#define O_APPEND 0x0008
#ifndef MS_SYNC
#define MS_SYNC 0x0010
#endif
#define PAGE 4096ul
#define PAGES 16ul
#define MOST 128ul                      /* programs: two records of 16 bytes each fill a page */
#define FILES 8ul
struct rec {
	uint64_t round, who;
};
static struct {
	volatile uint64_t go, ready, stop;
	uint64_t late_map, late_read, lost, io, shrunk, asked, end;
} *g;
static char top[64];

static void add(uint64_t *at, uint64_t v)
{
	if (v != 0)
		__atomic_fetch_add(at, v, __ATOMIC_RELAXED);
}

static size_t where(size_t page, size_t id, size_t kind)
{
	return page * PAGE + (2 * id + kind) * sizeof(struct rec);
}

static int same(const struct rec *r, uint64_t round, uint64_t who)
{
	return r->round == round && r->who == who;
}

static struct rec look(const char *m, size_t at)
{
	const volatile struct rec *const v = (const volatile struct rec *)(const volatile void *)(m + at);

	return (struct rec){ v->round, v->who };
}

static void begin(void)
{
	__atomic_fetch_add(&g->ready, 1, __ATOMIC_SEQ_CST);
	while (g->go == 0)
		usleep(1000);
}

static void map(const char *path, size_t id, size_t n)
{
	const int fd = open(path, O_RDWR);
	char *const m = fd < 0 ? MAP_FAILED : mmap(NULL, PAGES * PAGE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	uint64_t late_map = 0, late_read = 0, lost = 0, io = 0;

	if (m == MAP_FAILED)
		_exit(21);
	begin();
	for (size_t i = 1; i <= n; i++) {
		for (size_t p = 0; p < PAGES; p++) {
			const size_t w = where(p, id, 0), s = where(p, id, 1);
			const struct rec now = { i, id + 1 };
			struct rec r = look(m, w), back = { 0, 0 };

			lost += i > 1 && !same(&r, i - 1, id + 1);
			r = look(m, s);
			lost += i > 1 && !same(&r, i - 1, id + 1);
			io += pwrite(fd, &now, sizeof(now), (off_t)w) != (ssize_t)sizeof(now);
			r = look(m, w);
			late_map += !same(&r, i, id + 1);
			*(volatile struct rec *)(volatile void *)(m + s) = now;
			io += pread(fd, &back, sizeof(back), (off_t)s) != (ssize_t)sizeof(back);
			late_read += !same(&back, i, id + 1);
		}
	}
	add(&g->late_map, late_map);
	add(&g->late_read, late_read);
	add(&g->lost, lost);
	add(&g->io, io);
	(void)munmap(m, PAGES * PAGE);
	(void)close(fd);
}

static void file_of(char *b, size_t len, size_t id, size_t f)
{
	(void)snprintf(b, len, "%s/g-%lu-%lu", top, id, f);
}

static void grow(size_t id, size_t n)
{
	char a[128];
	uint64_t io = 0;

	begin();
	for (size_t i = 0; i < n; i++) {
		const uint64_t v = i + 1;

		file_of(a, sizeof(a), id, i % FILES);
		const int fd = open(a, O_WRONLY | O_APPEND);
		io += fd < 0 || write(fd, &v, sizeof(v)) != (ssize_t)sizeof(v);
		if (fd >= 0)
			(void)close(fd);
	}
	add(&g->io, io);
}

/* the size of each file, by name; struct stat has 144 bytes, st_size at 96 */
static void ask(size_t programs)
{
	uint64_t *const old = mmap(NULL, MOST * FILES * sizeof(*old), PROT_READ | PROT_WRITE,
	    MAP_PRIVATE | MAP_ANON, -1, 0);
	uint64_t st[32], shrunk = 0, asked = 0, io = 0;
	char a[128];

	if (old == MAP_FAILED)
		_exit(22);
	while (g->stop == 0) {
		for (size_t k = 0; k < programs * FILES; k++) {
			file_of(a, sizeof(a), k / FILES, k % FILES);
			if (stat(a, st) != 0) {
				io++;
				continue;
			}
			shrunk += st[12] < old[k];
			old[k] = st[12];
			asked++;
		}
	}
	add(&g->shrunk, shrunk);
	add(&g->asked, asked);
	add(&g->io, io);
}

static uint64_t check_map(const char *path, size_t programs, size_t n)
{
	const int fd = open(path, O_RDONLY);
	const char *const m = fd < 0 ? MAP_FAILED : mmap(NULL, PAGES * PAGE, PROT_READ, MAP_SHARED, fd, 0);
	uint64_t bad = 0;

	if (m == MAP_FAILED)
		return 1;
	for (size_t p = 0; p < PAGES; p++) {
		for (size_t k = 0; k < 2 * MOST; k++) {
			const size_t at = where(p, k / 2, k % 2);
			const uint64_t round = k / 2 < programs ? n : 0, who = k / 2 < programs ? k / 2 + 1 : 0;
			struct rec r = look(m, at), f = { ~0ul, ~0ul };

			bad += !same(&r, round, who);
			bad += pread(fd, &f, sizeof(f), (off_t)at) != (ssize_t)sizeof(f) || !same(&f, round, who);
		}
	}
	(void)munmap((void *)(uint64_t)m, PAGES * PAGE);
	(void)close(fd);
	return bad;
}

static uint64_t check_grow(size_t programs, size_t n)
{
	char a[128];
	uint64_t bad = 0;

	for (size_t k = 0; k < programs * FILES; k++) {
		file_of(a, sizeof(a), k / FILES, k % FILES);
		const int fd = open(a, O_RDONLY);
		uint64_t v = 0, want = k % FILES + 1;

		for (; want <= n; want += FILES)
			bad += read(fd, &v, sizeof(v)) != (ssize_t)sizeof(v) || v != want;
		bad += read(fd, &v, sizeof(v)) != 0;
		(void)close(fd);
		bad += unlink(a) != 0;
	}
	return bad;
}

/*
 * One new file for each round, all its bytes at the host: a shared mapping s that stores, then two private ones, p that
 * may be written and q that may not, and a shared one m that only reads. mlock on s makes XNU take the file's pages
 * itself. A page of p and q may show each store at once or never, but not later, and never an older value than before.
 * m must show each store at once.
 */
static uint64_t older(size_t n)
{
	static char one[PAGE];
	uint64_t back = 0, late = 0, behind = 0, io = 0, seen[2] = { 0, 0 };
	char a[128];

	*(uint64_t *)(void *)one = 1;
	for (size_t i = 0; i < n; i++) {
		(void)snprintf(a, sizeof(a), "%s/o-%lu", top, i);
		int fd = open(a, O_RDWR | O_CREAT | O_EXCL, 0600);
		for (size_t k = 0; k < PAGES; k++)
			io += fd < 0 || pwrite(fd, one, PAGE, (off_t)(k * PAGE)) != (ssize_t)PAGE;
		(void)close(fd);
		fd = open(a, O_RDWR);
		const int ro = open(a, O_RDONLY);
		char *const s = mmap(NULL, PAGES * PAGE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
		for (size_t k = 0; k < PAGES && s != MAP_FAILED; k++)
			*(volatile uint64_t *)(volatile void *)(s + k * PAGE) = 1;
		const char *const v[2] = {
			mmap(NULL, PAGES * PAGE, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, 0),
			mmap(NULL, PAGES * PAGE, PROT_READ, MAP_PRIVATE, ro, 0),
		};
		const char *const m = mmap(NULL, PAGES * PAGE, PROT_READ, MAP_SHARED, ro, 0);
		uint64_t was[2][PAGES];

		if (s == MAP_FAILED || v[0] == MAP_FAILED || v[1] == MAP_FAILED || m == MAP_FAILED)
			return io + 1;
		/* of four private pages two are read before the lock, one after it, one after the next store */
		for (size_t k = 0; k < 2 * PAGES; k++)
			was[k % 2][k / 2] = k / 2 % 2 == 0 ? look(v[k % 2], k / 2 * PAGE).round : 1;
		io += mlock(s, PAGES * PAGE) != 0;
		for (size_t k = 0; k < PAGES; k++) {
			for (size_t w = 0; w < 2; w++)
				back += was[w][k] != 1 || (k % 4 != 3 && look(v[w], k * PAGE).round != 1);
			*(volatile uint64_t *)(volatile void *)(s + k * PAGE) = 2;
			for (size_t w = 0; w < 2; w++) {
				was[w][k] = look(v[w], k * PAGE).round;
				back += was[w][k] < 1;
			}
		}
		for (size_t k = 0; k < PAGES; k++)
			behind += look(m, k * PAGE).round != 2;
		io += msync(s, PAGES * PAGE, MS_SYNC) != 0;
		for (size_t k = 0; k < PAGES; k++) {
			for (size_t w = 0; w < 2; w++) {
				const uint64_t now = look(v[w], k * PAGE).round;

				back += now < was[w][k];
				late += now > was[w][k];
				seen[w] += now == 2;
			}
			behind += look(m, k * PAGE).round != 2;
		}
		for (size_t w = 0; w < 2; w++)
			(void)munmap((void *)(uint64_t)v[w], PAGES * PAGE);
		(void)munmap((void *)(uint64_t)m, PAGES * PAGE);
		(void)munmap(s, PAGES * PAGE);
		(void)close(fd);
		(void)close(ro);
		io += unlink(a) != 0;
	}
	dprintf(1, "@@MW private: older than before %lu, later than the store %lu, new in the end %lu and %lu of %lu; "
	    "shared: late %lu; calls failed %lu\n", back, late, seen[0], seen[1], n * PAGES, behind, io);
	return back + late + behind + io;
}

int main(int argc, char **argv)
{
	const size_t n = argc == 4 ? (size_t)strtol(argv[2], NULL, 10) : 0;
	const size_t each = argc == 4 ? (size_t)strtol(argv[3], NULL, 10) : 0;
	const int mapped = argc == 4 && strcmp(argv[1], "map") == 0;
	const int old = argc == 4 && strcmp(argv[1], "older") == 0;
	char path[96];
	size_t started = 0;
	uint64_t odd = 0, made = 0;
	pid_t other = 0;

	g = mmap(NULL, sizeof(*g), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANON, -1, 0);
	if (argc != 4 || (!mapped && !old && strcmp(argv[1], "grow") != 0) || n < 1 ||
	    n > (old ? 1 : MOST) || each < 1 ||
	    each > 1u << 20 || g == MAP_FAILED) {
		dprintf(2, "usage: mapwrite map|grow PROGRAMS N | older 1 N\n");
		return 2;
	}
	(void)snprintf(top, sizeof(top), "/private/var/tmp/mapwrite-%d", getpid());
	(void)snprintf(path, sizeof(path), "%s/map", top);
	made += mkdir(top, 0700) != 0;
	if (old) {
		const uint64_t bad = made + older(each) + (rmdir(top) != 0);

		dprintf(1, "@@MW older 1 %lu: %s\n", each, bad ? "FAIL" : "PASS");
		return bad != 0;
	}
	for (size_t k = 0; k < (mapped ? 1 : n * FILES); k++) {
		if (!mapped)
			file_of(path, sizeof(path), k / FILES, k % FILES);
		const int fd = open(path, O_RDWR | O_CREAT | O_EXCL, 0600);
		made += fd < 0 || (mapped && ftruncate(fd, (off_t)(PAGES * PAGE)) != 0);
		if (fd >= 0)
			(void)close(fd);
	}
	if (made != 0) {
		dprintf(1, "@@MW no files\n@@MW %s %lu %lu: FAIL\n", argv[1], n, each);
		return 1;
	}
	if (!mapped && (other = fork()) == 0) {
		ask(n);
		_exit(0);
	}
	for (; started < n; started++) {
		const pid_t c = fork();
		if (c == 0) {
			if (mapped)
				map(path, started, each);
			else
				grow(started, each);
			_exit(0);
		}
		if (c < 0)
			break;
	}
	/* a program that could not map its file has ended: do not wait for it for ever */
	for (size_t i = 0; i < 30000 && g->ready < started; i++)
		usleep(1000);
	g->go = 1;
	for (size_t i = 0; i < started; i++) {
		int st = -1;
		pid_t c;
		do {
			c = waitpid(-1, &st, 0);
		} while (c == other && c > 0 && ++odd != 0);    /* the one that asks must not end yet */
		odd += c < 0 || st != 0;
	}
	g->stop = 1;
	if (other > 0 && odd == 0) {
		int st = -1;
		odd += waitpid(other, &st, 0) != other || st != 0;
	}
	g->end = mapped ? check_map(path, started, each) : check_grow(started, each);
	if (mapped)
		odd += unlink(path) != 0;
	odd += rmdir(top) != 0;
	dprintf(1, "@@MW write late in the mapping %lu, store late in a read %lu, lost %lu, smaller %lu of %lu, "
	    "wrong at the end %lu, calls failed %lu, ended oddly %lu\n", g->late_map, g->late_read, g->lost, g->shrunk,
	    g->asked, g->end, g->io, odd);
	const int bad = g->late_map + g->late_read + g->lost + g->shrunk + g->end + g->io + odd != 0 || other < 0 ||
	    started != n || (!mapped && g->asked == 0);
	dprintf(1, "@@MW %s %lu %lu: %s\n", argv[1], n, each, bad ? "FAIL" : "PASS");
	return bad;
}
