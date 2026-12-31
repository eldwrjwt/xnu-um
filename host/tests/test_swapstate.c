/*
 * P-G1S nat_swap_state (runtime/swapstate.c): the coordinator's rule order (decision 7a, 27 Dec) on fixture text.
 * Every outcome (rule 1 -> 0, rule 2 -> 1 by SwapTotal and by /proc/swaps, rule 3 -> 0, rule 4 -> -EIO) plus
 * truncated, empty and malformed files. Pure: reads no host file (um_swap_state_init is not called).
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#define _GNU_SOURCE
#include "../runtime/runtime_int.h"
#include <stdio.h>
#include <string.h>

static int g_fail, g_checks;
#define CHECK(c, ...) do { g_checks++; if (!(c)) { g_fail++; printf("FAIL %s:%d: ", __FILE__, __LINE__); \
	printf(__VA_ARGS__); printf("\n"); } } while (0)

#define EIO_ (-5)
static const char *MI0 = "MemTotal:       32135208 kB\nMemFree:         3763456 kB\nSwapCached:            0 kB\n"
                         "SwapTotal:             0 kB\nSwapFree:              0 kB\n";
static const char *MI8 = "MemTotal:       32135208 kB\nSwapTotal:       8388604 kB\nSwapFree:        8388604 kB\n";
static const char *SW0 = "Filename\t\t\t\tType\t\tSize\t\tUsed\t\tPriority\n";
static const char *SW1 = "Filename\t\t\t\tType\t\tSize\t\tUsed\t\tPriority\n"
                         "/swapfile                               file\t\t8388604\t\t0\t\t-2\n";

static void one(const char *name, const char *sm, const char *mi, const char *sw, int64_t want, const char *rule)
{
	const char *why = NULL;
	const int64_t r = um_swap_state_eval(sm, mi, sw, &why);
	CHECK(r == want && why && strstr(why, rule), "%s: got %lld (%s), want %lld (%s)", name, (long long)r,
	      why ? why : "(null)", (long long)want, rule);
}

int main(void)
{
	/* rule 1: own cgroup v2 swap.max 0 wins over everything, even host swap or unreadable /proc files */
	one("swap.max 0, no host swap", "0\n", MI0, SW0, 0, "rule 1");
	one("swap.max 0, host swap on", "0\n", MI8, SW1, 0, "rule 1");
	one("swap.max 0, /proc unreadable", "0\n", NULL, NULL, 0, "rule 1");
	one("swap.max 0 without newline", "0", MI8, SW1, 0, "rule 1");
	/* rule 2: host swap, swap.max max / a number / unreadable (cgroup v1: memsw == mem does not give 0) */
	one("swap.max max, SwapTotal > 0", "max\n", MI8, SW1, 1, "rule 2");
	one("swap.max 1G, swap entry", "1073741824\n", MI0, SW1, 1, "rule 2");
	one("no cgroup v2 file, SwapTotal > 0", NULL, MI8, SW0, 1, "rule 2");
	one("SwapTotal > 0, /proc/swaps unreadable", NULL, MI8, NULL, 1, "rule 2");
	one("swap entry, /proc/meminfo unreadable", "max\n", NULL, SW1, 1, "rule 2");
	/* rule 3: both files read, no host swap: 0 even with swap.max "max" */
	one("swap.max max, no host swap", "max\n", MI0, SW0, 0, "rule 3");
	one("no cgroup v2 file, no host swap", NULL, MI0, SW0, 0, "rule 3");
	one("swaps header without newline after entries", NULL, MI0, "Filename Type Size Used Priority\n  \n", 0, "rule 3");
	/* rule 4: needed but unreadable or unparsable */
	one("meminfo unreadable, no swap entries", NULL, NULL, SW0, EIO_, "rule 4");
	one("swaps unreadable, SwapTotal 0", "max\n", MI0, NULL, EIO_, "rule 4");
	one("both unreadable", NULL, NULL, NULL, EIO_, "rule 4");
	one("empty meminfo", NULL, "", SW0, EIO_, "rule 4");
	one("empty swaps", NULL, MI0, "", EIO_, "rule 4");
	one("meminfo cut before SwapTotal", NULL, "MemTotal:       32135208 kB\nSwapCa", SW0, EIO_, "rule 4");
	one("meminfo SwapTotal cut mid-line", NULL, "MemTotal: 1 kB\nSwapTotal:   ", SW0, EIO_, "rule 4");
	one("meminfo SwapTotal without unit", NULL, "SwapTotal: 0\n", SW0, EIO_, "rule 4");
	one("swaps header cut short", NULL, MI0, "Filename\tType", EIO_, "rule 4");
	one("swaps without header", NULL, MI0, "/swapfile file 8388604 0 -2\n", EIO_, "rule 4");
	one("swap.max garbage", "lots\n", MI0, SW0, EIO_, "rule 4");
	one("swap.max empty", "", MI0, SW0, EIO_, "rule 4");
	one("swap.max negative", "-1\n", MI0, SW0, EIO_, "rule 4");
	one("swap.max 0 with junk", "0 x\n", MI0, SW0, EIO_, "rule 4");
	/* the cached op before um_swap_state_init: unknown (off) */
	CHECK(um_nat_swap_state() == EIO_, "op before init: %lld", (long long)um_nat_swap_state());
	CHECK(um_swap_state_eval(NULL, MI0, SW0, NULL) == 0, "why may be NULL");
	printf("test-swapstate: %d checks, %d failed\n", g_checks, g_fail);
	return g_fail != 0;
}
