/*
 * mem_room (mem/memroom.c) on fixture text: container and machine, file cache, swap, missing files. Then once on the
 * files of this computer. Then the steps of um/roomstep.h under a simulated container limit.
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#define _GNU_SOURCE
#include "runtime_int.h"
#include "um/roomstep.h"
#include <stdio.h>

static int g_fail, g_checks;
#define M (1024ll * 1024)
static void one(const char *name, int64_t got, int64_t want)
{
	g_checks++;
	if (got != want) {
		g_fail++;
		printf("FAIL %s: got %lld, want %lld\n", name, (long long)got, (long long)want);
	}
}

/* the step for a container of 8 GiB that uses this many MiB, on a machine with 64 GiB free */
static unsigned at(unsigned was, int64_t used)
{
	char cur[32];

	snprintf(cur, sizeof(cur), "%lld\n", (long long)(used * M));
	return um_room_step(was, (unsigned long long)um_mem_room_eval("8589934592\n", cur, "anon 5\n", "0\n", "0\n",
	    "MemAvailable: 67108864 kB\nSwapFree: 0 kB\n"));
}

static void steps(void)
{
	static const int up[4] = { 0, 8192 - 1536 + 1, 8192 - 1024 + 1, 8192 - 640 + 1 };       /* the first MiB in the step */
	static const int down[4] = { 0, 8192 - 1920, 8192 - 1280, 8192 - 800 };                 /* the first that leaves it */
	unsigned s = 0, n = 0;

	for (int u = 0; u <= 8300; u++) {                       /* fills up, also beyond the limit */
		const unsigned t = at(s, u);
		if (t != s)
			one("step up", u, up[t]);
		n += t != s;
		s = t;
	}
	one("steps up", n, 3);
	one("full", s, UM_ROOM_CRITICAL);
	for (int u = 8300; u >= 0; u--) {
		const unsigned t = at(s, u);
		if (t != s)
			one("step down", u, down[s]);
		n += t != s;
		s = t;
	}
	one("steps down", n, 6);
	one("empty", s, UM_ROOM_PLENTY);
	one("all at once", at(0, 8192), UM_ROOM_CRITICAL);
	one("all back at once", at(3, 1000), UM_ROOM_PLENTY);
	for (int k = 1; k < 4; k++) {                           /* 60 MiB up and down around each mark: one change */
		for (int j = 0; j < 2; j++) {
			const int mid = j ? down[k] : up[k];
			unsigned c = 0;
			s = j ? (unsigned)k : (unsigned)k - 1;
			for (int i = 0; i < 1000; i++) {
				const unsigned t = at(s, mid + (i % 2 ? -60 : 60));
				c += t != s;
				s = t;
			}
			one(j ? "no flutter on the way down" : "no flutter on the way up", c, 1);
		}
	}
	one("the last resort comes after all steps", um_room_mark[UM_ROOM_CRITICAL][0] > (384ull << 20), 1);
}

int main(void)
{
	static const char *const mi = "MemTotal:       8388608 kB\nMemFree:         100 kB\n"
	    "MemAvailable:    4194304 kB\nSwapFree:              0 kB\n";
	static const char *const ms = "MemAvailable:    1048576 kB\nSwapTotal: 4194304 kB\nSwapFree:    1048576 kB\n";
	static const char *const st = "anon 5\ninactive_anon 1048576000\nactive_file 41943040\n"
	    "inactive_file 104857600\nslab_reclaimable 20971520\n";

	one("no container", um_mem_room_eval(NULL, NULL, NULL, NULL, NULL, mi), 4096 * M);
	one("container without a limit", um_mem_room_eval("max\n", "1048576\n", st, "max\n", "0\n", mi), 4096 * M);
	one("limit, no file cache", um_mem_room_eval("2147483648\n", "1073741824\n", "anon 5\n", "0\n", "0\n", mi), 1024 * M);
	one("file cache counts", um_mem_room_eval("2147483648\n", "2147483648\n", st, "0\n", "0\n", mi), 130 * M);
	one("above the limit", um_mem_room_eval("1048576\n", "2097152\n", NULL, NULL, NULL, mi), 0);
	one("the machine has less", um_mem_room_eval("17179869184\n", "0\n", st, "0\n", "0\n", mi), 4096 * M);
	one("swap of the machine", um_mem_room_eval(NULL, NULL, NULL, NULL, NULL, ms), 2048 * M);
	one("swap, own limit",
	    um_mem_room_eval("1073741824\n", "1073741824\n", NULL, "536870912\n", "268435456\n", ms), 256 * M);
	one("swap, no own limit", um_mem_room_eval("1073741824\n", "1073741824\n", NULL, "max\n", "0\n", ms), 1024 * M);
	one("swap limit unreadable", um_mem_room_eval("1073741824\n", "1073741824\n", NULL, NULL, NULL, ms), 0);
	one("no meminfo", um_mem_room_eval("1073741824\n", "0\n", st, "0\n", "0\n", NULL) < 0, 1);
	one("this machine", um_mem_room() > 0, 1);
	steps();
	printf("test-memroom: %d checks, %d failed\n", g_checks, g_fail);
	return g_fail != 0;
}
