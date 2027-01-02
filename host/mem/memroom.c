/*
 * xnu-um host runtime: how much more memory Linux can still give (hostop mem_room), in bytes. The smaller of
 *   - the container: memory.max less memory.current, and what of it can go or be moved: inactive file pages, half of
 *     the active ones and of the slab that can be freed (Linux keeps some of both in use), and swap (memory.swap.max
 *     less memory.swap.current, at most SwapFree). No limit, or cgroup v1: this part does not count;
 *   - the machine: MemAvailable and SwapFree in /proc/meminfo.
 * um_mem_room_eval is pure (fixture text in tests/test_memroom.c).
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#define _GNU_SOURCE
#include "runtime_int.h"
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define NO_LIMIT ((int64_t)1 << 60)

/* a file with one number; "max": NO_LIMIT; not there or something else: -1 */
static int64_t number(const char *s)
{
	if (!s)
		return -1;
	if (!strncmp(s, "max", 3))
		return NO_LIMIT;
	if (*s < '0' || *s > '9')
		return -1;
	const unsigned long long v = strtoull(s, NULL, 10);
	return v > (unsigned long long)NO_LIMIT ? NO_LIMIT : (int64_t)v;
}

/* the number after key at the start of a line; no such line: -1 */
static int64_t value(const char *s, const char *key)
{
	const size_t n = strlen(key);
	while (s && strncmp(s, key, n)) {
		s = strchr(s, '\n');
		s = s ? s + 1 : NULL;
	}
	if (!s)
		return -1;
	s += n;
	while (*s == ' ')
		s++;
	return *s >= '0' && *s <= '9' ? (int64_t)strtoull(s, NULL, 10) : -1;
}

static int64_t pos(int64_t v) { return v > 0 ? v : 0; }
static int64_t min64(int64_t a, int64_t b) { return a < b ? a : b; }

int64_t um_mem_room_eval(const char *max, const char *cur, const char *stat, const char *swmax, const char *swcur,
                         const char *meminfo)
{
	const int64_t avail = value(meminfo, "MemAvailable:"), swap = pos(value(meminfo, "SwapFree:")) << 10;
	const int64_t lim = number(max), use = number(cur), smax = number(swmax);

	if (avail < 0)
		return -EIO;
	const int64_t host = (avail << 10) + swap;
	if (lim < 0 || lim == NO_LIMIT || use < 0)
		return host;
	const int64_t some = pos(value(stat, "active_file ")) + pos(value(stat, "slab_reclaimable "));
	const int64_t file = pos(value(stat, "inactive_file ")) + some / 2;
	const int64_t sw = smax < 0 ? 0 : min64(swap, pos(smax - pos(number(swcur))));
	return min64(host, pos(lim - use) + file + sw);
}

static const char *slurp(const char *path, char *b, size_t sz)
{
	const int fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return NULL;
	const ssize_t n = read(fd, b, sz - 1);
	close(fd);
	if (n <= 0)
		return NULL;
	b[n] = 0;
	return b;
}

#if XNU_UM_TESTS
/* XNU_UM_TEST_ROOM_LESS_MB: the machine seems to have that much less, so that a test of a shortage leaves it enough */
static int64_t test_less(int64_t room, const char *meminfo)
{
	static int64_t less = -1;

	if (less < 0) {
		const char *const e = getenv("XNU_UM_TEST_ROOM_LESS_MB");
		less = e ? (int64_t)strtoull(e, NULL, 10) << 20 : 0;
		if (less)
			fprintf(stderr, "xnu-um: TEST: the machine's memory counts as %lld MiB less\n", (long long)(less >> 20));
	}
	const int64_t m = um_mem_room_eval(NULL, NULL, NULL, NULL, NULL, meminfo);
	return room < 0 || m < 0 ? room : min64(room, pos(m - less));
}
#endif

/* the same with the caller's buffers: callers with buffers of their own may run at once */
int64_t um_mem_room_buf(struct um_mem_room_buf *b)
{
#define CG "/sys/fs/cgroup/memory."
	const int64_t r = um_mem_room_eval(slurp(CG "max", b->n[0], sizeof(b->n[0])),
	                                   slurp(CG "current", b->n[1], sizeof(b->n[1])), slurp(CG "stat", b->st, sizeof(b->st)),
	                                   slurp(CG "swap.max", b->n[2], sizeof(b->n[2])),
	                                   slurp(CG "swap.current", b->n[3], sizeof(b->n[3])),
	                                   slurp("/proc/meminfo", b->mi, sizeof(b->mi)));
#if XNU_UM_TESTS
	return test_less(r, b->mi);
#else
	return r;
#endif
}

/* hostops_b.h mem_room: one caller at a time (its buffers are these) */
int64_t um_mem_room(void)
{
	static struct um_mem_room_buf b;
	return um_mem_room_buf(&b);
}
