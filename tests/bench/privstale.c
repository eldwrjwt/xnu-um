/*
 * privstale [FILE...]: a private mapping of a file must show what another descriptor writes into the file, in the pages
 * it did not change itself. For each FILE (default /private/etc/services; files of the root's lower layer, shorter ones
 * are left out) the test and a child program each map the file private from a descriptor open for reading, read four
 * blocks of 16 KiB and change byte 7 of block 0 through the mapping. Then the test opens the file for writing and
 * writes a new pattern into blocks 1 to 3. As macOS has it, blocks 1 to 3 show the pattern as soon as write() has
 * returned: in the test's mapping, in the child's, which looks when the test tells it, and in a child the child forks
 * then. Block 0 keeps its change in each, and the file keeps its byte. Afterwards the old bytes are written back.
 * With um_fs_priv=1 the mappings belong to Linux; when the file is copied up out of the lower layer, Linux keeps them
 * on the lower file and they would show the old bytes for ever, unless the kernel takes them back in time. Each file
 * can show this once only: the first run copies it up. Needs root and a test kernel (machdep.um.fs): a file for which
 * priv_ranges did not go up by 2 tested nothing; no file tested at all is a failure.
 * Lines: "@@PS ..."; the last one has PASS or FAIL.
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#include "darwin.h"
ssize_t pread(int, void *, size_t, off_t);
ssize_t pwrite(int, const void *, size_t, off_t);
int sysctlbyname(const char *, void *, size_t *, void *, size_t);
#define BLK 16384ul                     /* a page on arm64, four on x86_64 */
#define NB 4ul
#define NEW 0x01                        /* never in a text file */
#define MINE 0x02
static char text[4096];
static char old[NB][BLK];
static char buf[BLK];
static volatile unsigned sink;

/* the number behind tag in machdep.um.fs, -1: not there */
static long figure(const char *tag)
{
	size_t n = sizeof(text) - 1;

	if (sysctlbyname("machdep.um.fs", text, &n, NULL, 0) != 0)
		return -1;
	text[n] = 0;
	for (const char *p = text; *p != 0; p++) {
		size_t k = 0;
		while (tag[k] != 0 && p[k] == tag[k])
			k++;
		if (tag[k] == 0)
			return strtol(p + k, NULL, 10);
	}
	return -1;
}

/* blocks 1 to 3 that do not show the new pattern all through (0-3), and 4 if block 0 lost its change */
static int wrong(const volatile char *p)
{
	int n = 0;

	for (size_t b = 1; b < NB; b++) {
		size_t k = 0;
		while (k < BLK && p[b * BLK + k] == NEW)
			k++;
		n += k != BLK;
	}
	return n + (p[7] != MINE) * 4;
}

static int same(const char *a, const char *b)
{
	size_t k = 0;

	while (k < BLK && a[k] == b[k])
		k++;
	return k == BLK;
}

/* the file mapped private, read, block 0 changed; NULL: no */
static volatile char *mapped(const char *name, int *fd)
{
	*fd = open(name, O_RDONLY);
	if (*fd < 0)
		return NULL;
	volatile char *const p = mmap(NULL, NB * BLK, PROT_READ | PROT_WRITE, MAP_PRIVATE, *fd, 0);
	if ((void *)p == MAP_FAILED)
		return NULL;
	for (size_t b = 0; b < NB; b++)
		sink += (unsigned char)p[b * BLK + 7];
	p[7] = MINE;
	return p;
}

/* the child: maps, says so, waits for the word, then looks at once and in a child of its own.
   Exit: its wrong | the grandchild's << 3 */
static void __attribute__((noreturn)) other(const char *name, int ready, int go)
{
	int fd;
	char c = 'r';
	volatile char *const p = mapped(name, &fd);

	if (p == NULL || write(ready, &c, 1) != 1 || read(go, &c, 1) != 1)
		_exit(255);
	const int now = wrong(p);
	const pid_t g = fork();
	if (g == 0)
		_exit(wrong(p));
	int st = -1;
	const int later = g > 0 && waitpid(g, &st, 0) == g && WIFEXITED(st) ? WEXITSTATUS(st) : 7;
	_exit(now | later << 3);
}

