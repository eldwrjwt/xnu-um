/*
 * What um_fs, um_fs_ro, um_fs_priv and um_cfile ask of Linux, under memory pressure, on whatever Linux runs the test:
 *   shared  a file mapped shared, read-only and with MADV_RANDOM as well: read in, reclaimed, read again; written
 *           through the mapping, reclaimed, read back with pread
 *   private a file mapped private: the pages written through the mapping keep their bytes, the others show what a
 *           later pwrite put into the file, before and after a reclaim
 *   ranges  a memfd in 2 MiB ranges, as the heap file: each populated (MADV_POPULATE_WRITE), filled, reclaimed, checked,
 *           given back (a hole) and checked for zeros and for the space given back
 * Reclaim is MADV_PAGEOUT on the mapping and POSIX_FADV_DONTNEED on the file. When the test's own cgroup has a memory
 * limit below 2 GiB, a file larger than that limit is written and read back twice, so that Linux has to reclaim by
 * itself (over_limit). Only the contents are judged, and that the second of these writers gets through; how much was reclaimed is printed (it depends on the kernel and on swap).
 * A call the kernel does not have (older than 5.4 or 5.14) is reported and its step left out.
 *   test-linuxmem [DIR]   DIR [.]: where the file is made (O_TMPFILE, or a name removed at once); at most 2 GiB in all
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#ifndef MADV_PAGEOUT
#define MADV_PAGEOUT 21
#endif
#ifndef MADV_POPULATE_WRITE
#define MADV_POPULATE_WRITE 23
#endif
#define PG 4096ul
#define FILE_MB 128ul
#define PRIV_MB 32ul
#define RANGES 32ul                     /* of 2 MiB: 64 MiB */
#define RANGE (2ul << 20)

static int g_bad, g_pageout = 1;

static uint64_t pat(uint64_t off, uint64_t gen)
{
	return (off * 0x9e3779b97f4a7c15ull) ^ (gen << 56) ^ 0x5bd1e995ull;
}

/* how many of the words at each page start are not what gen says; every page is checked at 8 places */
static unsigned long check(const char *what, const volatile uint64_t *p, uint64_t bytes, uint64_t base, uint64_t gen)
{
	unsigned long wrong = 0;
	for (uint64_t off = 0; off < bytes; off += PG)
		for (uint64_t k = 0; k < PG; k += PG / 8)
			if (p[(off + k) / 8] != pat(base + off + k, gen))
				wrong++;
	if (wrong != 0) {
		printf("FAIL %s: %lu words wrong\n", what, wrong);
		g_bad = 1;
	}
	return wrong;
}

static void fill(uint64_t *p, uint64_t bytes, uint64_t base, uint64_t gen)
{
	for (uint64_t off = 0; off < bytes; off += 8)
		p[off / 8] = pat(base + off, gen);
}

static unsigned long resident(void *p, uint64_t bytes)
{
	unsigned char *v = malloc(bytes / PG);
	unsigned long n = 0;
	if (v == NULL || mincore(p, bytes, v) != 0) {
		free(v);
		return ~0ul;
	}
	for (uint64_t i = 0; i < bytes / PG; i++)
		n += v[i] & 1;
	free(v);
	return n;
}

static void reclaim(const char *what, int fd, void *p, uint64_t bytes)
{
	const unsigned long before = resident(p, bytes);
	if (g_pageout && madvise(p, bytes, MADV_PAGEOUT) != 0) {
		printf("%s: MADV_PAGEOUT: %s; left out from here on\n", what, strerror(errno));
		g_pageout = 0;
	}
	if (fd >= 0) {
		(void)msync(p, bytes, MS_SYNC);
		(void)fdatasync(fd);
		(void)posix_fadvise(fd, 0, 0, POSIX_FADV_DONTNEED);
	}
	printf("%s: resident pages %lu before the reclaim, %lu after\n", what, before, resident(p, bytes));
}

