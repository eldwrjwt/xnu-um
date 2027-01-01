/*
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 *
 * test_lastname DIR [LOWERLINK]: a file keeps its large extended attributes as long as it has a name, and they go with the
 * last one, also when its names are made and removed at the same moment. DIR is an empty folder or an overlay mount
 * (linkmeta.sh makes both). Leaves its files in DIR.
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>

#include "hostfs.h"
#include "hostfs_darwin.h"

static int fails, checks;
#define CHECK(c) do { checks++; if (!(c)) { fails++; fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)
#define CHECKEQ(a, b) do { long long _a = (long long)(a), _b = (long long)(b); checks++; if (_a != _b) { fails++; \
	fprintf(stderr, "FAIL %s:%d: %s = %lld, want %lld\n", __FILE__, __LINE__, #a, _a, _b); } } while (0)

enum { ROUNDS = 3000, BIG = 5000 };
static const char *dir;
static um_hfd_t root, here, there, file;
static char big[BIG];
static pthread_barrier_t both;
static int64_t r_first, r_second;

static um_hfd_t
mk(um_hfd_t d, const char *name, uint32_t vtype)
{
	um_hfd_t h = -1;
	struct um_hfs_attr a;
	CHECKEQ(hostfs_create(d, name, vtype == D_VDIR ? 0755 : 0644, vtype, NULL, &h, &a), 0);
	return h;
}

static um_hfd_t
mkbig(um_hfd_t d, const char *name)
{
	um_hfd_t h = mk(d, name, D_VREG);
	CHECKEQ(hostfs_setxattr(h, "com.apple.ResourceFork", big, BIG, 0), 0);
	return h;
}

/* files in the store: one for each large attribute */
static int
stored(void)
{
	char p[4200];
	struct dirent *de;
	int n = 0;
	DIR *d;
	snprintf(p, sizeof(p), "%s/.xnu-um/xattr", dir);
	d = opendir(p);
	while (d && (de = readdir(d))) {
		n += de->d_name[0] != '.';
	}
	if (d) {
		closedir(d);
	}
	return n;
}

static int
whole(um_hfd_t h)
{
	char b[BIG];
	return hostfs_getxattr(h, "com.apple.ResourceFork", b, BIG) == BIG && memcmp(b, big, BIG) == 0;
}

static void *
do_remove(void *unused)
{
	(void)unused;
	pthread_barrier_wait(&both);
	r_first = hostfs_remove(here, "a", 0);
	return NULL;
}

static void *
do_replace(void *unused)
{
	(void)unused;
	pthread_barrier_wait(&both);
	r_first = hostfs_rename(here, "new", here, "a", 0);
	return NULL;
}

static void *
do_link(void *unused)
{
	(void)unused;
	pthread_barrier_wait(&both);
	r_second = hostfs_link(file, there, "b");
	return NULL;
}

static void *
do_remove_b(void *unused)
{
	(void)unused;
	pthread_barrier_wait(&both);
	r_second = hostfs_remove(there, "b", 0);
	return NULL;
}

static void
at_once(void *(*one)(void *), void *(*two)(void *))
{
	pthread_t t[2];
	CHECKEQ(pthread_create(&t[0], NULL, one, NULL), 0);
	CHECKEQ(pthread_create(&t[1], NULL, two, NULL), 0);
	pthread_join(t[0], NULL);
	pthread_join(t[1], NULL);
}

int
main(int argc, char **argv)
{
	struct hostfs_export_opts o;
	int kept = 0, lost = 0, left = 0;

	if (argc < 2) {
		fprintf(stderr, "usage: test_lastname DIR [LOWERLINK]\n");
		return 2;
	}
	dir = argv[1];
	memset(&o, 0, sizeof(o));
	o.case_insensitive = 1;
	for (int i = 0; i < BIG; i++) {
		big[i] = (char)(i * 7 + 3);
	}
	CHECKEQ(hostfs_export_add(1, dir, &o), 0);
	CHECKEQ(hostfs_root(1, &root), 0);
	if (fails) {
		return 1;
	}
	here = mk(root, "here", D_VDIR);
	there = mk(root, "there", D_VDIR);
	pthread_barrier_init(&both, NULL, 2);

	/* one after the other: the last name takes the attribute along, no other does */
	file = mkbig(here, "a");
	CHECKEQ(hostfs_link(file, there, "b"), 0);
	CHECKEQ(hostfs_remove(here, "a", 0), 0);
	CHECK(whole(file));
	hostfs_close(mk(here, "new", D_VREG));
	CHECKEQ(hostfs_rename(here, "new", there, "b", 0), 0);
	CHECKEQ(stored(), 0);
	CHECKEQ(hostfs_link(file, here, "again"), -D_ENOENT);           /* what sidecars_drop relies on */
	CHECKEQ(hostfs_remove(there, "b", 0), 0);
	hostfs_close(file);

	/* the only name goes, by a removal or by a rename over it, while another folder gets a link to the file */
	for (int i = 0; i < 2 * ROUNDS; i++) {
		file = mkbig(here, "a");
		if (i % 2) {
			hostfs_close(mk(here, "new", D_VREG));
		}
		at_once(i % 2 ? do_replace : do_remove, do_link);
		CHECKEQ(r_first, 0);
		if (r_second == 0) {
			kept++;
			lost += !whole(file);
			CHECKEQ(hostfs_remove(there, "b", 0), 0);
		} else {
			CHECKEQ(r_second, -D_ENOENT);
		}
		hostfs_close(file);
		if (i % 2) {
			CHECKEQ(hostfs_remove(here, "a", 0), 0);
		}
	}
	CHECKEQ(lost, 0);
	CHECKEQ(stored(), 0);

	/* two names go at once: whoever is last takes the attribute along */
	left = stored();
	for (int i = 0; i < ROUNDS; i++) {
		file = mkbig(here, "a");
		CHECKEQ(hostfs_link(file, there, "b"), 0);
		hostfs_close(file);
		at_once(do_remove, do_remove_b);
		CHECKEQ(r_first, 0);
		CHECKEQ(r_second, 0);
	}
	CHECKEQ(stored() - left, 0);

	printf("  a link was made beside the removal in %d of %d rounds, %d lost the attribute\n", kept, 2 * ROUNDS, lost);
	printf("test_lastname%s: %d checks, %d failures\n", argc > 2 ? " (overlay)" : "", checks, fails);
	return fails != 0;
}
