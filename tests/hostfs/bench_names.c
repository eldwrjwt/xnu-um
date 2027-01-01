/*
 * Many writers in one folder of a case-insensitive export: each file is looked up, created as NAME.new, written and
 * renamed to NAME, as programs save files. Prints files per second against the number of files already in the folder,
 * and how often the host read the whole folder again.
 * Usage: bench_names DIR THREADS FILES [own]
 *   DIR      an empty folder; the files stay there
 *   FILES    for all threads together
 *   own      a folder for each thread instead of a common one
 * Ends with a check of every name: found in other letters, and not found under a name that is not there.
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#define _GNU_SOURCE
#include <inttypes.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "hostfs.h"
#include "hostfs_darwin.h"

#define STEPS 8
#define MAXT 256

static int nthr, nfiles, own;
static um_hfd_t dir[MAXT];
static atomic_int next, bad;
static _Atomic uint64_t done_at[STEPS], worst;
static uint64_t builds_at[STEPS];

static uint64_t
now_ns(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static void
fail(const char *what, const char *name, int64_t r)
{
	if (atomic_fetch_add(&bad, 1) < 10) {
		fprintf(stderr, "FAIL %s %s: %" PRId64 "\n", what, name, r);
	}
}

static void
one(um_hfd_t d, int i)
{
	char name[64], tmp[72], text[256];
	struct um_hfs_attr a;
	um_hfd_t h = -1;
	int64_t r;

	snprintf(name, sizeof(name), "Name-%08d.plist", i);
	snprintf(tmp, sizeof(tmp), "%s.new", name);
	memset(text, 'x', sizeof(text));
	r = hostfs_lookup(d, tmp, 0, &h, &a);
	if (r != -D_ENOENT) {
		fail("lookup before the create", tmp, r);
		return;
	}
	r = hostfs_create(d, tmp, 0100644, 1, NULL, &h, &a);
	if (r != 0) {
		fail("create", tmp, r);
		return;
	}
	r = hostfs_write(h, 0, text, sizeof(text));
	if (r != (int64_t)sizeof(text)) {
		fail("write", tmp, r);
	}
	r = hostfs_rename(d, tmp, d, name, 0);
	if (r != 0) {
		fail("rename", tmp, r);
	}
	hostfs_close(h);
}

static void *
run(void *arg)
{
	const int me = (int)(intptr_t)arg;
	const int step = (nfiles + STEPS - 1) / STEPS;
	int i;

	while ((i = atomic_fetch_add(&next, 1)) < nfiles) {
		const uint64_t t0 = now_ns();
		uint64_t t, w;

		one(dir[own ? me : 0], i);
		t = now_ns();
		w = atomic_load(&worst);
		while (t - t0 > w && !atomic_compare_exchange_weak(&worst, &w, t - t0)) {
		}
		if ((i + 1) % step == 0 || i + 1 == nfiles) {
			atomic_store(&done_at[i / step], t);
			hostfs_fold_counts(NULL, NULL, &builds_at[i / step], NULL, NULL);
		}
	}
	return NULL;
}

static void
check(void)
{
	for (int i = 0; i < nfiles; i++) {
		char name[64];
		struct um_hfs_attr a;
		um_hfd_t h = -1;
		int hits = 0;

		for (int k = 0; k < (own ? nthr : 1); k++) {
			snprintf(name, sizeof(name), "nAME-%08d.PLIST", i);
			if (hostfs_lookup(dir[k], name, 0, &h, &a) == 0) {
				hits++;
				hostfs_close(h);
			}
			snprintf(name, sizeof(name), "name-%08d.plist.NEW", i);
			if (hostfs_lookup(dir[k], name, 0, &h, &a) != -D_ENOENT) {
				fail("a name that was renamed is still found", name, 0);
			}
		}
		if (hits != 1) {
			fail("places a name is found", name, hits);
		}
	}
}

int
main(int argc, char **argv)
{
	struct hostfs_export_opts o;
	pthread_t th[MAXT];
	um_hfd_t root = -1;
	uint64_t t0, last, b0, b1;
	int64_t id;

	if (argc < 4 || (nthr = atoi(argv[2])) < 1 || nthr > MAXT || (nfiles = atoi(argv[3])) < STEPS) {
		fprintf(stderr, "usage: bench_names DIR THREADS FILES [own]\n");
		return 2;
	}
	own = argc > 4 && !strcmp(argv[4], "own");
	memset(&o, 0, sizeof(o));
	o.case_insensitive = 1;
	id = hostfs_export_add(0, argv[1], &o);
	if (id < 0 || hostfs_root(0, &root) != 0) {
		fprintf(stderr, "no export of %s: %" PRId64 "\n", argv[1], id);
		return 1;
	}
	for (int i = 0; i < (own ? nthr : 1); i++) {
		char name[32];
		struct um_hfs_attr a;

		snprintf(name, sizeof(name), "folder%d", i);
		if (hostfs_create(root, name, 0040755, 2, NULL, &dir[i], &a) != 0) {
			fprintf(stderr, "the folder is not empty\n");
			return 1;
		}
	}
	hostfs_fold_counts(NULL, NULL, &b0, NULL, NULL);
	b1 = b0;
	t0 = last = now_ns();
	for (int i = 0; i < nthr; i++) {
		if (pthread_create(&th[i], NULL, run, (void *)(intptr_t)i) != 0) {
			return 1;
		}
	}
	for (int i = 0; i < nthr; i++) {
		pthread_join(th[i], NULL);
	}
	for (int i = 0; i < STEPS; i++) {
		const uint64_t t = atomic_load(&done_at[i]);

		if (t > last) {
			printf("@@BN threads %d %s files %6d: %7.0f files/s, folder read %" PRIu64 " times\n", nthr,
			    own ? "own folders" : "one folder", (i + 1) * ((nfiles + STEPS - 1) / STEPS),
			    (double)((nfiles + STEPS - 1) / STEPS) * 1e9 / (double)(t - last), builds_at[i] - b1);
			last = t;
			b1 = builds_at[i];
		}
	}
	printf("@@BN threads %d %s all: %.2f s, slowest file %.1f ms\n", nthr, own ? "own folders" : "one folder",
	    (double)(last - t0) / 1e9, (double)atomic_load(&worst) / 1e6);
	check();
	printf("@@BN threads %d: %s\n", nthr, atomic_load(&bad) ? "FAIL" : "PASS");
	return atomic_load(&bad) != 0;
}