static int make_file(const char *dir)
{
	int fd = open(dir, O_TMPFILE | O_RDWR | O_CLOEXEC, 0600);
	if (fd >= 0)
		return fd;
	char name[4096];
	snprintf(name, sizeof(name), "%s/test-linuxmem.XXXXXX", dir);
	fd = mkstemp(name);
	if (fd >= 0)
		(void)unlink(name);             /* the test's own file, made just now */
	return fd;
}

static int write_all(int fd, uint64_t bytes, uint64_t gen)
{
	static uint64_t buf[(1u << 20) / 8];
	for (uint64_t off = 0; off < bytes; off += sizeof(buf)) {
		fill(buf, sizeof(buf), off, gen);
		if (pwrite(fd, buf, sizeof(buf), (off_t)off) != (ssize_t)sizeof(buf))
			return -1;
	}
	return fdatasync(fd);
}

/* a number of the test's own cgroup (v2): the first in the file, or the one after key at the start of a line; 0: none
 * or not known */
static uint64_t cg_number(const char *file, const char *key)
{
	char line[4096], path[4200];
	uint64_t v = 0;
	FILE *f = fopen("/proc/self/cgroup", "r");
	if (f == NULL)
		return 0;
	path[0] = '\0';
	while (fgets(line, sizeof(line), f) != NULL)
		if (strncmp(line, "0::", 3) == 0) {
			line[strcspn(line, "\n")] = '\0';
			snprintf(path, sizeof(path), "/sys/fs/cgroup%s/%s", line + 3, file);
		}
	fclose(f);
	if (path[0] == '\0' || (f = fopen(path, "r")) == NULL)
		return 0;
	const size_t n = strlen(key);
	while (fgets(line, sizeof(line), f) != NULL)
		if (strncmp(line, key, n) == 0) {
			if (sscanf(line + n, "%lu", &v) != 1)
				v = 0;
			break;
		}
	fclose(f);
	return v;
}

static double seconds(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return (double)t.tv_sec + (double)t.tv_nsec / 1e9;
}

#define WINDOW (32ull << 20)

/* A child writes the file, so that the test outlives it when Linux kills it. window: each WINDOW bytes written are sent
 * to the disk at once, and the ones before them are waited for, so at most two windows are not on the disk yet.
 * 0: written; 1: killed by the OOM killer; -1: anything else (said) */