/* one file: 0 right, 1 wrong, 2 tested nothing (too short, or no private range was Linux's) */
static int one(const char *name, long *figs)
{
	static const char *const tags[] = { " priv_ranges ", " take_backs ", " take_left " };
	long f0[3], f1[3];
	int fd, ready[2], go[2], bad = 0, back = 0;

	fd = open(name, O_RDONLY);
	for (size_t b = 0; b < NB; b++) {
		if (fd < 0 || pread(fd, old[b], BLK, (off_t)(b * BLK)) != (ssize_t)BLK) {
			if (fd >= 0)
				(void)close(fd);
			return 2;
		}
	}
	(void)close(fd);
	for (int i = 0; i < 3; i++)
		f0[i] = figure(tags[i]);
	if (pipe(ready) != 0 || pipe(go) != 0)
		return 1;
	const pid_t c = fork();
	if (c == 0)
		other(name, ready[1], go[0]);
	char w = 0;
	volatile char *const p = mapped(name, &fd);
	if (c < 0 || p == NULL || read(ready[0], &w, 1) != 1) {
		dprintf(1, "@@PS %s: no mapping, or the child did not map: %s\n", name, strerror(errno));
		return 1;
	}
	const long made = figure(tags[0]) - f0[0];
	const int wfd = open(name, O_RDWR);
	if (wfd < 0) {
		dprintf(1, "@@PS %s: open for writing: %s\n", name, strerror(errno));
		return 1;
	}
	memset(buf, NEW, BLK);
	for (size_t b = 1; b < NB; b++)
		bad += pwrite(wfd, buf, BLK, (off_t)(b * BLK)) != (ssize_t)BLK;
	const int now = wrong(p);       /* right after write() returned */
	bad += write(go[1], &w, 1) != 1;
	int st = -1;
	const int theirs = waitpid(c, &st, 0) == c && WIFEXITED(st) ? WEXITSTATUS(st) : 255;
	const int later = wrong(p);
	bad += pread(wfd, buf, BLK, 0) != (ssize_t)BLK || !same(buf, old[0]);      /* the changes of block 0 stay private */
	for (size_t b = 1; b < NB; b++) {
		back += pwrite(wfd, old[b], BLK, (off_t)(b * BLK)) != (ssize_t)BLK;
		back += pread(wfd, buf, BLK, (off_t)(b * BLK)) != (ssize_t)BLK || !same(buf, old[b]);
	}
	(void)fsync(wfd);
	(void)munmap((void *)p, NB * BLK);
	(void)close(wfd);
	(void)close(fd);
	(void)close(ready[0]);
	(void)close(ready[1]);
	(void)close(go[0]);
	(void)close(go[1]);
	for (int i = 0; i < 3; i++) {
		f1[i] = figure(tags[i]);
		figs[i] += f1[i] - f0[i];
	}
	const int fail = bad || back || now || later || theirs;
	if (fail || made < 2) {
		dprintf(1, "@@PS %s: private ranges made %ld; not new: here %d at once, %d later; the other program %d, its child %d;"
		    " wrong calls %d, old bytes back %s\n", name, made, now, later, theirs == 255 ? -1 : theirs & 7,
		    theirs == 255 ? -1 : theirs >> 3, bad, back ? "NO" : "yes");
	}
	return fail ? 1 : made < 2 ? 2 : 0;
}

int main(int argc, char **argv)
{
	static const char *const one_file[] = { "/private/etc/services" };
	const char *const *names = argc > 1 ? (const char *const *)argv + 1 : one_file;
	const int n = argc > 1 ? argc - 1 : 1;
	long figs[3] = { 0, 0, 0 };
	int count[3] = { 0, 0, 0 };

	for (int i = 0; i < n; i++)
		count[one(names[i], figs)]++;
	dprintf(1, "@@PS files right %d, wrong %d, tested nothing %d; priv_ranges +%ld, take_backs +%ld, take_left +%ld\n",
	    count[0], count[1], count[2], figs[0], figs[1], figs[2]);
	if (count[0] + count[1] == 0)
		dprintf(1, "@@PS no private range was Linux's (um_fs_priv off, no test kernel, files short)\n");
	const int fail = count[1] != 0 || count[0] == 0;
	dprintf(1, "@@PS %s\n", fail ? "FAIL" : "PASS");
	return fail;
}
