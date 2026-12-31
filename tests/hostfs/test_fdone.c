/*
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 *
 * test_fdone DIR: P-FD2, one host fd per open regular file. Unprivileged (permission checks must apply).
 *  1. read: the O_PATH handle is replaced by the read fd (one fd for the path, not O_PATH, O_RDONLY)
 *  2. write after the swap: the O_RDWR reopen through /proc/self/fd works from a read fd; one fd, O_RDWR
 *  3. file made unreadable (chmod 000) after the read: reads go on; the write reopen restores u+rw as before
 *  4. unlinked while open (after the read, and before any read): read, write and getattr still work
 *  5. renamed while open: a write lands in the renamed file
 *  6. DAX dups (hostfs_dup_rdfd) and fs_open fds (hostfs_new_rdfd, hostfs_dup_rwfd) outlive the swap and the close
 *  7. create: one O_RDWR fd (no dup)
 *  8. setattr mode on a swapped node
 *  9. 8 threads x mixed ops on 16 files: no error, every file back to one fd, exact handle fd count
 * 10. everything closed: handle fds and process fds back to the start
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "hostfs.h"
#include "hostfs_darwin.h"
#include "hostfs_internal.h"

int64_t hostfs_dup_rwfd(um_hfd_t f);
int64_t hostfs_new_rdfd(um_hfd_t f);

static int checks, fails;
#define CHECK(c) do { checks++; if (!(c)) { fails++; fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)
#define CHECKEQ(a, b) do { long long _a = (long long)(a), _b = (long long)(b); checks++; if (_a != _b) { fails++; \
	fprintf(stderr, "FAIL %s:%d: %s = %lld, want %lld\n", __FILE__, __LINE__, #a, _a, _b); } } while (0)

static char g_exp[2100];

static long
nfds(void)
{
	DIR *d = opendir("/proc/self/fd");
	struct dirent *de;
	long n = 0;
	if (!d) {
		return -1;
	}
	while ((de = readdir(d))) {
		n += de->d_name[0] != '.';
	}
	closedir(d);
	return n - 1;
}

/* fds of this process naming the host file (path, or "path (deleted)"): how many, and the access mode of the last
   (O_PATH reported as -1) */
static int
fds_of(const char *path, int *mode)
{
	DIR *d = opendir("/proc/self/fd");
	struct dirent *de;
	char lp[64], tgt[PATH_MAX], del[PATH_MAX + 16];
	int n = 0;
	*mode = -2;
	if (!d) {
		return -1;
	}
	snprintf(del, sizeof(del), "%s (deleted)", path);
	while ((de = readdir(d))) {
		ssize_t l;
		int fd;
		if (de->d_name[0] == '.') {
			continue;
		}
		fd = atoi(de->d_name);
		if (fd == dirfd(d)) {
			continue;
		}
		snprintf(lp, sizeof(lp), "/proc/self/fd/%d", fd);
		l = readlink(lp, tgt, sizeof(tgt) - 1);
		if (l <= 0) {
			continue;
		}
		tgt[l] = 0;
		if (strcmp(tgt, path) == 0 || strcmp(tgt, del) == 0) {
			int fl = fcntl(fd, F_GETFL);
			n++;
			*mode = (fl & O_PATH) ? -1 : (fl & O_ACCMODE);
		}
	}
	closedir(d);
	return n;
}

static void
mkfile(const char *name, const char *data)
{
	char p[2300];
	int fd;
	snprintf(p, sizeof(p), "%s/%s", g_exp, name);
	fd = open(p, O_CREAT | O_TRUNC | O_WRONLY, 0644);
	CHECK(fd >= 0 && write(fd, data, strlen(data)) == (ssize_t)strlen(data));
	close(fd);
}

static void
hpath(const char *name, char *out, size_t n)
{
	snprintf(out, n, "%s/%s", g_exp, name);
}

static int64_t
lk(um_hfd_t dir, const char *name, um_hfd_t *h)
{
	struct um_hfs_attr a;
	return hostfs_lookup(dir, name, 0, h, &a);
}