static int write_big(const char *what, int fd, uint64_t bytes, int window)
{
	static uint64_t buf[(1u << 20) / 8];
	volatile uint64_t *const at = mmap(NULL, PG, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	const uint64_t kills = cg_number("memory.events", "oom_kill ");
	const double t0 = seconds();
	int st = 0;

	if (at == MAP_FAILED) {
		printf("FAIL %s: mmap: %s\n", what, strerror(errno));
		return -1;
	}
	const pid_t pid = fork();
	if (pid == 0) {
		const int adj = open("/proc/self/oom_score_adj", O_WRONLY | O_CLOEXEC);
		if (adj < 0 || write(adj, "1000", 4) != 4)      /* this one first, not the test */
			_exit(3);
		for (uint64_t off = 0; off < bytes; off += sizeof(buf)) {
			fill(buf, sizeof(buf), off, 3);
			errno = 0;
			const ssize_t n = pwrite(fd, buf, sizeof(buf), (off_t)off);
			if (n != (ssize_t)sizeof(buf)) {
				printf("FAIL %s: write at %lu MiB: %zd of %zu bytes%s%s\n", what, (unsigned long)(off >> 20), n,
				    sizeof(buf), n < 0 ? ": " : "", n < 0 ? strerror(errno) : "");
				_exit(2);
			}
			*at = off + sizeof(buf);
			if (!window || *at % WINDOW != 0)
				continue;
			const off_t now = (off_t)(*at - WINDOW);
			if (sync_file_range(fd, now, WINDOW, SYNC_FILE_RANGE_WRITE) != 0 ||
			    (now != 0 && sync_file_range(fd, now - (off_t)WINDOW, WINDOW, SYNC_FILE_RANGE_WAIT_BEFORE |
			    SYNC_FILE_RANGE_WRITE | SYNC_FILE_RANGE_WAIT_AFTER) != 0)) {
				printf("FAIL %s: sync_file_range at %lu MiB: %s\n", what, (unsigned long)(now >> 20), strerror(errno));
				_exit(2);
			}
		}
		_exit(0);
	}
	if (pid < 0 || waitpid(pid, &st, 0) != pid) {
		printf("FAIL %s: fork or wait: %s\n", what, strerror(errno));
		munmap((void *)at, PG);
		return -1;
	}
	const unsigned long mb = (unsigned long)(*at >> 20);
	const double t = seconds() - t0;
	munmap((void *)at, PG);
	if (WIFEXITED(st) && WEXITSTATUS(st) == 0) {
		printf("%s: all %lu MiB written in %.1f s\n", what, mb, t);
		return 0;
	}
	if (WIFSIGNALED(st) && WTERMSIG(st) == SIGKILL && cg_number("memory.events", "oom_kill ") > kills) {
		printf("%s: killed by the OOM killer after %lu of %lu MiB, %.1f s\n", what, mb, (unsigned long)(bytes >> 20), t);
		return 1;
	}
	printf("FAIL %s: the writer ended with wait status 0x%x after %lu MiB\n", what, st, mb);
	return -1;
}

/* A file larger than the cgroup's limit, so that Linux has to reclaim by itself.
 * Written without a flush first: Linux can end such a writer, when nearly all of the limit is file data not yet on the
 * disk (docs/known-issues.md). That is Linux's doing and depends on the disk's speed: said, not judged. Then written in
 * windows, which has to get through, and read back. */
static void over_limit(uint64_t limit, const char *dir)
{
	static uint64_t buf[(1u << 20) / 8];
	const uint64_t more = limit + (64ull << 20);
	unsigned long wrong = 0;

	for (int window = 0; window < 2; window++) {
		const char *const what = window ? "under the cgroup limit, written in windows" :
		    "under the cgroup limit, written without a flush";
		const int fd = make_file(dir);
		if (fd < 0) {
			printf("FAIL %s: no file: %s\n", what, strerror(errno));
			g_bad = 1;
			return;
		}
		const int r = write_big(what, fd, more, window);
		if (r == 1 && window)
			printf("FAIL %s: this has to get through\n", what);
		g_bad |= r < 0 || (r == 1 && window);
		for (uint64_t off = 0; r == 0 && off < more; off += sizeof(buf)) {
			errno = 0;
			const ssize_t n = pread(fd, buf, sizeof(buf), (off_t)off);
			if (n != (ssize_t)sizeof(buf)) {
				printf("FAIL %s: read at %lu MiB: %zd of %zu bytes%s%s\n", what, (unsigned long)(off >> 20), n,
				    sizeof(buf), n < 0 ? ": " : "", n < 0 ? strerror(errno) : "");
				g_bad = 1;
				break;
			}
			for (uint64_t k = 0; k < sizeof(buf); k += PG)
				wrong += buf[k / 8] != pat(off + k, 3);
		}
		close(fd);
	}
	if (wrong != 0) {
		printf("FAIL under the cgroup limit: %lu pages read back wrong\n", wrong);
		g_bad = 1;
	}
}

static void shared(int fd, uint64_t limit, const char *dir)
{
	const uint64_t bytes = FILE_MB << 20;
	if (write_all(fd, bytes, 1) != 0) {
		printf("FAIL shared: writing the file: %s\n", strerror(errno));
		g_bad = 1;
		return;
	}
	/* one mapping at a time: MADV_PAGEOUT leaves a page that another mapping has too */
	uint64_t *ro = mmap(NULL, bytes, PROT_READ, MAP_SHARED, fd, 0), *rnd = MAP_FAILED, *rw = MAP_FAILED;
	if (ro == MAP_FAILED) {
		printf("FAIL shared: mmap: %s\n", strerror(errno));
		g_bad = 1;
		return;
	}
	check("shared read-only, first read", ro, bytes, 0, 1);
	reclaim("shared read-only", fd, ro, bytes);
	check("shared read-only, after the reclaim", ro, bytes, 0, 1);
	munmap(ro, bytes);
	rnd = mmap(NULL, bytes, PROT_READ, MAP_SHARED, fd, 0);
	if (rnd == MAP_FAILED) {
		printf("FAIL shared: mmap: %s\n", strerror(errno));
		g_bad = 1;
		return;
	}
	(void)madvise(rnd, bytes, MADV_RANDOM);
	check("shared MADV_RANDOM, first read", rnd, bytes, 0, 1);
	reclaim("shared MADV_RANDOM", fd, rnd, bytes);
	check("shared MADV_RANDOM, after the reclaim", rnd, bytes, 0, 1);
	if (limit != 0 && limit < (2ull << 30)) {
		over_limit(limit, dir);
		check("shared MADV_RANDOM, after Linux's own reclaim", rnd, bytes, 0, 1);
	}
	munmap(rnd, bytes);
	rw = mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	if (rw == MAP_FAILED) {
		printf("FAIL shared: mmap: %s\n", strerror(errno));
		g_bad = 1;
		return;
	}
	fill(rw, bytes, 0, 2);                  /* written through the mapping, read back from the file */
	reclaim("shared writable", fd, rw, bytes);
	static uint64_t buf[PG / 8];
	unsigned long wrong = 0;
	for (uint64_t off = 0; off < bytes; off += PG)
		if (pread(fd, buf, PG, (off_t)off) != (ssize_t)PG || buf[0] != pat(off, 2) || buf[PG / 8 - 1] != pat(off + PG - 8, 2))
			wrong++;
	if (wrong != 0) {
		printf("FAIL shared writable: %lu pages of the file are not what the mapping wrote\n", wrong);
		g_bad = 1;
	}
	munmap(rw, bytes);
	ro = mmap(NULL, bytes, PROT_READ, MAP_SHARED, fd, 0);
	if (ro != MAP_FAILED) {
		check("shared read-only, sees the writes", ro, bytes, 0, 2);
		munmap(ro, bytes);
	}
}

static void private(int fd)
{
	const uint64_t bytes = PRIV_MB << 20;
	if (write_all(fd, bytes, 4) != 0) {
		printf("FAIL private: writing the file: %s\n", strerror(errno));
		g_bad = 1;
		return;
	}
	uint64_t *p = mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, 0);
	if (p == MAP_FAILED) {
		printf("FAIL private: mmap: %s\n", strerror(errno));
		g_bad = 1;
		return;
	}
	check("private, first read", p, bytes, 0, 4);
	for (uint64_t off = 0; off < bytes; off += 2 * PG)
		fill(p + off / 8, PG, off, 5);  /* every other page: a private copy */
	if (write_all(fd, bytes, 6) != 0) {     /* the file changes under the mapping */
		printf("FAIL private: writing the file again: %s\n", strerror(errno));
		g_bad = 1;
	}
	for (int round = 0; round < 2; round++) {
		unsigned long wrong = 0;
		if (round == 1)
			reclaim("private", fd, p, bytes);
		for (uint64_t off = 0; off < bytes; off += PG) {
			const uint64_t gen = (off / PG) % 2 == 0 ? 5 : 6;
			wrong += p[off / 8] != pat(off, gen) || p[(off + PG - 8) / 8] != pat(off + PG - 8, gen);
		}
		if (wrong != 0) {
			printf("FAIL private%s: %lu pages wrong (own copies kept, the rest as the file)\n",
			    round ? ", after the reclaim" : "", wrong);
			g_bad = 1;
		}
	}
	munmap(p, bytes);
}

