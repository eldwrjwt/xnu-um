/*
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 *
 * test_fdovl MERGED UPPER: P-FD2 on an overlayfs export (lockcut's request, 29 Dec). MERGED is an overlay mount whose
 * lower layer holds o1 = "lower1", o2 = "lower2", o3 = "lower3" (made by the caller, fdovl-in.sh); UPPER is its upper dir.
 * The write reopen copies the file up while the node's handle is still the old read fd of the lower file.
 *  1. o1: read (read fd = handle), write (copy-up through /proc/self/fd), read again through hostfs: new data; the
 *     upper file has it; one fd; a fresh fs_open read fd (hostfs_new_rdfd) sees it; a DAX dup taken before the write
 *     is printed (INFO, not checked: it is the same open file as before P-FD2)
 *  2. o2: two handles of one lower file: h_a reads (read fd handle), h_b writes (copy-up), h_a reads again (INFO line
 *     and checked against what the same sequence gave before P-FD2: run this test on both builds and compare)
 *  3. o3: write before any read (O_PATH handle), then read: new data, one fd
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "hostfs.h"
#include "hostfs_darwin.h"
#include "hostfs_internal.h"

int64_t hostfs_new_rdfd(um_hfd_t f);

static int checks, fails;
#define CHECK(c) do { checks++; if (!(c)) { fails++; fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)
#define CHECKEQ(a, b) do { long long _a = (long long)(a), _b = (long long)(b); checks++; if (_a != _b) { fails++; \
	fprintf(stderr, "FAIL %s:%d: %s = %lld, want %lld\n", __FILE__, __LINE__, #a, _a, _b); } } while (0)

/* fds of this process whose link target ends in "/name" (overlay fds show the merged path) */
static int
fds_named(const char *name)
{
	DIR *d = opendir("/proc/self/fd");
	struct dirent *de;
	char lp[64], tgt[PATH_MAX], suf[64];
	int n = 0;
	if (!d) {
		return -1;
	}
	snprintf(suf, sizeof(suf), "/%s", name);
	while ((de = readdir(d))) {
		ssize_t l;
		int fd;
		if (de->d_name[0] == '.' || (fd = atoi(de->d_name)) == dirfd(d)) {
			continue;
		}
		snprintf(lp, sizeof(lp), "/proc/self/fd/%d", fd);
		l = readlink(lp, tgt, sizeof(tgt) - 1);
		if (l <= 0) {
			continue;
		}
		tgt[l] = 0;
		n += l >= (ssize_t)strlen(suf) && strcmp(tgt + l - strlen(suf), suf) == 0;
	}
	closedir(d);
	return n;
}

static int64_t
lk(um_hfd_t dir, const char *name, um_hfd_t *h)
{
	struct um_hfs_attr a;
	return hostfs_lookup(dir, name, 0, h, &a);
}

static void
file_read(const char *dir, const char *name, char *buf, size_t n)
{
	char p[PATH_MAX];
	int fd;
	snprintf(p, sizeof(p), "%s/%s", dir, name);
	memset(buf, 0, n);
	fd = open(p, O_RDONLY);
	if (fd >= 0) {
		if (read(fd, buf, n - 1) < 0) {
			buf[0] = 0;
		}
		close(fd);
	} else {
		snprintf(buf, n, "<open: %s>", strerror(errno));
	}
}

int
main(int argc, char **argv)
{
	struct hostfs_export_opts o;
	um_hfd_t root, h1, ha, hb, h3;
	char buf[64], up[64];
	int64_t h0;
	if (argc < 3) {
		fprintf(stderr, "usage: test_fdovl MERGED UPPER\n");
		return 64;
	}
	memset(&o, 0, sizeof(o));
	CHECKEQ(hostfs_export_add(6, argv[1], &o), 0);
	CHECKEQ(hostfs_root(6, &root), 0);
	h0 = hostfs_handle_fds();

	/* 1 */
	CHECKEQ(lk(root, "o1", &h1), 0);
	CHECKEQ(hostfs_read(h1, 0, buf, 6), 6);
	CHECK(memcmp(buf, "lower1", 6) == 0);
	file_read(argv[2], "o1", up, sizeof(up));
	CHECK(strncmp(up, "<open:", 6) == 0);             /* not copied up by the read */
	{
		int d1 = (int)hostfs_dup_rdfd(h1), nr;
		CHECK(d1 >= 0);
		CHECKEQ(hostfs_write(h1, 0, "W", 1), 1);   /* copy-up */
		file_read(argv[2], "o1", up, sizeof(up));
		CHECK(strcmp(up, "Wower1") == 0);
		CHECKEQ(hostfs_read(h1, 0, buf, 6), 6);
		CHECK(memcmp(buf, "Wower1", 6) == 0);
		nr = (int)hostfs_new_rdfd(h1);
		CHECK(nr >= 0);
		memset(buf, 0, sizeof(buf));
		CHECKEQ(pread(nr, buf, 6, 0), 6);
		CHECK(memcmp(buf, "Wower1", 6) == 0);
		memset(buf, 0, sizeof(buf));
		printf("INFO o1 dax dup taken before the copy-up reads: %.6s\n", pread(d1, buf, 6, 0) == 6 ? buf : "<error>");
		close(d1);
		close(nr);
	}
	CHECKEQ(fds_named("o1"), 1);
	CHECKEQ(hostfs_handle_fds(), h0 + 1);

	/* 2 */
	CHECKEQ(lk(root, "o2", &ha), 0);
	CHECKEQ(lk(root, "o2", &hb), 0);
	CHECKEQ(hostfs_read(ha, 0, buf, 6), 6);
	CHECKEQ(hostfs_write(hb, 0, "V", 1), 1);       /* copy-up through the other node */
	memset(buf, 0, sizeof(buf));
	CHECKEQ(hostfs_read(ha, 0, buf, 6), 6);
	printf("INFO o2 the other node's read after the copy-up: %.6s\n", buf);
	CHECK(memcmp(buf, "Vower2", 6) == 0);
	file_read(argv[2], "o2", up, sizeof(up));
	CHECK(strcmp(up, "Vower2") == 0);
	CHECKEQ(fds_named("o2"), 2);                   /* one per node */

	/* 3 */
	CHECKEQ(lk(root, "o3", &h3), 0);
	CHECKEQ(hostfs_write(h3, 0, "U", 1), 1);
	CHECKEQ(hostfs_read(h3, 0, buf, 6), 6);
	CHECK(memcmp(buf, "Uower3", 6) == 0);
	CHECKEQ(fds_named("o3"), 1);

	CHECKEQ(hostfs_close(h1), 0);
	CHECKEQ(hostfs_close(ha), 0);
	CHECKEQ(hostfs_close(hb), 0);
	CHECKEQ(hostfs_close(h3), 0);
	CHECKEQ(hostfs_handle_fds(), h0);
	CHECKEQ(hostfs_close(root), 0);
	CHECKEQ(hostfs_export_remove(6), 0);
	printf("test_fdovl: %s: %d checks, %d failed\n", argv[1], checks, fails);
	return fails != 0;
}
