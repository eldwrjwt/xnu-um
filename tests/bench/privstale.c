/*
 * privstale [FILE]: a private mapping of a file must show what another descriptor writes into the file, in the pages it
 * did not change itself. FILE (default /private/etc/services, a text file of the root's lower layer) is mapped private
 * from a descriptor open for reading, four blocks of 16 KiB are read, byte 7 of block 0 is changed through the mapping;
 * then a second descriptor, open for writing, writes a new pattern into blocks 1 to 3. As macOS has it, blocks 1 to 3
 * show the pattern at once, also in a child forked then, and block 0 keeps its change while the file keeps its byte.
 * With um_fs_priv=1 the mapping belongs to Linux; when the write copies the file up out of the lower layer, Linux keeps
 * the mapping on the lower file and it would show the old bytes for ever, unless the kernel takes the mapping back.
 * In the end the old bytes are written back. Needs root and a test kernel (machdep.um.fs): if priv_ranges did not go
 * up, no mapping was Linux's and the case tested nothing, which is a failure too.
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

/* blocks 1 to 3 that do not show the new pattern all through, and 100 if block 0 lost its change */
static int wrong(const volatile char *p)
{
	int n = 0;

	for (size_t b = 1; b < NB; b++) {
		size_t k = 0;
		while (k < BLK && p[b * BLK + k] == NEW)
			k++;
		n += k != BLK;
	}
	return n + (p[7] != MINE) * 100;
}

static int same(const char *a, const char *b)
{
	size_t k = 0;

	while (k < BLK && a[k] == b[k])
		k++;
	return k == BLK;
}

int main(int argc, char **argv)
{
	const char *const name = argc > 1 ? argv[1] : "/private/etc/services";
	static const char *const tags[] = { " priv_ranges ", " copyup ", " take_backs ", " take_left " };
	long f0[4], f1[4];
	int bad = 0, back = 0;

	for (int i = 0; i < 4; i++)
		f0[i] = figure(tags[i]);
	const int fd = open(name, O_RDONLY);
	if (fd < 0) {
		dprintf(1, "@@PS %s: open: %s\n@@PS FAIL\n", name, strerror(errno));
		return 1;
	}
	for (size_t b = 0; b < NB; b++) {
		if (pread(fd, old[b], BLK, (off_t)(b * BLK)) != (ssize_t)BLK) {
			dprintf(1, "@@PS %s: shorter than %lu bytes\n@@PS FAIL\n", name, NB * BLK);
			return 1;
		}
	}
	volatile char *const p = mmap(NULL, NB * BLK, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, 0);
	if ((void *)p == MAP_FAILED) {
		dprintf(1, "@@PS %s: mmap: %s\n@@PS FAIL\n", name, strerror(errno));
		return 1;
	}
	for (size_t b = 0; b < NB; b++)
		bad += p[b * BLK + 7] != old[b][7];
	p[7] = MINE;
	const int wfd = open(name, O_RDWR);
	if (wfd < 0) {
		dprintf(1, "@@PS %s: open for writing: %s\n@@PS FAIL\n", name, strerror(errno));
		return 1;
	}
	memset(buf, NEW, BLK);
	for (size_t b = 1; b < NB; b++) {
		bad += pwrite(wfd, buf, BLK, (off_t)(b * BLK)) != (ssize_t)BLK;
	}
	const int now = wrong(p);
	const pid_t c = fork();
	if (c == 0)
		_exit(wrong(p));
	int st = -1;
	const int child = waitpid(c, &st, 0) == c && WIFEXITED(st) ? WEXITSTATUS(st) : 255;
	const int later = wrong(p);
	bad += pread(wfd, buf, BLK, 0) != (ssize_t)BLK || !same(buf, old[0]);       /* the change of block 0 stays private */
	for (size_t b = 1; b < NB; b++) {
		back += pwrite(wfd, old[b], BLK, (off_t)(b * BLK)) != (ssize_t)BLK;
		back += pread(wfd, buf, BLK, (off_t)(b * BLK)) != (ssize_t)BLK || !same(buf, old[b]);
	}
	(void)fsync(wfd);
	(void)munmap((void *)p, NB * BLK);
	(void)close(wfd);
	(void)close(fd);
	for (int i = 0; i < 4; i++)
		f1[i] = figure(tags[i]);
	const int none = f0[0] < 0 || f1[0] <= f0[0];
	dprintf(1, "@@PS %s: blocks 1-3 not new: %d at once, %d in a child, %d after it%s; reads or writes wrong %d\n", name,
	    now % 100, child % 100, later % 100, (now | child | later) >= 100 ? "; block 0 lost its change" : "", bad);
	dprintf(1, "@@PS figures: priv_ranges +%ld, copyup +%ld, take_backs +%ld, take_left +%ld; old bytes back: %s\n",
	    f1[0] - f0[0], f1[1] - f0[1], f1[2] - f0[2], f1[3] - f0[3], back ? "NO" : "yes");
	if (none)
		dprintf(1, "@@PS no private range was Linux's (um_fs_priv off, or no test kernel): tested nothing\n");
	const int fail = none || bad || back || now || child || later;
	dprintf(1, "@@PS %s\n", fail ? "FAIL" : "PASS");
	return fail;
}