static void ranges(void)
{
	const uint64_t bytes = RANGES * RANGE;
	int fd = memfd_create("test-linuxmem", MFD_CLOEXEC);
	struct stat st;
	if (fd < 0 || ftruncate(fd, (off_t)bytes) != 0) {
		printf("FAIL ranges: memfd: %s\n", strerror(errno));
		g_bad = 1;
		return;
	}
	uint64_t *p = mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	if (p == MAP_FAILED) {
		printf("FAIL ranges: mmap: %s\n", strerror(errno));
		g_bad = 1;
		close(fd);
		return;
	}
	for (uint64_t i = 0; i < RANGES; i++) {
		uint64_t *r = p + i * RANGE / 8;
		if (madvise(r, RANGE, MADV_POPULATE_WRITE) != 0) {
			printf("ranges: MADV_POPULATE_WRITE: %s; ranges left out\n", strerror(errno));
			goto out;
		}
		fill(r, RANGE, i * RANGE, 7);
	}
	reclaim("ranges", -1, p, bytes);
	check("ranges, after the reclaim", p, bytes, 0, 7);
	(void)fstat(fd, &st);
	const unsigned long long held = (unsigned long long)st.st_blocks * 512;
	for (uint64_t i = 0; i < RANGES; i += 2)        /* every other range given back */
		if (fallocate(fd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, (off_t)(i * RANGE), (off_t)RANGE) != 0) {
			printf("FAIL ranges: hole: %s\n", strerror(errno));
			g_bad = 1;
		}
	(void)fstat(fd, &st);
	printf("ranges: %llu MiB held before the holes, %llu after\n", held >> 20,
	    (unsigned long long)st.st_blocks * 512 >> 20);
	if ((unsigned long long)st.st_blocks * 512 > held - (RANGES / 2) * RANGE) {
		printf("FAIL ranges: the holes gave nothing back\n");
		g_bad = 1;
	}
	unsigned long wrong = 0;
	for (uint64_t i = 0; i < RANGES; i++)
		for (uint64_t off = 0; off < RANGE; off += PG) {
			const uint64_t w = p[(i * RANGE + off) / 8];
			wrong += i % 2 == 0 ? w != 0 : w != pat(i * RANGE + off, 7);
		}
	if (wrong != 0) {
		printf("FAIL ranges: %lu pages wrong after the holes (zeros in the holes, the rest kept)\n", wrong);
		g_bad = 1;
	}
	for (uint64_t i = 0; i < RANGES; i += 2) {      /* populated again, as a range taken again */
		uint64_t *r = p + i * RANGE / 8;
		if (madvise(r, RANGE, MADV_POPULATE_WRITE) != 0)
			g_bad = 1;
		fill(r, RANGE, i * RANGE, 8);
	}
	reclaim("ranges again", -1, p, bytes);
	wrong = 0;
	for (uint64_t i = 0; i < RANGES; i++)
		wrong += p[i * RANGE / 8] != pat(i * RANGE, i % 2 == 0 ? 8 : 7);
	if (wrong != 0) {
		printf("FAIL ranges: %lu ranges wrong after they were taken again\n", wrong);
		g_bad = 1;
	}
out:
	munmap(p, bytes);
	close(fd);
}

int main(int argc, char **argv)
{
	const char *dir = argc > 1 ? argv[1] : ".";
	struct utsname u;
	const uint64_t limit = cg_number("memory.max", "");

	setvbuf(stdout, NULL, _IOLBF, 0);
	(void)uname(&u);
	printf("test-linuxmem: Linux %s %s, cgroup memory limit %s%lu MiB\n", u.release, u.machine,
	    limit == 0 ? "none " : "", (unsigned long)(limit >> 20));
	const int fd = make_file(dir);
	if (fd < 0) {
		printf("FAIL: no file in %s: %s\n", dir, strerror(errno));
		return 1;
	}
	shared(fd, limit, dir);
	if (ftruncate(fd, 0) != 0)
		g_bad = 1;
	private(fd);
	close(fd);
	ranges();
	printf("test-linuxmem: %s\n", g_bad ? "FAIL" : "PASS");
	return g_bad;
}
