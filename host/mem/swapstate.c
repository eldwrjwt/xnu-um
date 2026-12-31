/*
 * xnu-um host runtime: can this host process's memory be swapped out (P-G1S nat_swap_state, coordinator decision 7a,
 * 27 Dec)? Native anon stays on only when the answer is exactly 0. Evaluated once at host start, in this order:
 *   1. the own cgroup v2 memory.swap.max is readable and exactly 0 -> 0: no page of this cgroup (shmem and memfd
 *      included) can be swapped, whatever the host has;
 *   2. else SwapTotal > 0 in /proc/meminfo, or an active entry in /proc/swaps -> 1. On cgroup v1, memsw == mem does
 *      not give 0: global reclaim can still swap the pages out there;
 *   3. else, both files read and the host has no swap -> 0, also with memory.swap.max "max";
 *   4. anything needed but unreadable or unparsable -> -UM_DARWIN_EIO.
 * Known limit: evaluated once, so swap turned on after the host started is not noticed (per machine the effect is
 * uncharged pages, no data loss). um_swap_state_eval is pure (fixture text in tests/test_swapstate.c).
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

#ifndef UM_DARWIN_EIO
#define UM_DARWIN_EIO 5
#endif

/* one line without its leading/trailing blanks equals w */
static int line_is(const char *s, const char *w)
{
	size_t n = strlen(w);
	while (*s == ' ' || *s == '\t')
		s++;
	if (strncmp(s, w, n))
		return 0;
	s += n;
	while (*s == ' ' || *s == '\t')
		s++;
	return *s == '\n' || *s == 0;
}

/* decimal digits then blanks/newline/end; -1 if not that shape (or out of range) */
static long long parse_u(const char *s, const char **end)
{
	long long v = 0;
	int nd = 0;
	while (*s == ' ' || *s == '\t')
		s++;
	while (*s >= '0' && *s <= '9') {
		if (v > (long long)1 << 50)
			return -1;
		v = v * 10 + (*s++ - '0');
		nd++;
	}
	if (!nd)
		return -1;
	if (end)
		*end = s;
	return v;
}

/* SwapTotal in kB from /proc/meminfo text, -1 if the line is missing or malformed */
static long long meminfo_swaptotal(const char *t)
{
	for (const char *l = t; l && *l; l = strchr(l, '\n'), l = l ? l + 1 : NULL) {
		if (strncmp(l, "SwapTotal:", 10))
			continue;
		const char *e;
		long long v = parse_u(l + 10, &e);
		while (v >= 0 && (*e == ' ' || *e == '\t'))
			e++;
		if (v < 0 || strncmp(e, "kB", 2) || (e[2] != '\n' && e[2] != 0))
			return -1;
		return v;
	}
	return -1;
}

/* active entries in /proc/swaps text (header "Filename ..." then one line each), -1 without the header */
static long long swaps_entries(const char *t)
{
	if (strncmp(t, "Filename", 8))
		return -1;
	const char *l = strchr(t, '\n');
	if (!l)
		return -1;   /* header cut short */
	long long n = 0;
	for (l++; *l; ) {
		const char *e = strchr(l, '\n');
		size_t len = e ? (size_t)(e - l) : strlen(l);
		for (size_t i = 0; i < len; i++)
			if (l[i] != ' ' && l[i] != '\t') {
				n++;
				break;
			}
		if (!e)
			break;
		l = e + 1;
	}
	return n;
}

int64_t um_swap_state_eval(const char *swapmax, const char *meminfo, const char *swaps, const char **why)
{
	const char *w_;
	if (!why)
		why = &w_;
	if (swapmax) {   /* rule 1 (unreadable: not cgroup v2 or no swap controller, go on) */
		if (line_is(swapmax, "0")) {
			*why = "rule 1: own cgroup memory.swap.max is 0";
			return 0;
		}
		const char *e;
		if (!line_is(swapmax, "max") && (parse_u(swapmax, &e) < 0 || !line_is(e, ""))) {
			*why = "rule 4: own cgroup memory.swap.max unparsable";
			return -UM_DARWIN_EIO;
		}
	}
	const long long st = meminfo ? meminfo_swaptotal(meminfo) : -1;
	const long long ne = swaps ? swaps_entries(swaps) : -1;
	if (st > 0 || ne > 0) {   /* rule 2: one of them is enough */
		*why = st > 0 ? "rule 2: host SwapTotal > 0" : "rule 2: active /proc/swaps entry";
		return 1;
	}
	if (st == 0 && ne == 0) {
		*why = "rule 3: no swap on the host";
		return 0;
	}
	*why = !meminfo ? "rule 4: /proc/meminfo unreadable" : st < 0 ? "rule 4: /proc/meminfo SwapTotal unparsable" :
	       !swaps ? "rule 4: /proc/swaps unreadable" : "rule 4: /proc/swaps unparsable";
	return -UM_DARWIN_EIO;
}

/* the whole file into b (NUL-terminated) or NULL: unreadable, or longer than cap-1 bytes (treated as unparsable) */
static const char *read_small(const char *path, char *b, size_t cap)
{
	int fd = open(path, O_RDONLY | O_CLOEXEC);
	size_t n = 0;
	if (fd < 0)
		return NULL;
	for (;;) {
		ssize_t r = read(fd, b + n, cap - 1 - n);
		if (r < 0 && errno == EINTR)
			continue;
		if (r < 0) {
			close(fd);
			return NULL;
		}
		if (r == 0)
			break;
		n += (size_t)r;
		if (n == cap - 1) {
			close(fd);
			return NULL;
		}
	}
	close(fd);
	b[n] = 0;
	return b;
}

static int64_t g_state = -UM_DARWIN_EIO;
static const char *g_why = "not evaluated";

int64_t um_swap_state_init(const char **why)
{
	static char cg[4096], sm[64], mi[16384], sw[16384];
	char path[4352];
	const char *swapmax = NULL;
	/* the own cgroup v2 path: "0::<path>" in /proc/self/cgroup ("/" with a private cgroup namespace) */
	const char *c = read_small("/proc/self/cgroup", cg, sizeof(cg));
	for (const char *l = c; l && *l; l = strchr(l, '\n'), l = l ? l + 1 : NULL) {
		if (strncmp(l, "0::", 3))
			continue;
		const char *e = strchr(l + 3, '\n');
		int len = e ? (int)(e - (l + 3)) : (int)strlen(l + 3);
		if (len > 0 && len < 4096 && l[3] == '/') {
			snprintf(path, sizeof(path), "/sys/fs/cgroup%.*s%smemory.swap.max", len, l + 3,
			         l[3 + len - 1] == '/' ? "" : "/");
			swapmax = read_small(path, sm, sizeof(sm));
		}
		break;
	}
	g_state = um_swap_state_eval(swapmax, read_small("/proc/meminfo", mi, sizeof(mi)),
	                             read_small("/proc/swaps", sw, sizeof(sw)), &g_why);
	if (why)
		*why = g_why;
	return g_state;
}

int64_t um_nat_swap_state(void) { return g_state; }
