/*
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 * Copyright (c) 2026 xnu-um contributors
 *
 * What kernel memory shown page by page costs, with os.h as ../memory.c has it: time per page, memory of this process
 * and of Windows itself, and how many pages its record holds.
 */
#include "probe.h"
#include <os.h>
#include <psapi.h>

#define RAM_PAGES 16384u                 /* shown again and again: what a page's view costs, not the page */
#define SAMPLES 100000u

static uint64_t v[SAMPLES];

static void memory(const char *name)
{
	PROCESS_MEMORY_COUNTERS_EX p = { .cb = sizeof(p) };
	PERFORMANCE_INFORMATION s = { .cb = sizeof(s) };
	if (!K32GetProcessMemoryInfo(GetCurrentProcess(), (PROCESS_MEMORY_COUNTERS *)&p, sizeof(p)) ||
	    !K32GetPerformanceInfo(&s, sizeof(s)))
		return;
	say(name, "process commit %llu KiB, its pools %llu KiB; all of Windows: commit %llu KiB, pools %llu KiB",
	    (unsigned long long)p.PrivateUsage >> 10,
	    (unsigned long long)(p.QuotaPagedPoolUsage + p.QuotaNonPagedPoolUsage) >> 10,
	    (unsigned long long)s.CommitTotal * 4, (unsigned long long)(s.KernelPaged + s.KernelNonpaged) * 4);
}

/* One step for each page, in an order that jumps about. Returns how many went well. */
enum step { SHOW, TOUCH, PROTECT, REPLACE, EMPTY };
static uint32_t each(enum step s, uint8_t *a, uint32_t n, uint32_t run, os_ram_t ram)
{
	static const char *const names[] = { "show", "first write", "protect", "replace", "empty" };
	const int rw = OS_READ | OS_WRITE;
	const uint32_t units = n / run;
	uint32_t i, k = 0;
	int e = 0;
	const uint64_t t0 = now_ns();
	for (i = 0; i < units && !e; i++) {
		const uint64_t j = (uint64_t)i * 7919 % units, size = run * PAGE;
		uint8_t *const at = a + j * size;
		const uint64_t off = j * run % RAM_PAGES * PAGE;
		const uint64_t t = now_ns();
		switch (s) {
		case SHOW: e = os_ram_show(at, size, rw, ram, off); break;
		case TOUCH: *(volatile uint8_t *)at = 1; break;
		case PROTECT: e = os_protect(at, size, OS_READ); break;
		case REPLACE: e = os_ram_show(at, size, rw, ram, (off + size) % (RAM_PAGES * PAGE)); break;
		case EMPTY: e = os_empty(at, size); break;
		}
		if (k < SAMPLES)
			v[k++] = now_ns() - t;
	}
	const uint64_t all = now_ns() - t0, done = e ? i - 1 : i;
	if (e)
		say(names[s], "error %d after %llu", e, (unsigned long long)done);
	say_times(names[s], v, k);
	say("  all", "%llu ms, %llu ns a page", (unsigned long long)(all / 1000000),
	    (unsigned long long)(done ? all / (done * run) : 0));
	return (uint32_t)done;
}

static void round_of(uint32_t n, uint32_t run, os_ram_t ram)
{
	void *a;
	say("----", "%u pages in pieces of %u", n, run);
	if (os_area_take(NULL, n * PAGE, 0, false, &a)) {
		say("area", "none");
		return;
	}
	memory("before");
	const uint32_t done = each(SHOW, a, n, run, ram);
	memory("shown");
	if (done == n / run) {
		each(TOUCH, a, n, run, ram);
		memory("written");
		each(PROTECT, a, n, run, ram);
		each(REPLACE, a, n, run, ram);
		each(EMPTY, a, n, run, ram);
		memory("emptied");
	}
	const uint64_t t = now_ns();
	os_area_drop(a, n * PAGE);
	say("drop the area", "%llu ms", (unsigned long long)((now_ns() - t) / 1000000));
	memory("dropped");
}

int main(void)
{
	os_ram_t ram;
	if (os_ram_make("pages", RAM_PAGES * PAGE, &ram)) {
		say("RAM", "none");
		return 0;
	}
	round_of(10000, 1, ram);
	round_of(100000, 1, ram);
	round_of(102400, 16, ram);
	round_of(1u << 20, 1, ram);             /* 4 GiB: does the record hold it? */
	os_ram_drop(ram);
	return 0;
}