static void
host_read(const char *name, char *buf, size_t n)
{
	char p[2300];
	int fd;
	ssize_t r;
	hpath(name, p, sizeof(p));
	memset(buf, 0, n);
	fd = open(p, O_RDONLY);
	CHECK(fd >= 0);
	r = fd >= 0 ? read(fd, buf, n - 1) : -1;
	CHECK(r >= 0);
	if (fd >= 0) {
		close(fd);
	}
}

#define NT 8
#define NFILE 16
#define ROUNDS 3000
static um_hfd_t g_th[NFILE];
static int g_terr;

static void *
worker(void *arg)
{
	unsigned s = (unsigned)(uintptr_t)arg * 2654435761u + 1;
	char b[64];
	for (int i = 0; i < ROUNDS; i++) {
		um_hfd_t h;
		int64_t r;
		s = s * 1103515245u + 12345u;
		h = g_th[(s >> 8) % NFILE];
		switch ((s >> 16) % 6) {
		case 0:
		case 1:
			r = hostfs_read(h, 0, b, sizeof(b));
			break;
		case 2:
			r = hostfs_write(h, 1 + (s >> 20) % 8, "w", 1);
			break;
		case 3: {
			struct um_hfs_attr a;
			r = hostfs_getattr(h, &a);
			break;
		}
		case 4:
			r = hostfs_dup_rdfd(h);
			if (r >= 0) {
				if (pread((int)r, b, 1, 0) != 1) {
					r = -1;
				}
				close((int)r);
			}
			break;
		default:
			r = hostfs_new_rdfd(h);
			if (r >= 0) {
				close((int)r);
			}
			break;
		}
		if (r < 0) {
			__atomic_add_fetch(&g_terr, 1, __ATOMIC_RELAXED);
		}
	}
	return NULL;
}

