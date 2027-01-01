/*
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 *
 * test_lowstore make DIR: files with a large extended attribute, most with two names, for an overlay's lower layer.
 * test_lowstore run DIR: on that overlay. One name is changed, which copies its file up, and then loses the attribute
 * in one way or another. The other name must keep it. lowstore.sh does both.
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <stdio.h>
#include <string.h>

#include "hostfs.h"
#include "hostfs_darwin.h"

static int fails, checks;
#define CHECK(c) do { checks++; if (!(c)) { fails++; fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)
#define CHECKEQ(a, b) do { long long _a = (long long)(a), _b = (long long)(b); checks++; if (_a != _b) { fails++; \
	fprintf(stderr, "FAIL %s:%d: %s = %lld, want %lld\n", __FILE__, __LINE__, #a, _a, _b); } } while (0)

enum { BIG = 5000 };
static const char fork_name[] = "com.apple.ResourceFork";
static const char *dir;
static um_hfd_t root;
static char big[BIG], other[BIG];

static um_hfd_t
mkbig(const char *name)
{
	um_hfd_t h = -1;
	struct um_hfs_attr a;
	CHECKEQ(hostfs_create(root, name, 0644, D_VREG, NULL, &h, &a), 0);
	CHECKEQ(hostfs_setxattr(h, fork_name, big, BIG, 0), 0);
	return h;
}

static um_hfd_t
get(const char *name)
{
	um_hfd_t h = -1;
	struct um_hfs_attr a;
	CHECKEQ(hostfs_lookup(root, name, 0, &h, &a), 0);
	return h;
}

static int
has(const char *name, const char *want)
{
	char b[BIG];
	um_hfd_t h = get(name);
	const int64_t r = hostfs_getxattr(h, fork_name, b, BIG);
	hostfs_close(h);
	return r == BIG && memcmp(b, want, BIG) == 0;
}

/* change something small: the overlay copies the file up */
static um_hfd_t
up(const char *name)
{
	um_hfd_t h = get(name);
	CHECKEQ(hostfs_setxattr(h, "small", "v", 1, 0), 0);
	return h;
}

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

static void
make(void)
{
	static const char *const two[][2] = { { "rm", "rm2" }, { "over", "over2" }, { "set", "set2" },
		{ "small", "small2" }, { "del", "del2" }, { "link", "link2" }, { "still", "still2" } };
	for (size_t i = 0; i < sizeof(two) / sizeof(two[0]); i++) {
		um_hfd_t h = mkbig(two[i][0]);
		CHECKEQ(hostfs_link(h, root, two[i][1]), 0);
		hostfs_close(h);
	}
	hostfs_close(mkbig("one"));
	hostfs_close(mkbig("solo"));
}

static void
run(void)
{
	um_hfd_t h;
	int n;

	/* copied up, then removed */
	hostfs_close(up("rm"));
	CHECK(has("rm", big));
	CHECKEQ(hostfs_remove(root, "rm", 0), 0);
	CHECK(has("rm2", big));

	/* copied up, then replaced by a rename */
	hostfs_close(up("over"));
	hostfs_close(mkbig("new"));
	CHECKEQ(hostfs_rename(root, "new", root, "over", 0), 0);
	CHECK(has("over", big));
	CHECK(has("over2", big));

	/* another large value, a small value, no value at all */
	h = get("set");
	CHECKEQ(hostfs_setxattr(h, fork_name, other, BIG, 0), 0);
	hostfs_close(h);
	CHECK(has("set", other));
	CHECK(has("set2", big));
	h = get("small");
	CHECKEQ(hostfs_setxattr(h, fork_name, "tiny", 4, 0), 0);
	CHECKEQ(hostfs_getxattr(h, fork_name, NULL, 0), 4);
	hostfs_close(h);
	CHECK(has("small2", big));
	h = get("del");
	CHECKEQ(hostfs_removexattr(h, fork_name), 0);
	CHECKEQ(hostfs_getxattr(h, fork_name, NULL, 0), -D_ENOATTR);
	hostfs_close(h);
	CHECK(has("del2", big));

	/* a new name for it, then the old one goes, then the new one */
	h = get("link");
	CHECKEQ(hostfs_link(h, root, "link3"), 0);
	hostfs_close(h);
	CHECKEQ(hostfs_remove(root, "link", 0), 0);
	CHECK(has("link3", big));
	CHECKEQ(hostfs_remove(root, "link3", 0), 0);
	CHECK(has("link2", big));

	/* removed without a copy; and files with one name, with and without a copy */
	CHECKEQ(hostfs_remove(root, "still", 0), 0);
	CHECK(has("still2", big));
	hostfs_close(up("one"));
	CHECK(has("one", big));
	CHECKEQ(hostfs_remove(root, "one", 0), 0);
	CHECKEQ(hostfs_remove(root, "solo", 0), 0);

	/* what was written here goes with its file, in each of the ways */
	n = stored();
	hostfs_close(mkbig("x"));
	CHECKEQ(stored(), n + 1);
	CHECKEQ(hostfs_remove(root, "x", 0), 0);
	CHECKEQ(stored(), n);
	h = mkbig("y");
	CHECKEQ(hostfs_setxattr(h, fork_name, other, BIG, 0), 0);
	CHECKEQ(stored(), n + 1);
	CHECKEQ(hostfs_setxattr(h, fork_name, "tiny", 4, 0), 0);
	CHECKEQ(stored(), n);
	CHECKEQ(hostfs_setxattr(h, fork_name, big, BIG, 0), 0);
	CHECKEQ(hostfs_removexattr(h, fork_name), 0);
	CHECKEQ(stored(), n);
	hostfs_close(h);
	/* also for a lower file that got its value here: the mark is of the copy */
	h = get("rm2");
	CHECKEQ(hostfs_setxattr(h, fork_name, other, BIG, 0), 0);
	hostfs_close(h);
	CHECKEQ(stored(), n + 1);
	CHECKEQ(hostfs_remove(root, "rm2", 0), 0);
	CHECKEQ(stored(), n);
}

int
main(int argc, char **argv)
{
	struct hostfs_export_opts o;
	if (argc != 3 || (strcmp(argv[1], "make") != 0 && strcmp(argv[1], "run") != 0)) {
		fprintf(stderr, "usage: test_lowstore make|run DIR\n");
		return 2;
	}
	dir = argv[2];
	for (int i = 0; i < BIG; i++) {
		big[i] = (char)(i * 7 + 3);
		other[i] = (char)(i * 5 + 1);
	}
	memset(&o, 0, sizeof(o));
	o.case_insensitive = 1;
	CHECKEQ(hostfs_export_add(1, dir, &o), 0);
	CHECKEQ(hostfs_root(1, &root), 0);
	if (fails == 0) {
		argv[1][0] == 'm' ? make() : run();
	}
	printf("test_lowstore %s: %d checks, %d failures\n", argv[1], checks, fails);
	return fails != 0;
}
