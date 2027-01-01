/*
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 *
 * test_privstale FILE [stale]: what a private mapping of FILE shows after the file changed through another descriptor,
 * on Linux itself. FILE has 4 pages of 'A' (privstale.sh makes it, plain and in an overlay's lower layer). The mapping
 * is made from a descriptor open for reading, all pages are read, page 0 is written through the mapping; then a second
 * descriptor, open for writing, writes 'B' into pages 1 to 3. As macOS has it, pages 1 to 3 show 'B' at once, also in a
 * child forked then, and page 0 keeps what was written into it.
 * On an overlay the second open copies the file up: the mapping stays on the lower file and shows 'A' for ever. This is
 * what um_fs_priv inherits when it hands a private mapping to Linux. "stale": that is what is expected here (the
 * overlay case shows the fault); otherwise every page must be right.
 */
#define _GNU_SOURCE
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

#define PG 4096
#define NP 4

/* pages 1 to 3 that do not show 'B', and page 0 if it lost 'W' (+100) */
static int wrong(const volatile char *p)
{
	int n = 0;
	for (int i = 1; i < NP; i++)
		n += p[i * PG + 7] != 'B';
	return n + (p[7] != 'W') * 100;
}
int main(int argc, char **argv)
{
	char b[PG];
	if (argc < 2)
		return 2;
	const int want_stale = argc > 2 && !strcmp(argv[2], "stale");
	const int fd = open(argv[1], O_RDONLY);
	if (fd < 0)
		return perror("open"), 2;
	volatile char *p = mmap(NULL, NP * PG, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, 0);
	if (p == MAP_FAILED)
		return perror("mmap"), 2;
	unsigned sum = 0;
	for (int i = 0; i < NP; i++)
		sum += (unsigned char)p[i * PG + 7];
	p[7] = 'W';
	const int wfd = open(argv[1], O_RDWR);
	memset(b, 'B', sizeof(b));
	if (wfd < 0 || pwrite(wfd, b, PG, PG) != PG || pwrite(wfd, b, PG, 2 * PG) != PG || pwrite(wfd, b, PG, 3 * PG) != PG)
		return perror("write"), 2;
	const int now = wrong(p);
	const pid_t c = fork();
	if (c == 0)
		_exit(wrong(p));
	int st = 0;
	waitpid(c, &st, 0);
	const int child = WIFEXITED(st) ? WEXITSTATUS(st) : 255;
	printf("test_privstale: %s: pages 1-3 not new: %d, in a child %d%s (read %u)\n", argv[1], now % 100, child % 100,
	       now >= 100 || child >= 100 ? ", page 0 lost its write" : "", sum);
	if (now >= 100 || child >= 100)
		return 1;
	return want_stale ? !(now == NP - 1) : now != 0 || child != 0;
}