int
main(int argc, char **argv)
{
	char base[2048], p[2300], q[2300], buf[256];
	struct hostfs_export_opts o;
	struct um_hfs_attr a;
	um_hfd_t root, h1, h2, h3, h3b, h4, h5, h6, h7;
	long n0;
	int64_t h0, r;
	int m, i;
	if (argc < 2) {
		fprintf(stderr, "usage: test_fdone DIR\n");
		return 64;
	}
	snprintf(base, sizeof(base), "%s/fdone-%d", argv[1], (int)getpid());
	snprintf(g_exp, sizeof(g_exp), "%s/exp", base);
	CHECK(mkdir(base, 0755) == 0);
	CHECK(mkdir(g_exp, 0755) == 0);
	mkfile("f1", "one");
	mkfile("f2", "two");
	mkfile("f3", "three");
	mkfile("f3b", "threeb");
	mkfile("f4", "four");
	mkfile("f5", "five");
	mkfile("f7", "seven");
	for (i = 0; i < NFILE; i++) {
		char nm[16];
		snprintf(nm, sizeof(nm), "t%02d", i);
		mkfile(nm, "0123456789");
	}
	memset(&o, 0, sizeof(o));
	CHECKEQ(hostfs_export_add(5, g_exp, &o), 0);
	CHECKEQ(hostfs_root(5, &root), 0);
	n0 = nfds();
	h0 = hostfs_handle_fds();
	CHECKEQ(h0, 1);

	/* 1. read */
	hpath("f1", p, sizeof(p));
	CHECKEQ(lk(root, "f1", &h1), 0);
	CHECKEQ(fds_of(p, &m), 1);
	CHECKEQ(m, -1);                                  /* O_PATH before the first read */
	CHECKEQ(hostfs_read(h1, 0, buf, sizeof(buf)), 3);
	CHECK(memcmp(buf, "one", 3) == 0);
	CHECKEQ(fds_of(p, &m), 1);
	CHECKEQ(m, O_RDONLY);
	CHECKEQ(hostfs_handle_fds(), h0 + 1);
	CHECKEQ(hostfs_read(h1, 1, buf, sizeof(buf)), 2);
	CHECKEQ(hostfs_getattr(h1, &a), 0);
	CHECKEQ(a.size, 3);

	/* 2. write after the swap */
	CHECKEQ(hostfs_write(h1, 0, "W", 1), 1);
	host_read("f1", buf, sizeof(buf));
	CHECK(strcmp(buf, "Wne") == 0);
	CHECKEQ(fds_of(p, &m), 1);
	CHECKEQ(m, O_RDWR);
	CHECKEQ(hostfs_read(h1, 0, buf, sizeof(buf)), 3);
	CHECK(memcmp(buf, "Wne", 3) == 0);
	CHECKEQ(hostfs_handle_fds(), h0 + 1);

	/* 3. unreadable after the read */
	hpath("f2", p, sizeof(p));
	CHECKEQ(lk(root, "f2", &h2), 0);
	CHECKEQ(hostfs_read(h2, 0, buf, sizeof(buf)), 3);
	CHECK(chmod(p, 0) == 0);
	CHECKEQ(open(p, O_RDONLY), -1);                  /* not root: the host refuses a new open */
	CHECKEQ(hostfs_read(h2, 0, buf, sizeof(buf)), 3);
	CHECK(memcmp(buf, "two", 3) == 0);
	CHECKEQ(hostfs_write(h2, 0, "T", 1), 1);         /* the reopen restores u+rw, as before P-FD2 */
	host_read("f2", buf, sizeof(buf));
	CHECK(strcmp(buf, "Two") == 0);
	CHECKEQ(fds_of(p, &m), 1);
	CHECKEQ(m, O_RDWR);

	/* 4. unlinked while open: after the read (read fd as handle) and before any read (O_PATH handle) */
	hpath("f3", p, sizeof(p));
	CHECKEQ(lk(root, "f3", &h3), 0);
	CHECKEQ(hostfs_read(h3, 0, buf, sizeof(buf)), 5);
	CHECKEQ(lk(root, "f3b", &h3b), 0);
	CHECK(unlink(p) == 0);
	hpath("f3b", q, sizeof(q));
	CHECK(unlink(q) == 0);
	CHECKEQ(hostfs_read(h3, 0, buf, sizeof(buf)), 5);
	CHECK(memcmp(buf, "three", 5) == 0);
	CHECKEQ(hostfs_write(h3, 0, "X", 1), 1);
	CHECKEQ(hostfs_read(h3, 0, buf, sizeof(buf)), 5);
	CHECK(memcmp(buf, "Xhree", 5) == 0);
	CHECKEQ(hostfs_getattr(h3, &a), 0);
	CHECKEQ(a.nlink, 0);
	CHECKEQ(fds_of(p, &m), 1);
	CHECKEQ(m, O_RDWR);
	CHECKEQ(hostfs_read(h3b, 0, buf, sizeof(buf)), 6);
	CHECK(memcmp(buf, "threeb", 6) == 0);
	CHECKEQ(hostfs_write(h3b, 0, "Y", 1), 1);
	CHECKEQ(fds_of(q, &m), 1);
	CHECKEQ(m, O_RDWR);

	/* 5. renamed while open */
	hpath("f4", p, sizeof(p));
	hpath("f4r", q, sizeof(q));
	CHECKEQ(lk(root, "f4", &h4), 0);
	CHECKEQ(hostfs_read(h4, 0, buf, sizeof(buf)), 4);
	CHECK(rename(p, q) == 0);
	CHECKEQ(hostfs_write(h4, 0, "R", 1), 1);
	host_read("f4r", buf, sizeof(buf));
	CHECK(strcmp(buf, "Rour") == 0);
	CHECKEQ(fds_of(q, &m), 1);
	CHECKEQ(m, O_RDWR);

	/* 6. DAX dups and fs_open fds */
	hpath("f5", p, sizeof(p));
	CHECKEQ(lk(root, "f5", &h5), 0);
	CHECKEQ(hostfs_read(h5, 0, buf, sizeof(buf)), 4);
	{
		int d1 = (int)hostfs_dup_rdfd(h5), nr, rw;
		CHECK(d1 >= 0);
		CHECKEQ(hostfs_write(h5, 0, "F", 1), 1);    /* swaps the read fd d1 was duped from for an O_RDWR one */
		CHECKEQ(fds_of(p, &m), 2);                  /* the handle + d1 */
		CHECKEQ(pread(d1, buf, 4, 0), 4);
		CHECK(memcmp(buf, "Five", 4) == 0);
		CHECKEQ(fcntl(d1, F_GETFL) & O_ACCMODE, O_RDONLY);
		nr = (int)hostfs_new_rdfd(h5);
		rw = (int)hostfs_dup_rwfd(h5);
		CHECK(nr >= 0 && rw >= 0);
		CHECKEQ(pwrite(rw, "G", 1, 1), 1);
		CHECKEQ(pread(nr, buf, 4, 0), 4);
		CHECK(memcmp(buf, "FGve", 4) == 0);
		CHECKEQ(hostfs_close(h5), 0);
		CHECKEQ(pread(d1, buf, 4, 0), 4);
		CHECK(memcmp(buf, "FGve", 4) == 0);
		CHECKEQ(pwrite(rw, "H", 1, 2), 1);
		CHECKEQ(pread(nr, buf, 4, 0), 4);
		CHECK(memcmp(buf, "FGHe", 4) == 0);
		close(d1);
		close(nr);
		close(rw);
		CHECKEQ(fds_of(p, &m), 0);
	}

	/* 7. create */
	hpath("f6", p, sizeof(p));
	h6 = 0;
	{
		int64_t before = hostfs_handle_fds();
		CHECKEQ(hostfs_create(root, "f6", 0644, 1, NULL, &h6, &a), 0);
		CHECKEQ(hostfs_handle_fds(), before + 1);
		CHECKEQ(fds_of(p, &m), 1);
		CHECKEQ(m, O_RDWR);
		CHECKEQ(hostfs_write(h6, 0, "six", 3), 3);
		CHECKEQ(hostfs_read(h6, 0, buf, sizeof(buf)), 3);
		CHECK(memcmp(buf, "six", 3) == 0);
		CHECKEQ(hostfs_handle_fds(), before + 1);
	}

	/* 8. setattr mode on a swapped (read fd) node */
	CHECKEQ(lk(root, "f7", &h7), 0);
	CHECKEQ(hostfs_read(h7, 0, buf, sizeof(buf)), 5);
	memset(&a, 0, sizeof(a));
	a.mode = 0640;
	CHECKEQ(hostfs_setattr(h7, &a, UM_HFS_SET_MODE), 0);
	CHECKEQ(hostfs_getattr(h7, &a), 0);
	CHECKEQ(a.mode & 07777, 0640);
	hpath("f7", p, sizeof(p));
	CHECKEQ(fds_of(p, &m), 1);
	CHECKEQ(m, O_RDONLY);

	/* 9. threads */
	{
		pthread_t t[NT];
		int64_t before = hostfs_handle_fds();
		for (i = 0; i < NFILE; i++) {
			char nm[16];
			snprintf(nm, sizeof(nm), "t%02d", i);
			CHECKEQ(lk(root, nm, &g_th[i]), 0);
		}
		CHECKEQ(hostfs_handle_fds(), before + NFILE);
		for (i = 0; i < NT; i++) {
			CHECK(pthread_create(&t[i], NULL, worker, (void *)(uintptr_t)(i + 1)) == 0);
		}
		for (i = 0; i < NT; i++) {
			pthread_join(t[i], NULL);
		}
		CHECKEQ(g_terr, 0);
		for (i = 0; i < NFILE; i++) {
			char nm[16];
			snprintf(nm, sizeof(nm), "t%02d", i);
			hpath(nm, p, sizeof(p));
			CHECKEQ(fds_of(p, &m), 1);
			CHECK(m == O_RDONLY || m == O_RDWR);
		}
		CHECKEQ(hostfs_handle_fds(), before + NFILE);
		for (i = 0; i < NFILE; i++) {
			CHECKEQ(hostfs_close(g_th[i]), 0);
		}
	}

	/* 10. close everything */
	CHECKEQ(hostfs_close(h1), 0);
	CHECKEQ(hostfs_close(h2), 0);
	CHECKEQ(hostfs_close(h3), 0);
	CHECKEQ(hostfs_close(h3b), 0);
	CHECKEQ(hostfs_close(h4), 0);
	CHECKEQ(hostfs_close(h6), 0);
	CHECKEQ(hostfs_close(h7), 0);
	CHECKEQ(hostfs_handle_fds(), h0);
	CHECKEQ(nfds(), n0);
	CHECKEQ(hostfs_close(root), 0);
	CHECKEQ(hostfs_handle_fds(), 0);
	CHECKEQ(hostfs_export_remove(5), 0);
	r = fails;
	printf("test_fdone: %s: %d checks, %lld failed\n", base, checks, (long long)r);
	return fails != 0;
}
