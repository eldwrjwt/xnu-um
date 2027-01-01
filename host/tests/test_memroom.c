/*
 * mem_room (mem/memroom.c) on fixture text: container and machine, file cache, swap, missing files. Then once on this
 * machine's files.
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#define _GNU_SOURCE
#include "runtime_int.h"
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
	printf("test-memroom: %d checks, %d failed\n", g_checks, g_fail);
	return g_fail != 0;
}
