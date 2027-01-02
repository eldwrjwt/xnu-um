/*
 * tasklock [MS]: a walk of all tasks may not stop forks while one task's lock is held for long. The test forks a child
 * H that sleeps; a thread asks the kernel (machdep.um.test_tasks, test kernels only, root) to hold H's task lock for
 * MS ms (default 3000) and to walk all tasks meanwhile, locking each. The main thread forks children that end at once
 * and times each fork and wait; children that the walk has on its list end during it. Then the same once more with the
 * old walk, which keeps the lock of the task list while it waits: there the forks have to wait, or the test shows
 * nothing and fails.
 * Afterwards the count of ended tasks that still have references must come back to where it was: the walk keeps none.
 * The new walk starts with room for one task, so that the retry with more room runs too (tries >= 2).
 * Lines: "@@TL ..."; the last one has PASS or FAIL.
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#include "darwin.h"
int sysctlbyname(const char *, void *, size_t *, void *, size_t);
int strncmp(const char *, const char *, size_t);
#define NAME "machdep.um.test_tasks"

static volatile int g_done, g_err;
static char g_arg[64];

static uint64_t now_us(void)
{
	static struct mach_timebase_info tb;
	if (tb.denom == 0)
		(void)mach_timebase_info(&tb);
	return mach_absolute_time() * tb.numer / tb.denom / 1000;
}

/* the number after tag in the sysctl's text, -1: not there */
static long figure(const char *text, const char *tag)
{
	const size_t n = strlen(tag);
	for (const char *c = text; *c != '\0'; c++)
		if (strncmp(c, tag, n) == 0 && c[n] == ' ')
			return strtol(c + n + 1, NULL, 10);
	return -1;
}

static int readout(char *text, size_t size)
{
	size_t n = size - 1;
	memset(text, 0, size);
	return sysctlbyname(NAME, text, &n, NULL, 0);
}

static void *walker(void *arg)
{
	(void)arg;
	if (sysctlbyname(NAME, NULL, NULL, g_arg, strlen(g_arg) + 1) != 0)
		g_err = errno;
	g_done = 1;
	return NULL;
}

/* one walk beside forks; returns the longest fork and wait in us, -1: the kernel refused */
static long one(pid_t h, long ms, int old, long *forks)
{
	pthread_t th;
	uint64_t worst = 0;
	int st;

	g_done = 0;
	g_err = 0;
	*forks = 0;
	snprintf(g_arg, sizeof(g_arg), "%d %ld %d", h, ms, old);
	if (pthread_create(&th, NULL, walker, NULL) != 0)
		return -1;
	usleep(20000);                  /* the hold has begun */
	while (!g_done) {
		const uint64_t t0 = now_us();
		const pid_t c = fork();
		if (c == 0)
			_exit(0);
		if (c < 0)
			break;
		(void)waitpid(c, &st, 0);
		const uint64_t d = now_us() - t0;
		if (d > worst)
			worst = d;
		(*forks)++;
		usleep(5000);
	}
	(void)pthread_join(th, NULL);
	return g_err != 0 ? -1 : (long)worst;
}

int main(int argc, char **argv)
{
	const long ms = argc > 1 ? strtol(argv[1], NULL, 10) : 3000;
	char text[160];
	long forks[2] = { 0, 0 }, worst[2] = { -1, -1 };
	int st, bad = 0;

	if (ms < 200 || ms > 60000 || readout(text, sizeof(text)) != 0) {
		dprintf(1, "@@TL FAIL: needs a test kernel, root and 200 <= MS <= 60000 (%s)\n", strerror(errno));
		return 1;
	}
	const long before = figure(text, "terminated_now");
	const pid_t h = fork();
	if (h == 0) {
		for (;;)
			usleep(1000000);
	}
	if (h < 0) {
		dprintf(1, "@@TL FAIL: fork: %s\n", strerror(errno));
		return 1;
	}
	for (int old = 0; old < 2; old++) {
		worst[old] = one(h, ms, old, &forks[old]);
		(void)readout(text, sizeof(text));
		dprintf(1, "@@TL %s walk: %ld forks, the longest fork and wait %ld ms; kernel: %s\n", old ? "old" : "new",
		    forks[old], worst[old] < 0 ? -1 : worst[old] / 1000, text);
		if (worst[old] < 0) {
			dprintf(1, "@@TL FAIL: %s refused: %s\n", NAME, strerror(g_err));
			bad = 1;
			break;
		}
		if (old == 0 && (worst[0] > ms * 1000 / 4 || figure(text, "walk_us") < ms * 900 ||
		    figure(text, "take_us") > 100000 || figure(text, "tries") < 2))
			bad = 1;             /* the new walk starts with room for one task: its retry has to run */
	}
	(void)kill(h, SIGKILL);
	(void)waitpid(h, &st, 0);
	long after = -1;
	for (int i = 0; i < 50; i++) {          /* ended tasks go when their last reference does, a little later */
		usleep(100000);
		if (readout(text, sizeof(text)) == 0 && (after = figure(text, "terminated_now")) <= before)
			break;
	}
	if (!bad && worst[1] < ms * 1000 / 2) {
		dprintf(1, "@@TL the old walk did not stop the forks either: this run shows nothing\n");
		bad = 1;
	}
	if (after > before)
		bad = 1;
	dprintf(1, "@@TL %s: new walk longest fork %ld ms of a %ld ms hold, old walk %ld ms; ended tasks with references "
	    "%ld before, %ld after\n", bad ? "FAIL" : "PASS", worst[0] / 1000, ms, worst[1] / 1000, before, after);
	return bad;
}
