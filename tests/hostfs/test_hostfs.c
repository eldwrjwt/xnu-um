/*
 * Functional tests for the hostfs host backend: drives the hfs_* ops exactly like the kernel would.
 * Usage: test_hostfs [scratch-dir]   (default: $TMPDIR or /tmp). Run as an unprivileged user.
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <pthread.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/xattr.h>
#include <time.h>
#include <unistd.h>

#include "hostfs.h"
#include "hostfs_darwin.h"

static int fails, checks;
#define CHECK(c) do { checks++; if (!(c)) { fails++; fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)
#define CHECKEQ(a, b) do { long long _a = (long long)(a), _b = (long long)(b); checks++; \
	if (_a != _b) { fails++; fprintf(stderr, "FAIL %s:%d: %s == %lld, want %s == %lld\n", __FILE__, __LINE__, #a, _a, #b, _b); } } while (0)

static char base[4096];

static void
sh(const char *fmt, const char *arg)
{
	char cmd[8192];
	snprintf(cmd, sizeof(cmd), fmt, arg);
	checks++;
	if (system(cmd) != 0) {
		fails++;
		fprintf(stderr, "FAIL: shell check: %s\n", cmd);
	}
}

static um_hfd_t
mk(um_hfd_t dir, const char *name, uint32_t mode, uint32_t vtype, const char *tgt)
{
	um_hfd_t h = -1;
	struct um_hfs_attr a;
	int64_t r = hostfs_create(dir, name, mode, vtype, tgt, &h, &a);
	if (r != 0) {
		fprintf(stderr, "create %s -> %" PRId64 "\n", name, r);
		return -1;
	}
	return h;
}

static um_hfd_t
lk(um_hfd_t dir, const char *name, struct um_hfs_attr *a)
{
	um_hfd_t h = -1;
	struct um_hfs_attr tmp;
	int64_t r = hostfs_lookup(dir, name, 0, &h, a ? a : &tmp);
	return r == 0 ? h : r;
}

struct rd_arg {
	um_hfd_t f;
	int ok;
};

static void *
reader(void *p)
{
	struct rd_arg *a = p;
	char buf[4096];
	a->ok = 1;
	for (int i = 0; i < 2000; i++) {
		uint64_t off = (uint64_t)(i % 64) * 4096;
		if (hostfs_read(a->f, off, buf, sizeof(buf)) != (int64_t)sizeof(buf) || buf[0] != (char)(off / 4096)) {
			a->ok = 0;
		}
	}
	return NULL;
}

static void
test_basic(void)
{
	char exp[4200], hostpath[4400], buf[65536];
	um_hfd_t root, f, d, l, c, h2;
	struct um_hfs_attr a, b;
	struct um_hfs_statfs sf;
	struct hostfs_export_opts o;
	struct stat st;
	uint64_t cookie;
	int64_t r;

	snprintf(exp, sizeof(exp), "%s/exp", base);
	mkdir(exp, 0755);
	memset(&o, 0, sizeof(o));
	CHECKEQ(hostfs_export_add(0, exp, &o), 0);
	CHECKEQ(hostfs_export_add(0, exp, &o), -D_EBUSY);
	CHECKEQ(hostfs_root(0, &root), 0);
	CHECKEQ(hostfs_root(5, &f), -D_ENXIO);
	CHECKEQ(hostfs_getattr(root, &a), 0);
	CHECKEQ(a.mode & D_S_IFMT, D_S_IFDIR);
	CHECKEQ(a.uid, 0);

	/* regular file: write/read/size */
	f = mk(root, "hello", 0644, D_VREG, NULL);
	CHECK(f > 0);
	CHECKEQ(hostfs_write(f, 0, "hello world", 11), 11);
	memset(buf, 0, sizeof(buf));
	CHECKEQ(hostfs_read(f, 6, buf, 100), 5);
	CHECK(memcmp(buf, "world", 5) == 0);
	CHECKEQ(hostfs_read(f, 1000, buf, 10), 0);
	CHECKEQ(hostfs_getattr(f, &a), 0);
	CHECKEQ(a.size, 11);
	CHECKEQ(a.mode, D_S_IFREG | 0644);
	CHECKEQ(a.nlink, 1);

	/* setattr: setuid root, flags, btime, times; host never gets the setuid bit */
	memset(&b, 0, sizeof(b));
	b.mode = 04755;
	b.uid = 0;
	b.gid = 0;
	b.flags = D_UF_HIDDEN | D_SF_RESTRICTED;
	b.btime_ns = 1000000000LL * 1234567;
	b.mtime_ns = 1000000000LL * 2345678 + 5;
	b.atime_ns = 1000000000LL * 3456789;
	CHECKEQ(hostfs_setattr(f, &b, UM_HFS_SET_MODE | UM_HFS_SET_UID | UM_HFS_SET_GID | UM_HFS_SET_FLAGS |
	    UM_HFS_SET_BTIME | UM_HFS_SET_MTIME | UM_HFS_SET_ATIME), 0);
	CHECKEQ(hostfs_getattr(f, &a), 0);
	CHECKEQ(a.mode, D_S_IFREG | 04755);
	CHECKEQ(a.flags, D_UF_HIDDEN | D_SF_RESTRICTED);
	CHECKEQ(a.btime_ns, b.btime_ns);
	CHECKEQ(a.mtime_ns, b.mtime_ns);
	CHECKEQ(a.atime_ns, b.atime_ns);
	snprintf(hostpath, sizeof(hostpath), "%s/hello", exp);
	CHECK(stat(hostpath, &st) == 0 && (st.st_mode & 07777) == 0755);
	{
		char xv[256];
		ssize_t xl = getxattr(hostpath, "user.xnu-um.meta", xv, sizeof(xv) - 1);
		CHECK(xl > 0);
		if (xl > 0) {
			xv[xl] = 0;
			printf("  host user.xnu-um.meta of /hello: \"%s\"\n", xv);
			CHECK(strstr(xv, "mode=0104755") != NULL);
		}
	}
	b.uid = 501;
	b.gid = 20;
	CHECKEQ(hostfs_setattr(f, &b, UM_HFS_SET_UID | UM_HFS_SET_GID), 0);
	CHECKEQ(hostfs_getattr(f, &a), 0);
	CHECKEQ(a.uid, 501);
	CHECKEQ(a.gid, 20);
	CHECKEQ(a.mode, D_S_IFREG | 04755);
	b.flags = D_UF_COMPRESSED;
	CHECKEQ(hostfs_setattr(f, &b, UM_HFS_SET_FLAGS), -D_ENOTSUP);
	/* truncate */
	b.size = 5;
	CHECKEQ(hostfs_setattr(f, &b, UM_HFS_SET_SIZE), 0);
	CHECKEQ(hostfs_getattr(f, &a), 0);
	CHECKEQ(a.size, 5);
	CHECKEQ(hostfs_fsync(f), 0);
#ifdef UM_HOSTOPS_HFS_FSYNC2
	/* Darwin fsync levels; files and directories, unknown level */
	CHECKEQ(hostfs_fsync2(f, UM_HFS_FSYNC_DATA), 0);
	CHECKEQ(hostfs_fsync2(f, UM_HFS_FSYNC_FULL), 0);
	CHECKEQ(hostfs_fsync2(f, UM_HFS_FSYNC_BARRIER), 0);
	CHECKEQ(hostfs_fsync2(f, 3), -D_EINVAL);
	CHECKEQ(hostfs_fsync2(root, UM_HFS_FSYNC_DATA), 0);
	CHECKEQ(hostfs_fsync2(root, UM_HFS_FSYNC_FULL), 0);
	CHECKEQ(hostfs_fsync2(root, UM_HFS_FSYNC_BARRIER), 0);
	CHECKEQ(hostfs_write(f, 5, "!", 1), 1);
	CHECKEQ(hostfs_fsync2(f, UM_HFS_FSYNC_DATA), 0);
	{
		int hfd2 = open(hostpath, O_RDONLY);
		char c6[8] = { 0 };
		CHECK(hfd2 >= 0 && pread(hfd2, c6, 6, 0) == 6 && memcmp(c6, "hello!", 6) == 0);
		if (hfd2 >= 0) {
			close(hfd2);
		}
	}
	CHECKEQ(hostfs_getattr(f, &a), 0);
	CHECKEQ(a.size, 6);
	b.size = 5;
	CHECKEQ(hostfs_setattr(f, &b, UM_HFS_SET_SIZE), 0);
	if (getenv("HOSTFS_FSYNC_BENCH") != NULL) {
		/* per level: N x (4 KiB pwrite at a moving offset + sync), mean µs; then plain fsync for comparison */
		int nb = atoi(getenv("HOSTFS_FSYNC_BENCH"));
		um_hfd_t bf = mk(root, "fsbench", 0644, D_VREG, NULL);
		static char blk[4096];
		memset(blk, 'b', sizeof(blk));
		for (int lv = 0; lv < 4 && bf > 0 && nb > 0; lv++) {
			struct timespec t0, t1;
			clock_gettime(CLOCK_MONOTONIC, &t0);
			for (int i = 0; i < nb; i++) {
				(void)hostfs_write(bf, (uint64_t)(i % 64) * sizeof(blk), blk, sizeof(blk));
				if (lv < 3) {
					(void)hostfs_fsync2(bf, (uint32_t)lv);
				} else {
					(void)hostfs_fsync(bf);
				}
			}
			clock_gettime(CLOCK_MONOTONIC, &t1);
			printf("  fsync bench: %s n=%d mean_us=%.1f\n", lv == 0 ? "DATA(sync_file_range)" : lv == 1 ? "FULL(fsync)" :
			    lv == 2 ? "BARRIER(fdatasync)" : "hfs_fsync", nb,
			    ((double)(t1.tv_sec - t0.tv_sec) * 1e9 + (double)(t1.tv_nsec - t0.tv_nsec)) / 1e3 / nb);
		}
		if (bf > 0) {
			hostfs_close(bf);
		}
	}
#endif

	/* large sparse file > 4 GiB */
	{
		um_hfd_t s = mk(root, "sparse", 0600, D_VREG, NULL);
		uint64_t off = 5ull << 30;
		CHECKEQ(hostfs_write(s, off, "Z", 1), 1);
		CHECKEQ(hostfs_getattr(s, &a), 0);
		CHECKEQ(a.size, off + 1);
		CHECK(a.blocks < 1024);   /* sparse: far fewer than 10M 512-byte blocks */
		CHECKEQ(hostfs_read(s, off, buf, 10), 1);
		CHECK(buf[0] == 'Z');
		CHECKEQ(hostfs_read(s, 1ull << 30, buf, 4), 4);
		CHECK(buf[0] == 0 && buf[3] == 0);
		CHECKEQ(hostfs_close(s), 0);
	}

	/* directories, symlinks, device placeholders */
	d = mk(root, "dir", 0755, D_VDIR, NULL);
	CHECK(d > 0);
	CHECKEQ(hostfs_getattr(d, &a), 0);
	CHECKEQ(a.mode, D_S_IFDIR | 0755);
	l = mk(d, "lnk", 0755, D_VLNK, "../../../../etc/passwd");
	CHECK(l > 0);
	CHECKEQ(hostfs_getattr(l, &a), 0);
	CHECKEQ(a.mode & D_S_IFMT, D_S_IFLNK);
	r = hostfs_readlink(l, buf, sizeof(buf));
	CHECKEQ(r, (int64_t)strlen("../../../../etc/passwd"));
	CHECK(r > 0 && memcmp(buf, "../../../../etc/passwd", (size_t)r) == 0);
	/* the host never follows guest symlinks */
	CHECKEQ(lk(l, "x", NULL), -D_ENOTDIR);
	CHECKEQ(hostfs_read(l, 0, buf, 10), -D_EINVAL);
	CHECKEQ(hostfs_readlink(f, buf, 10), -D_EINVAL);
	c = mk(d, "console", D_S_IFCHR | 0620, 0, NULL);
	CHECK(c > 0);
	memset(&b, 0, sizeof(b));
	b.rdev = (0u << 24) | 0;
	b.rdev = (4u << 24) | 7;
	CHECKEQ(hostfs_setattr(c, &b, UM_HFS_SET_RDEV), 0);
	CHECKEQ(hostfs_getattr(c, &a), 0);
	CHECKEQ(a.mode, D_S_IFCHR | 0620);
	CHECKEQ(a.rdev, (4u << 24) | 7);
	h2 = mk(d, "fifo", 0644, D_VFIFO, NULL);
	CHECKEQ(hostfs_getattr(h2, &a), 0);
	CHECKEQ(a.mode, D_S_IFIFO | 0644);
	CHECKEQ(hostfs_close(h2), 0);

	/* escapes */
	CHECKEQ(lk(root, "a/b", NULL), -D_EINVAL);
	CHECKEQ(lk(root, "", NULL), -D_EINVAL);
	{
		um_hfd_t up = lk(root, "..", &a);
		struct um_hfs_attr ra;
		hostfs_getattr(root, &ra);
		CHECK(up > 0);
		CHECKEQ(a.ino, ra.ino);
		hostfs_close(up);
		up = lk(d, "..", &a);
		CHECK(up > 0);
		CHECKEQ(a.ino, ra.ino);
		hostfs_close(up);
	}
	/* a symlink planted on the host that points outside: returned as a link, not followed */
	snprintf(hostpath, sizeof(hostpath), "%s/evil", exp);
	CHECK(symlink("/etc", hostpath) == 0);
	{
		um_hfd_t ev = lk(root, "evil", &a);
		CHECK(ev > 0);
		CHECKEQ(a.mode & D_S_IFMT, D_S_IFLNK);
		CHECKEQ(lk(ev, "passwd", NULL), -D_ENOTDIR);
		CHECKEQ(hostfs_getxattr(ev, "x", buf, 10), -D_ENOATTR);
		CHECKEQ(hostfs_setxattr(ev, "x", "1", 1, 0), -D_ENOTSUP);
		hostfs_close(ev);
	}
	CHECKEQ(lk(root, "nonexistent", NULL), -D_ENOENT);
	CHECKEQ(lk(f, "x", NULL), -D_ENOTDIR);

	/* hard links */
	CHECKEQ(hostfs_link(f, d, "hello2"), 0);
	CHECKEQ(hostfs_getattr(f, &a), 0);
	CHECKEQ(a.nlink, 2);
	{
		um_hfd_t h = lk(d, "hello2", &b);
		CHECK(h > 0);
		CHECKEQ(b.ino, a.ino);
		CHECKEQ(b.mode, D_S_IFREG | 04755);   /* metadata is per inode */
		hostfs_close(h);
	}
	CHECKEQ(hostfs_link(d, root, "dirlink"), -D_EPERM);
	CHECKEQ(hostfs_link(f, d, "hello2"), -D_EEXIST);
	CHECKEQ(hostfs_link(l, root, "lnk2"), 0);   /* hard link to a symlink */

	/* rename variants */
	{
		um_hfd_t x = mk(root, "ra", 0644, D_VREG, NULL), y = mk(root, "rb", 0644, D_VREG, NULL);
		hostfs_write(x, 0, "A", 1);
		hostfs_write(y, 0, "B", 1);
		CHECKEQ(hostfs_rename(root, "ra", root, "rb", D_RENAME_EXCL), -D_EEXIST);
		CHECKEQ(hostfs_rename(root, "ra", root, "rb", D_RENAME_SWAP), 0);
		CHECKEQ(hostfs_read(x, 0, buf, 1), 1);
		CHECK(buf[0] == 'A');
		{
			um_hfd_t z = lk(root, "rb", NULL);
			CHECKEQ(hostfs_read(z, 0, buf, 1), 1);
			CHECK(buf[0] == 'A');
			hostfs_close(z);
		}
		CHECKEQ(hostfs_rename(root, "ra", d, "rc", D_RENAME_EXCL), 0);
		CHECKEQ(lk(root, "ra", NULL), -D_ENOENT);
		CHECKEQ(hostfs_rename(d, "rc", root, "rb", 0), 0);   /* replace */
		CHECKEQ(hostfs_rename(root, "nope", root, "x", 0), -D_ENOENT);
		CHECKEQ(hostfs_rename(root, "dir", d, "sub", 0), -D_EINVAL); /* into itself */
		CHECKEQ(hostfs_rename(root, "rb", root, "x", D_RENAME_SWAP | D_RENAME_EXCL), -D_EINVAL);
		hostfs_close(x);
		hostfs_close(y);
	}

	/* remove */
	{
		um_hfd_t sd = mk(d, "sub", 0755, D_VDIR, NULL);
		um_hfd_t sf2 = mk(sd, "f", 0644, D_VREG, NULL);
		CHECKEQ(hostfs_remove(d, "sub", 1), -D_ENOTEMPTY);
		CHECKEQ(hostfs_remove(d, "sub", 0), -D_EPERM);
		CHECKEQ(hostfs_write(sf2, 0, "keep", 4), 4);
		CHECKEQ(hostfs_remove(sd, "f", 0), 0);
		/* unlinked but open: still readable (unix semantics) */
		CHECKEQ(hostfs_read(sf2, 0, buf, 4), 4);
		CHECKEQ(hostfs_getattr(sf2, &a), 0);
		CHECKEQ(a.nlink, 0);
		CHECKEQ(hostfs_remove(d, "sub", 1), 0);
		hostfs_close(sf2);
		hostfs_close(sd);
	}

	/* xattrs */
	{
		static char big[300000];
		char lst[1024];
		CHECKEQ(hostfs_getxattr(f, "com.apple.FinderInfo", NULL, 0), -D_ENOATTR);
		CHECKEQ(hostfs_setxattr(f, "com.apple.FinderInfo", "0123456789abcdef0123456789abcdef", 32, 0), 0);
		CHECKEQ(hostfs_getxattr(f, "com.apple.FinderInfo", NULL, 0), 32);
		CHECKEQ(hostfs_getxattr(f, "com.apple.FinderInfo", buf, 8), -D_ERANGE);
		CHECKEQ(hostfs_getxattr(f, "com.apple.FinderInfo", buf, 64), 32);
		CHECK(memcmp(buf, "0123456789abcdef", 16) == 0);
		CHECKEQ(hostfs_setxattr(f, "com.apple.FinderInfo", "x", 1, D_XATTR_CREATE), -D_EEXIST);
		CHECKEQ(hostfs_setxattr(f, "new", "x", 1, D_XATTR_REPLACE), -D_ENOATTR);
		CHECKEQ(hostfs_setxattr(f, "empty", "", 0, 0), 0);
		CHECKEQ(hostfs_getxattr(f, "empty", buf, 10), 0);
		for (size_t i = 0; i < sizeof(big); i++) {
			big[i] = (char)(i * 7 + 3);
		}
		CHECKEQ(hostfs_setxattr(f, "com.apple.ResourceFork", big, sizeof(big), 0), 0);
		CHECKEQ(hostfs_getxattr(f, "com.apple.ResourceFork", NULL, 0), (int64_t)sizeof(big));
		{
			static char back[300000];
			CHECKEQ(hostfs_getxattr(f, "com.apple.ResourceFork", back, sizeof(back)), (int64_t)sizeof(big));
			CHECK(memcmp(back, big, sizeof(big)) == 0);
			CHECKEQ(hostfs_getxattr(f, "com.apple.ResourceFork", back, 100), -D_ERANGE);
		}
		r = hostfs_listxattr(f, NULL, 0);
		CHECKEQ(r, (int64_t)(strlen("com.apple.FinderInfo") + 1 + strlen("empty") + 1 + strlen("com.apple.ResourceFork") + 1));
		CHECKEQ(hostfs_listxattr(f, lst, 5), -D_ERANGE);
		r = hostfs_listxattr(f, lst, sizeof(lst));
		CHECK(r > 0 && memmem(lst, (size_t)r, "com.apple.ResourceFork", 23) != NULL);
		snprintf(hostpath, sizeof(hostpath), "%s/.xnu-um/xattr", exp);
		sh("test $(ls %s | wc -l) -eq 1", hostpath);
		/* shrink the big one back inline: the sidecar goes away */
		CHECKEQ(hostfs_setxattr(f, "com.apple.ResourceFork", "small", 5, D_XATTR_REPLACE), 0);
		CHECKEQ(hostfs_getxattr(f, "com.apple.ResourceFork", buf, sizeof(buf)), 5);
		sh("test $(ls %s | wc -l) -eq 0", hostpath);
		CHECKEQ(hostfs_setxattr(f, "com.apple.ResourceFork", big, sizeof(big), 0), 0);
		CHECKEQ(hostfs_removexattr(f, "com.apple.ResourceFork"), 0);
		CHECKEQ(hostfs_removexattr(f, "com.apple.ResourceFork"), -D_ENOATTR);
		sh("test $(ls %s | wc -l) -eq 0", hostpath);
		/* sidecar of a hard-linked file survives unlinking one link, dies with the last */
		CHECKEQ(hostfs_setxattr(f, "big", big, sizeof(big), 0), 0);
		CHECKEQ(hostfs_remove(d, "hello2", 0), 0);
		sh("test $(ls %s | wc -l) -eq 1", hostpath);
		CHECKEQ(hostfs_getxattr(f, "big", NULL, 0), (int64_t)sizeof(big));
		CHECKEQ(hostfs_setxattr(d, "dirattr", "v", 1, 0), 0);
		CHECKEQ(hostfs_getxattr(d, "dirattr", buf, 4), 1);
		CHECKEQ(hostfs_getxattr(f, "", buf, 4), -D_EINVAL);
		{
			char longname[200];
			memset(longname, 'n', 150);
			longname[150] = 0;
			CHECKEQ(hostfs_setxattr(f, longname, "v", 1, 0), -D_ENAMETOOLONG);
		}
		/* the guest cannot see or touch the store */
		CHECKEQ(lk(root, ".xnu-um", NULL), -D_ENOENT);
		CHECKEQ(hostfs_create(root, ".xnu-um", 0755, D_VDIR, NULL, &h2, &a), -D_EPERM);
		CHECKEQ(hostfs_remove(root, ".xnu-um", 1), -D_ENOENT);
		CHECKEQ(hostfs_rename(root, ".xnu-um", root, "stolen", 0), -D_EPERM);
	}
	CHECKEQ(hostfs_remove(root, "hello", 0), 0);
	sh("test $(ls %s | wc -l) -eq 0", hostpath);

	/* readdir with small buffers: every entry exactly once, cookies resumable */
	{
		um_hfd_t big = mk(root, "many", 0755, D_VDIR, NULL);
		static int seen[600];
		int total = 0, dots = 0, calls = 0, again_ok = 1;
		char name[32];
		for (int i = 0; i < 600; i++) {
			snprintf(name, sizeof(name), "file%03d", i);
			um_hfd_t x = mk(big, name, 0644, D_VREG, NULL);
			hostfs_close(x);
		}
		cookie = 0;
		for (;;) {
			uint64_t before = cookie;
			r = hostfs_readdir(big, &cookie, buf, 512);
			if (r <= 0) {
				break;
			}
			calls++;
			/* re-reading from the same cookie yields the same first record */
			if (calls % 7 == 0) {
				char buf2[512];
				uint64_t c2 = before;
				int64_t r2 = hostfs_readdir(big, &c2, buf2, 512);
				if (r2 != r || memcmp(buf, buf2, (size_t)r) != 0 || c2 != cookie) {
					again_ok = 0;
				}
			}
			for (int64_t off = 0; off < r;) {
				struct um_hfs_dirent *de = (struct um_hfs_dirent *)(buf + off);
				CHECK(de->reclen % 8 == 0 && de->reclen > 0);
				CHECK(strlen(de->name) == de->namelen);
				if (!strcmp(de->name, ".") || !strcmp(de->name, "..")) {
					dots++;
				} else {
					int idx = atoi(de->name + 4);
					if (idx >= 0 && idx < 600) {
						seen[idx]++;
					}
					CHECKEQ(de->type, D_DT_REG);
					total++;
				}
				off += de->reclen;
			}
		}
		CHECKEQ(r, 0);
		CHECKEQ(total, 600);
		CHECKEQ(dots, 2);
		CHECK(again_ok);
		CHECK(calls > 10);
		{
			int ok = 1;
			for (int i = 0; i < 600; i++) {
				ok &= seen[i] == 1;
			}
			CHECK(ok);
		}
		CHECKEQ(hostfs_readdir(big, &cookie, buf, 512), 0);   /* stays at EOF */
		cookie = 0;
		CHECKEQ(hostfs_readdir(big, &cookie, buf, 16), -D_EINVAL);
		CHECKEQ(hostfs_readdir(f, &cookie, buf, 512), -D_ENOTDIR);
		hostfs_close(big);
	}
	/* root listing hides .xnu-um */
	{
		int hidden = 1;
		cookie = 0;
		while ((r = hostfs_readdir(root, &cookie, buf, sizeof(buf))) > 0) {
			for (int64_t off = 0; off < r;) {
				struct um_hfs_dirent *de = (struct um_hfs_dirent *)(buf + off);
				if (!strcmp(de->name, ".xnu-um")) {
					hidden = 0;
				}
				off += de->reclen;
			}
		}
		CHECK(hidden);
	}
	/* a directory the host user can read but not search: readdir reopens it through /proc (openat "." needs exec) */
	{
		um_hfd_t nx = mk(root, "noexec", 0755, D_VDIR, NULL), x = mk(nx, "inside", 0644, D_VREG, NULL);
		int found = 0;
		char nxp[4400];
		hostfs_close(x);
		snprintf(nxp, sizeof(nxp), "%s/noexec", exp);
		CHECKEQ(chmod(nxp, 0600), 0);
		cookie = 0;
		while ((r = hostfs_readdir(nx, &cookie, buf, sizeof(buf))) > 0) {
			for (int64_t off = 0; off < r;) {
				struct um_hfs_dirent *de = (struct um_hfs_dirent *)(buf + off);
				found += !strcmp(de->name, "inside");
				off += de->reclen;
			}
		}
		CHECKEQ(r, 0);
		CHECKEQ(found, 1);
		CHECKEQ(chmod(nxp, 0755), 0);
		hostfs_close(nx);
	}
#ifdef UM_HOSTOPS_HFS_READDIRPLUS
	/* readdirplus: the same entries and cookies as readdir, each with what lookup returns */
	{
		um_hfd_t pd = mk(root, "plus", 0755, D_VDIR, NULL), x;
		struct um_hfs_attr la;
		uint64_t c1 = 0, c2 = 0;
		int n1 = 0, n2 = 0, same = 1, attrs = 1, dots = 0, small = 0;
		char pbuf[4096];
		x = mk(pd, "reg", 0640, D_VREG, NULL);
		CHECKEQ(hostfs_write(x, 0, "12345", 5), 5);
		hostfs_close(x);
		hostfs_close(mk(pd, "sub", 0700, D_VDIR, NULL));
		hostfs_close(mk(pd, "lnk", 0777, D_VLNK, "reg"));
		hostfs_close(mk(pd, "fifo", 0600, D_VFIFO, NULL));
		while ((r = hostfs_readdir(pd, &c1, buf, sizeof(buf))) > 0) {
			for (int64_t off = 0; off < r; off += ((struct um_hfs_dirent *)(buf + off))->reclen) {
				n1++;
			}
		}
		/* small buffers: one or two records per call, resumed by cookie */
		while ((r = hostfs_readdirplus(pd, &c2, pbuf, 160)) > 0) {
			small++;
			for (int64_t off = 0; off < r;) {
				struct um_hfs_direntplus *p = (struct um_hfs_direntplus *)(void *)(pbuf + off);
				CHECK(p->reclen % 8 == 0 && p->reclen >= sizeof(*p));
				CHECK(strlen(p->name) == p->namelen);
				n2++;
				if (!strcmp(p->name, ".") || !strcmp(p->name, "..")) {
					dots++;
					same &= p->attr_err == -D_EINVAL;
				} else {
					um_hfd_t h3;
					int64_t lr = hostfs_lookup(pd, p->name, 0, &h3, &la);
					if (lr == 0) {
						hostfs_close(h3);
					}
					attrs &= lr == 0 && p->attr_err == 0 && memcmp(&la, &p->attr, sizeof(la)) == 0 &&
					    p->ino == la.ino && p->type == ((la.mode & D_S_IFMT) >> 12);
				}
				off += p->reclen;
			}
		}
		CHECKEQ(r, 0);
		CHECKEQ(n2, n1);
		CHECKEQ(n2, 6);
		CHECKEQ(dots, 2);
		CHECK(same);
		CHECK(attrs);
		CHECK(small >= 3);
		CHECKEQ(c2, c1);                                       /* same end cookie as readdir */
		c2 = 0;
		CHECKEQ(hostfs_readdirplus(pd, &c2, pbuf, 64), -D_EINVAL);   /* cannot hold one record */
		CHECKEQ(hostfs_readdirplus(f, &c2, pbuf, sizeof(pbuf)), -D_ENOTDIR);
		/* the root listing hides the store here too */
		{
			int hidden = 1;
			c2 = 0;
			while ((r = hostfs_readdirplus(root, &c2, pbuf, sizeof(pbuf))) > 0) {
				for (int64_t off = 0; off < r; off += ((struct um_hfs_direntplus *)(void *)(pbuf + off))->reclen) {
					hidden &= strcmp(((struct um_hfs_direntplus *)(void *)(pbuf + off))->name, ".xnu-um") != 0;
				}
			}
			CHECK(hidden);
		}
		hostfs_close(pd);
	}
#endif
#ifdef UM_HOSTOPS_HFS_READDIRPLUSX
	/* readdirplusx: readdirplus's entries, cookies and attributes, plus FinderInfo / resource fork / "has xattrs",
	   as listxattr and getxattr see them (a 2 KiB resource fork goes to the sidecar store) */
	{
		um_hfd_t pd = mk(root, "plusx", 0755, D_VDIR, NULL), x;
		uint64_t c1 = 0, c2 = 0;
		int n1 = 0, n2 = 0, same = 1, small = 0, seen = 0;
		char pbuf[4096], fi[32], big[2048];
		memset(big, 'r', sizeof(big));
		for (int i = 0; i < 32; i++) {
			fi[i] = (char)(i + 1);
		}
		x = mk(pd, "fi", 0644, D_VREG, NULL);
		CHECKEQ(hostfs_setxattr(x, "com.apple.FinderInfo", fi, 32, 0), 0);
		hostfs_close(x);
		x = mk(pd, "rsrc", 0644, D_VREG, NULL);
		CHECKEQ(hostfs_setxattr(x, "com.apple.ResourceFork", big, sizeof(big), 0), 0);
		CHECKEQ(hostfs_setxattr(x, "com.apple.FinderInfo", "short", 5, 0), 0);
		hostfs_close(x);
		x = mk(pd, "other", 0644, D_VREG, NULL);
		CHECKEQ(hostfs_setxattr(x, "com.apple.quarantine", "q", 1, 0), 0);
		hostfs_close(x);
		x = mk(pd, "dir", 0755, D_VDIR, NULL);
		CHECKEQ(hostfs_setxattr(x, "com.apple.FinderInfo", fi, 32, 0), 0);
		CHECKEQ(hostfs_setxattr(x, "com.apple.ResourceFork", "", 0, 0), 0);
		hostfs_close(x);
		hostfs_close(mk(pd, "none", 0644, D_VREG, NULL));
		hostfs_close(mk(pd, "lnk", 0777, D_VLNK, "fi"));
		while ((r = hostfs_readdirplus(pd, &c1, pbuf, sizeof(pbuf))) > 0) {
			for (int64_t off = 0; off < r; off += ((struct um_hfs_direntplus *)(void *)(pbuf + off))->reclen) {
				n1++;
			}
		}
		while ((r = hostfs_readdirplusx(pd, &c2, pbuf, 240)) > 0) {
			small++;
			for (int64_t off = 0; off < r;) {
				struct um_hfs_direntplusx *p = (struct um_hfs_direntplusx *)(void *)(pbuf + off);
				uint32_t want = 0;
				uint64_t rl = 0;
				CHECK(p->reclen % 8 == 0 && p->reclen >= sizeof(*p));
				CHECK(strlen(p->name) == p->namelen);
				n2++;
				if (!strcmp(p->name, ".") || !strcmp(p->name, "..")) {
					same &= p->attr_err == -D_EINVAL && p->xflags == 0;
				} else {
					um_hfd_t h3;
					struct um_hfs_attr la;
					int64_t lr = hostfs_lookup(pd, p->name, 0, &h3, &la);
					same &= lr == 0 && p->attr_err == 0 && memcmp(&la, &p->attr, sizeof(la)) == 0 && p->ino == la.ino;
					if (lr == 0) {
						hostfs_close(h3);
					}
					if (!strcmp(p->name, "fi")) {
						want = UM_HFS_X_ANY | UM_HFS_X_FINDERINFO;
					} else if (!strcmp(p->name, "rsrc")) {
						want = UM_HFS_X_ANY | UM_HFS_X_RSRC;   /* FinderInfo of 5 bytes: not reported */
						rl = sizeof(big);
					} else if (!strcmp(p->name, "other")) {
						want = UM_HFS_X_ANY;
					} else if (!strcmp(p->name, "dir")) {
						want = UM_HFS_X_ANY | UM_HFS_X_FINDERINFO | UM_HFS_X_RSRC;
					}
					same &= p->xflags == want && p->rsrc_length == rl;
					if (want & UM_HFS_X_FINDERINFO) {
						same &= memcmp(p->finderinfo, fi, 32) == 0;
					} else {
						static const char z[32];
						same &= memcmp(p->finderinfo, z, 32) == 0;
					}
					seen++;
				}
				off += p->reclen;
			}
		}
		CHECKEQ(r, 0);
		CHECKEQ(n2, n1);
		CHECKEQ(seen, 6);
		CHECK(same);
		CHECK(small >= 3);
		CHECKEQ(c2, c1);
		c2 = 0;
		CHECKEQ(hostfs_readdirplusx(pd, &c2, pbuf, 64), -D_EINVAL);
		CHECKEQ(hostfs_readdirplusx(f, &c2, pbuf, sizeof(pbuf)), -D_ENOTDIR);
		hostfs_close(pd);
	}
#endif

	/* concurrent reads on one handle */
	{
		um_hfd_t m = mk(root, "mt", 0644, D_VREG, NULL);
		pthread_t th[4];
		struct rd_arg ra[4];
		for (int i = 0; i < 64; i++) {
			memset(buf, i, 4096);
			hostfs_write(m, (uint64_t)i * 4096, buf, 4096);
		}
		for (int i = 0; i < 4; i++) {
			ra[i].f = m;
			pthread_create(&th[i], NULL, reader, &ra[i]);
		}
		for (int i = 0; i < 4; i++) {
			pthread_join(th[i], NULL);
			CHECK(ra[i].ok);
		}
		hostfs_close(m);
	}

	CHECKEQ(hostfs_statfs(root, &sf), 0);
	CHECK(sf.bsize > 0 && sf.blocks > 0);
	CHECKEQ(sf.case_sensitive, 1);
	printf("  statfs: bsize=%" PRIu64 " blocks=%" PRIu64 " bfree=%" PRIu64 " files=%" PRIu64 " case_sensitive=%u\n",
	    sf.bsize, sf.blocks, sf.bfree, sf.files, sf.case_sensitive);
#ifdef UM_HOSTOPS_HFS_TREE_ID
	/* the same root with the same options is one tree; other options or another root are not; ids are
	   fixed at export time and never reused (an unexport changes no live export's id) */
	CHECK(sf.tree_id != 0);
	{
		um_hfd_t r2;
		struct um_hfs_statfs s2;
		struct hostfs_export_opts o2 = o;
		uint32_t t_ro, t_base;
#define TID(ex, out) do { um_hfd_t r_; CHECKEQ(hostfs_root((ex), &r_), 0); CHECKEQ(hostfs_statfs(r_, &s2), 0); \
		(out) = s2.tree_id; hostfs_close(r_); } while (0)
		uint32_t t9, t10;
		(void)r2;
		CHECKEQ(hostfs_export_add(9, exp, &o), 0);
		TID(9, t9);
		CHECKEQ(t9, sf.tree_id);
		CHECKEQ(hostfs_export_remove(9), 0);
		o2.read_only = 1;
		CHECKEQ(hostfs_export_add(9, exp, &o2), 0);
		TID(9, t_ro);
		CHECK(t_ro != 0 && t_ro != sf.tree_id);
		CHECKEQ(hostfs_export_remove(9), 0);
		CHECKEQ(hostfs_export_add(9, base, &o), 0);
		TID(9, t_base);
		CHECK(t_base != 0 && t_base != sf.tree_id && t_base != t_ro);
		CHECKEQ(hostfs_export_remove(9), 0);
		/* 9 and 10 both on exp; unexport 9, export base at 9: new id, 10 keeps its id */
		CHECKEQ(hostfs_export_add(9, exp, &o), 0);
		CHECKEQ(hostfs_export_add(10, exp, &o), 0);
		TID(10, t10);
		CHECKEQ(t10, sf.tree_id);
		CHECKEQ(hostfs_export_remove(9), 0);
		CHECKEQ(hostfs_export_add(9, base, &o), 0);
		TID(9, t9);
		CHECK(t9 != sf.tree_id && t9 != t_base && t9 != t_ro);
		TID(10, t10);
		CHECKEQ(t10, sf.tree_id);
		CHECKEQ(hostfs_export_remove(9), 0);
		CHECKEQ(hostfs_export_remove(10), 0);
#undef TID
	}
#endif

	/* stale handles */
	CHECKEQ(hostfs_close(f), 0);
	CHECKEQ(hostfs_close(f), -D_EBADF);
	CHECKEQ(hostfs_getattr(f, &a), -D_EBADF);
	CHECKEQ(hostfs_getattr(0, &a), -D_EBADF);
	CHECKEQ(hostfs_getattr(-5, &a), -D_EBADF);

	hostfs_close(c);
	hostfs_close(l);
	hostfs_close(d);
	hostfs_close(root);
	CHECKEQ(hostfs_open_handles(), 0);
	CHECKEQ(hostfs_export_remove(0), 0);
}

static void
test_case_insensitive(void)
{
	char exp[4200], buf[256];
	struct hostfs_export_opts o;
	struct um_hfs_attr a, b;
	struct um_hfs_statfs sf;
	um_hfd_t root, f, h;

	snprintf(exp, sizeof(exp), "%s/ci", base);
	mkdir(exp, 0755);
	memset(&o, 0, sizeof(o));
	o.case_insensitive = 1;
	CHECKEQ(hostfs_export_add(1, exp, &o), 0);
	CHECKEQ(hostfs_root(1, &root), 0);
	CHECKEQ(hostfs_statfs(root, &sf), 0);
	CHECKEQ(sf.case_sensitive, 0);
	f = mk(root, "ReadMe.TXT", 0644, D_VREG, NULL);
	CHECK(f > 0);
	hostfs_getattr(f, &a);
	h = lk(root, "readme.txt", &b);
	CHECK(h > 0);
	CHECKEQ(b.ino, a.ino);
	hostfs_close(h);
	h = lk(root, "README.TXT", &b);
	CHECK(h > 0);
	hostfs_close(h);
	CHECKEQ(hostfs_create(root, "README.txt", 0644, D_VREG, NULL, &h, &b), -D_EEXIST);
	CHECKEQ(hostfs_create(root, "readme.txt", 0755, D_VDIR, NULL, &h, &b), -D_EEXIST);
	/* case-only rename keeps the inode and changes the stored case */
	CHECKEQ(hostfs_rename(root, "readme.txt", root, "README.md.txt", 0), 0);
	CHECKEQ(hostfs_rename(root, "readme.MD.txt", root, "Readme.Md.Txt", 0), 0);
	{
		uint64_t cookie = 0;
		int found = 0;
		int64_t r;
		static char dbuf[8192];
		while ((r = hostfs_readdir(root, &cookie, dbuf, sizeof(dbuf))) > 0) {
			for (int64_t off = 0; off < r;) {
				struct um_hfs_dirent *de = (struct um_hfs_dirent *)(dbuf + off);
				if (!strcmp(de->name, "Readme.Md.Txt")) {
					found++;
				}
				CHECK(strcmp(de->name, "ReadMe.TXT") != 0);
				off += de->reclen;
			}
		}
		CHECKEQ(found, 1);
	}
	/* rename onto an existing case variant replaces it and takes the new case */
	{
		um_hfd_t x = mk(root, "other", 0644, D_VREG, NULL);
		hostfs_write(x, 0, "O", 1);
		CHECKEQ(hostfs_rename(root, "other", root, "README.MD.TXT", D_RENAME_EXCL), -D_EEXIST);
		CHECKEQ(hostfs_rename(root, "other", root, "README.MD.TXT", 0), 0);
		h = lk(root, "readme.md.txt", &b);
		CHECK(h > 0);
		CHECKEQ(hostfs_read(h, 0, buf, 1), 1);
		CHECK(buf[0] == 'O');
		hostfs_close(h);
		hostfs_close(x);
		CHECKEQ(lk(root, "other", NULL), -D_ENOENT);
	}
	/* unicode */
	{
		um_hfd_t u = mk(root, "\xC3\x84rger", 0755, D_VDIR, NULL);   /* Ärger */
		CHECK(u > 0);
		h = lk(root, "\xC3\xA4RGER", NULL);                          /* äRGER */
		CHECK(h > 0);
		hostfs_close(h);
		CHECKEQ(hostfs_link(f, root, "\xC3\xA4rger"), -D_EEXIST);
		CHECKEQ(hostfs_remove(root, "\xC3\xA4RGER", 1), 0);
		CHECKEQ(lk(root, "\xC3\x84rger", NULL), -D_ENOENT);
		hostfs_close(u);
	}
	/* negative lookups stay negative and the cache notices creates */
	CHECKEQ(lk(root, "Library", NULL), -D_ENOENT);
	h = mk(root, "library", 0755, D_VDIR, NULL);
	hostfs_close(h);
	h = lk(root, "Library", NULL);
	CHECK(h > 0);
	hostfs_close(h);
	CHECKEQ(hostfs_remove(root, "LIBRARY", 1), 0);
	CHECKEQ(lk(root, "Library", NULL), -D_ENOENT);
	/* creates add their name to the cached fold table (no rebuild per create), past FOLD_PEND (128) too:
	 * every created name is found by a case variant and blocks a case-variant create; a removed one is gone */
	{
		um_hfd_t dd = mk(root, "Many", 0755, D_VDIR, NULL), x;
		char nm[32], up[32];
		int bad_lk = 0, bad_ex = 0, bad_neg = 0;
		CHECK(dd > 0);
		for (int i = 0; i < 300; i++) {
			snprintf(nm, sizeof(nm), "file%03d.Txt", i);
			snprintf(up, sizeof(up), "FILE%03d.TXT", i);
			bad_neg += lk(dd, up, NULL) != -D_ENOENT;        /* the ENOENT lookup that precedes a guest create */
			x = mk(dd, nm, 0644, D_VREG, NULL);
			CHECK(x > 0);
			hostfs_close(x);
			h = lk(dd, up, NULL);
			bad_lk += h <= 0;
			if (h > 0) {
				hostfs_close(h);
			}
		}
		for (int i = 0; i < 300; i++) {
			snprintf(up, sizeof(up), "fILE%03d.txt", i);
			bad_ex += hostfs_create(dd, up, 0644, D_VREG, NULL, &x, NULL) != -D_EEXIST;
		}
		CHECKEQ(bad_neg, 0);
		CHECKEQ(bad_lk, 0);
		CHECKEQ(bad_ex, 0);
		CHECKEQ(hostfs_remove(dd, "FILE007.txt", 0), 0);
		CHECKEQ(lk(dd, "file007.txt", NULL), -D_ENOENT);
		x = mk(dd, "File007.TXT", 0644, D_VREG, NULL);       /* re-create in another case: found in that case */
		CHECK(x > 0);
		hostfs_close(x);
		h = lk(dd, "fIlE007.tXt", NULL);
		CHECK(h > 0);
		if (h > 0) {
			hostfs_close(h);
		}
		hostfs_close(dd);
	}
	hostfs_close(f);
	hostfs_close(root);
	CHECKEQ(hostfs_open_handles(), 0);
	CHECKEQ(hostfs_export_remove(1), 0);
}

/* a name of dir is found through a case variant (1), or is absent (0); anything else -1 */
static int
ci_has(um_hfd_t dir, const char *variant)
{
	um_hfd_t h = lk(dir, variant, NULL);
	if (h > 0) {
		hostfs_close(h);
		return 1;
	}
	return h == -D_ENOENT ? 0 : -1;
}

static void
upcase(char *dst, const char *src, size_t n)
{
	snprintf(dst, n, "%s", src);
	for (char *p = dst; *p; p++) {
		if (*p >= 'a' && *p <= 'z') {
			*p = (char)(*p - 'a' + 'A');
		} else if (*p >= 'A' && *p <= 'Z') {
			*p = (char)(*p - 'A' + 'a');
		}
	}
}

/*
 * renames and removes update the cached fold table in place. Case collisions (rename A -> a, remove then
 * create in another case, rename over, across directories, exchange, the hard-link no-op rename) and a long
 * temp-write / rename-over / remove churn in one flat directory, checked against a model of the directory through
 * case-variant lookups (they consult the table) and case-variant creates (EEXIST).
 */
static void
test_fold_churn(void)
{
	enum { N = 400, ITER = 3000 };
	char exp[4200], p[4400], nm[64], up[64], tmp[64];
	static char cur[N][64];      /* the model: actual name of slot i, "" = absent */
	struct hostfs_export_opts o;
	struct stat st;
	um_hfd_t root, dd, d2, x, hl;
	int bad = 0, bad_ex = 0;
	unsigned seed = 12345;

	snprintf(exp, sizeof(exp), "%s/ci-churn", base);
	mkdir(exp, 0755);
	memset(&o, 0, sizeof(o));
	o.case_insensitive = 1;
	CHECKEQ(hostfs_export_add(5, exp, &o), 0);
	CHECKEQ(hostfs_root(5, &root), 0);
	dd = mk(root, "Store", 0755, D_VDIR, NULL);
	d2 = mk(root, "Other", 0755, D_VDIR, NULL);
	CHECK(dd > 0 && d2 > 0);
	for (int i = 0; i < N; i++) {
		snprintf(cur[i], sizeof(cur[i]), "Entry%03d.png", i);
		x = mk(dd, cur[i], 0644, D_VREG, NULL);
		CHECK(x > 0);
		hostfs_close(x);
	}
	CHECKEQ(ci_has(dd, "ENTRY000.PNG"), 1);              /* builds the table */

	/* rename A -> a in place: the host holds only the new case, the table finds it by any case */
	x = mk(dd, "Alpha", 0644, D_VREG, NULL);
	hostfs_close(x);
	CHECKEQ(hostfs_rename(dd, "Alpha", dd, "alpha", 0), 0);
	snprintf(p, sizeof(p), "%s/Store/alpha", exp);
	CHECKEQ(stat(p, &st), 0);
	snprintf(p, sizeof(p), "%s/Store/Alpha", exp);
	CHECKEQ(stat(p, &st), -1);
	CHECKEQ(ci_has(dd, "ALPHA"), 1);
	CHECKEQ(hostfs_create(dd, "aLPHA", 0644, D_VREG, NULL, &x, NULL), -D_EEXIST);
	/* remove, then create in another case */
	x = mk(dd, "Beta", 0644, D_VREG, NULL);
	hostfs_close(x);
	CHECKEQ(hostfs_remove(dd, "bETA", 0), 0);
	CHECKEQ(ci_has(dd, "beta"), 0);
	x = mk(dd, "BETA", 0644, D_VREG, NULL);
	CHECK(x > 0);
	hostfs_close(x);
	CHECKEQ(ci_has(dd, "beta"), 1);
	CHECKEQ(hostfs_create(dd, "Beta", 0644, D_VREG, NULL, &x, NULL), -D_EEXIST);
	/* across directories, both tables built */
	CHECKEQ(ci_has(d2, "NOTHING"), 0);
	x = mk(dd, "Gamma", 0644, D_VREG, NULL);
	hostfs_close(x);
	CHECKEQ(hostfs_rename(dd, "GAMMA", d2, "Gamma2", 0), 0);
	CHECKEQ(ci_has(dd, "gamma"), 0);
	CHECKEQ(ci_has(d2, "GAMMA2"), 1);
	x = mk(dd, "gamma", 0644, D_VREG, NULL);               /* the old name is free again */
	CHECK(x > 0);
	hostfs_close(x);
	CHECKEQ(hostfs_rename(d2, "gamma2", dd, "GAMMA", 0), 0);   /* back over the variant (replace path) */
	CHECKEQ(ci_has(d2, "gamma2"), 0);
	CHECKEQ(ci_has(dd, "Gamma"), 1);
	/* exchange: every name stays */
	x = mk(dd, "S1", 0644, D_VREG, NULL);
	hostfs_close(x);
	x = mk(dd, "S2", 0644, D_VREG, NULL);
	hostfs_close(x);
	CHECKEQ(hostfs_rename(dd, "s1", dd, "s2", D_RENAME_SWAP), 0);
	CHECKEQ(ci_has(dd, "s1"), 1);
	CHECKEQ(ci_has(dd, "s2"), 1);
	/* two hard links of one inode: rename(2) succeeds and changes nothing; both names stay */
	hl = mk(dd, "Hl1", 0644, D_VREG, NULL);
	CHECK(hl > 0);
	CHECKEQ(hostfs_link(hl, dd, "Hl2"), 0);
	CHECKEQ(ci_has(dd, "HL2"), 1);
	CHECKEQ(hostfs_rename(dd, "Hl1", dd, "Hl2", 0), 0);
	snprintf(p, sizeof(p), "%s/Store/Hl1", exp);
	if (stat(p, &st) == 0) {
		CHECKEQ(ci_has(dd, "hL1"), 1);
	} else {
		CHECKEQ(ci_has(dd, "hL1"), 0);
	}
	CHECKEQ(ci_has(dd, "hL2"), 1);
	hostfs_close(hl);

	/* churn: write a temp file, rename it over a slot (in a new case), or remove a slot / re-create it in another
	   case; every step checks one name through the table */
	for (int it = 0; it < ITER; it++) {
		int i = (int)((seed = seed * 1103515245u + 12345u) >> 8) % N;
		int op = (int)((seed = seed * 1103515245u + 12345u) >> 8) % 3;
		if (op == 0 || !cur[i][0]) {
			snprintf(tmp, sizeof(tmp), ".tmp-%d.TMP", it);
			x = mk(dd, tmp, 0644, D_VREG, NULL);
			bad += x <= 0;
			if (x > 0) {
				hostfs_close(x);
			}
			snprintf(nm, sizeof(nm), (it & 1) ? "entry%03d.PNG" : "ENTRY%03d.png", i);
			/* over the existing slot: the guest sees one name, so it renames onto the name it has */
			bad += hostfs_rename(dd, tmp, dd, cur[i][0] ? cur[i] : nm, 0) != 0;
			if (!cur[i][0]) {
				snprintf(cur[i], sizeof(cur[i]), "%s", nm);
			}
			bad += ci_has(dd, tmp) != 0;
		} else if (op == 1) {
			bad += hostfs_remove(dd, cur[i], 0) != 0;
			cur[i][0] = 0;
		} else {
			upcase(nm, cur[i], sizeof(nm));
			bad += hostfs_rename(dd, cur[i], dd, nm, 0) != 0;     /* case-only rename */
			snprintf(cur[i], sizeof(cur[i]), "%s", nm);
		}
		snprintf(nm, sizeof(nm), "eNtRy%03d.pNg", i);
		bad += ci_has(dd, nm) != (cur[i][0] != 0);
	}
	CHECKEQ(bad, 0);
	bad = 0;
	for (int i = 0; i < N; i++) {
		snprintf(nm, sizeof(nm), "EnTrY%03d.PnG", i);
		bad += ci_has(dd, nm) != (cur[i][0] != 0);
		if (cur[i][0]) {
			snprintf(up, sizeof(up), "entry%03d.png", i);
			bad_ex += hostfs_create(dd, up, 0644, D_VREG, NULL, &x, NULL) != -D_EEXIST;
			snprintf(p, sizeof(p), "%s/Store/%.63s", exp, cur[i]);   /* the host holds the model's exact name */
			bad += stat(p, &st) != 0;
		}
	}
	CHECKEQ(bad, 0);
	CHECKEQ(bad_ex, 0);
	hostfs_close(d2);
	hostfs_close(dd);
	hostfs_close(root);
	CHECKEQ(hostfs_open_handles(), 0);
	CHECKEQ(hostfs_export_remove(5), 0);
}

struct race_arg {
	um_hfd_t dir;
	_Atomic int stop;
	long lookups;
};

/* missing-name lookups: each one consults the fold table and rebuilds it whenever the directory's stamp moved */
static void *
race_reader(void *p)
{
	struct race_arg *a = p;
	while (!a->stop) {
		um_hfd_t h = lk(a->dir, "Nothing.Here", NULL);
		if (h > 0) {
			hostfs_close(h);
		}
		a->lookups++;
	}
	return NULL;
}

/*
 * A create or rename whose note lands on a table another thread rebuilt after the host call already holds the new
 * name: the note must not add it twice (a duplicate outlives the name's removal: a ghost that makes the next create
 * of that name fail with EEXIST while lookups say ENOENT, so XNU's open(O_CREAT) retries forever). The guest's
 * temp-write + rename-over pattern (sh: echo > f.t; mv f.t f) with missing-name lookups beside it.
 */
static void
test_fold_race(void)
{
	enum { ITER = 20000 };
	char exp[4200];
	struct hostfs_export_opts o;
	struct race_arg ra[2];
	pthread_t th[2];
	um_hfd_t root, dd, x;
	int bad_c = 0, bad_r = 0;

	snprintf(exp, sizeof(exp), "%s/ci-race", base);
	mkdir(exp, 0755);
	memset(&o, 0, sizeof(o));
	o.case_insensitive = 1;
	CHECKEQ(hostfs_export_add(5, exp, &o), 0);
	CHECKEQ(hostfs_root(5, &root), 0);
	dd = mk(root, "Rdc", 0755, D_VDIR, NULL);
	CHECK(dd > 0);
	for (int i = 0; i < 300; i++) {
		char nm[32];
		snprintf(nm, sizeof(nm), "p.%d", i);
		x = mk(dd, nm, 0644, D_VREG, NULL);
		if (x > 0) {
			hostfs_close(x);
		}
	}
	for (int i = 0; i < 2; i++) {
		ra[i].dir = dd;
		ra[i].stop = 0;
		ra[i].lookups = 0;
		pthread_create(&th[i], NULL, race_reader, &ra[i]);
	}
	for (int it = 0; it < ITER; it++) {
		int64_t r = hostfs_create(dd, "cnt.t", 0644, D_VREG, NULL, &x, NULL);
		if (r != 0) {
			if (bad_c++ < 3) {
				fprintf(stderr, "fold race: create cnt.t at step %d -> %" PRId64 "\n", it, r);
			}
			continue;
		}
		hostfs_close(x);
		bad_r += hostfs_rename(dd, "cnt.t", dd, "cnt", 0) != 0;
	}
	for (int i = 0; i < 2; i++) {
		ra[i].stop = 1;
		pthread_join(th[i], NULL);
	}
	printf("  fold race: %d create/rename steps, %ld + %ld concurrent missing-name lookups\n", ITER, ra[0].lookups,
	    ra[1].lookups);
	CHECKEQ(bad_c, 0);
	CHECKEQ(bad_r, 0);
	CHECKEQ(ci_has(dd, "CNT.T"), 0);
	CHECKEQ(ci_has(dd, "CNT"), 1);
	hostfs_close(dd);
	hostfs_close(root);
	CHECKEQ(hostfs_open_handles(), 0);
	CHECKEQ(hostfs_export_remove(5), 0);
}

/* somebody outside this process adds a name; then a change of our own must not hide it */
static void
test_fold_outside(void)
{
	char exp[4200], p[4400], nm[32], up[32];
	struct hostfs_export_opts o;
	um_hfd_t root, dd, x;
	int bad = 0;

	snprintf(exp, sizeof(exp), "%s/ci-outside", base);
	mkdir(exp, 0755);
	memset(&o, 0, sizeof(o));
	o.case_insensitive = 1;
	CHECKEQ(hostfs_export_add(5, exp, &o), 0);
	CHECKEQ(hostfs_root(5, &root), 0);
	dd = mk(root, "Both", 0755, D_VDIR, NULL);
	CHECK(dd > 0);
	x = mk(dd, "Victim", 0644, D_VREG, NULL);
	hostfs_close(x);
	for (int i = 0; i < 40; i++) {
		const struct timespec tick = { 0, 20000000 };   /* file times move in steps of a clock tick */
		const int back = i % 8 == 6;
		int fd;

		CHECKEQ(ci_has(dd, "NOT.THERE"), 0);            /* the table is there */
		nanosleep(&tick, NULL);
		snprintf(p, sizeof(p), "%s/Both/Outside%d", exp, i);
		fd = open(p, O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC, 0644);
		CHECK(fd >= 0);
		close(fd);
		snprintf(nm, sizeof(nm), "Mine%d", i);
		switch (i % 4) {
		case 0:
			x = mk(dd, nm, 0644, D_VREG, NULL);
			break;
		case 1:
			x = mk(dd, nm, 0755, D_VDIR, NULL);
			break;
		case 2:
			CHECKEQ(hostfs_rename(dd, back ? "Victim2" : "Victim", dd, back ? "Victim" : "Victim2", 0), 0);
			x = -1;
			break;
		default:
			x = mk(dd, nm, 0644, D_VREG, NULL);
			CHECKEQ(hostfs_link(x, dd, "Linked"), 0);
			CHECKEQ(ci_has(dd, "LINKED"), 1);
			CHECKEQ(hostfs_remove(dd, "LINKED", 0), 0);
			CHECKEQ(ci_has(dd, "linked"), 0);
			break;
		}
		if (x > 0) {
			hostfs_close(x);
		}
		snprintf(up, sizeof(up), "OUTSIDE%d", i);
		bad += ci_has(dd, up) != 1;
		bad += hostfs_create(dd, up, 0644, D_VREG, NULL, &x, NULL) != -D_EEXIST;
	}
	CHECKEQ(bad, 0);
	hostfs_close(dd);
	hostfs_close(root);
	CHECKEQ(hostfs_open_handles(), 0);
	CHECKEQ(hostfs_export_remove(5), 0);
}

struct clash_arg {
	um_hfd_t dir, other;
	int me, made, bad;
	pthread_barrier_t *bar;
};

static void *
clash(void *p)
{
	struct clash_arg *a = p;
	const um_hfd_t from = a->me & 2 ? a->other : a->dir, to = a->me & 2 ? a->dir : a->other;

	for (int i = 0; i < 2000; i++) {
		char nm[32], my[32];
		um_hfd_t x = -1;
		int64_t r;

		snprintf(nm, sizeof(nm), a->me & 1 ? "SAME%d" : "same%d", i);
		pthread_barrier_wait(a->bar);
		r = hostfs_create(a->dir, nm, 0644, D_VREG, NULL, &x, NULL);
		if (r == 0) {
			a->made++;
			hostfs_close(x);
		} else {
			a->bad += r != -D_EEXIST;
		}
		/* renames between the two folders in both directions at once */
		snprintf(my, sizeof(my), "Move%d.%d", a->me, i);
		r = hostfs_create(from, my, 0644, D_VREG, NULL, &x, NULL);
		a->bad += r != 0;
		if (r == 0) {
			hostfs_close(x);
			a->bad += hostfs_rename(from, my, to, my, 0) != 0;
		}
	}
	return NULL;
}

/* threads that create one name in different letters: one of them gets it, the others EEXIST */
static void
test_fold_clash(void)
{
	enum { NT = 4 };
	char exp[4200], nm[32];
	struct hostfs_export_opts o;
	struct clash_arg a[NT];
	pthread_barrier_t bar;
	pthread_t th[NT];
	um_hfd_t root, d0, d1;
	int made = 0, bad = 0, lost = 0;

	snprintf(exp, sizeof(exp), "%s/ci-clash", base);
	mkdir(exp, 0755);
	memset(&o, 0, sizeof(o));
	o.case_insensitive = 1;
	CHECKEQ(hostfs_export_add(5, exp, &o), 0);
	CHECKEQ(hostfs_root(5, &root), 0);
	d0 = mk(root, "One", 0755, D_VDIR, NULL);
	d1 = mk(root, "Two", 0755, D_VDIR, NULL);
	CHECK(d0 > 0 && d1 > 0);
	pthread_barrier_init(&bar, NULL, NT);
	for (int i = 0; i < NT; i++) {
		a[i] = (struct clash_arg){ .dir = d0, .other = d1, .me = i, .bar = &bar };
		pthread_create(&th[i], NULL, clash, &a[i]);
	}
	for (int i = 0; i < NT; i++) {
		pthread_join(th[i], NULL);
		made += a[i].made;
		bad += a[i].bad;
	}
	pthread_barrier_destroy(&bar);
	for (int i = 0; i < 2000; i++) {
		snprintf(nm, sizeof(nm), "sAmE%d", i);
		lost += ci_has(d0, nm) != 1;
		for (int k = 0; k < NT; k++) {
			snprintf(nm, sizeof(nm), "mOVE%d.%d", k, i);
			lost += ci_has(k & 2 ? d0 : d1, nm) != 1;
			lost += ci_has(k & 2 ? d1 : d0, nm) != 0;
		}
	}
	CHECKEQ(made, 2000);
	CHECKEQ(bad, 0);
	CHECKEQ(lost, 0);
	hostfs_close(d0);
	hostfs_close(d1);
	hostfs_close(root);
	CHECKEQ(hostfs_open_handles(), 0);
	CHECKEQ(hostfs_export_remove(5), 0);
}

static void
test_readonly(void)
{
	char exp[4200], p[4400];
	struct hostfs_export_opts o;
	struct um_hfs_attr a;
	um_hfd_t root, f, h;
	char buf[16];
	snprintf(exp, sizeof(exp), "%s/ro", base);
	mkdir(exp, 0755);
	snprintf(p, sizeof(p), "%s/file", exp);
	{
		FILE *fp = fopen(p, "w");
		fputs("data", fp);
		fclose(fp);
	}
	memset(&o, 0, sizeof(o));
	o.read_only = 1;
	o.default_uid = 501;
	o.default_gid = 20;
	CHECKEQ(hostfs_export_add(2, exp, &o), 0);
	CHECKEQ(hostfs_root(2, &root), 0);
	f = lk(root, "file", &a);
	CHECK(f > 0);
	CHECKEQ(a.uid, 501);          /* no meta xattr: export default owner */
	CHECKEQ(a.gid, 20);
	CHECKEQ(hostfs_read(f, 0, buf, sizeof(buf)), 4);
	CHECKEQ(hostfs_write(f, 0, "x", 1), -D_EROFS);
	CHECKEQ(hostfs_setattr(f, &a, UM_HFS_SET_MODE), -D_EROFS);
	CHECKEQ(hostfs_create(root, "n", 0644, D_VREG, NULL, &h, &a), -D_EROFS);
	CHECKEQ(hostfs_remove(root, "file", 0), -D_EROFS);
	CHECKEQ(hostfs_setxattr(f, "a", "b", 1, 0), -D_EROFS);
	hostfs_close(f);
	hostfs_close(root);
	CHECKEQ(hostfs_export_remove(2), 0);
}

/* sealed=1: only subtrees under a user.xnu-um.rw mark are writable (docs/hostfs.md "Safety") */
static um_hfd_t
lkp(um_hfd_t root, const char *path)
{
	char tmp[256], *save = NULL, *c;
	um_hfd_t h = root, n;
	snprintf(tmp, sizeof(tmp), "%s", path);
	for (c = strtok_r(tmp, "/", &save); c; c = strtok_r(NULL, "/", &save)) {
		n = lk(h, c, NULL);
		if (h != root) {
			hostfs_close(h);
		}
		if (n <= 0) {
			return n;
		}
		h = n;
	}
	return h;
}

static void
test_sealed(void)
{
	char exp[4200], p[4400], buf[4096];
	struct hostfs_export_opts o;
	struct um_hfs_attr a;
	struct stat st;
	um_hfd_t root, sys, sf, data, b, f, h, cache, up, up2, dot, x;
	uint64_t cookie;
	snprintf(exp, sizeof(exp), "%s/sealed", base);
	{
		char cmd[16384];
		snprintf(cmd, sizeof(cmd), "cd '%s' 2>/dev/null || mkdir '%s' && cd '%s' && mkdir -p sys/lib sys/cache data/a/b && "
		    "printf sys > sys/f && printf top > top && printf mark > markedfile", exp, exp, exp);
		CHECKEQ(system(cmd), 0);
	}
	/* writable roots: a directory, a directory nested in a sealed one, and a single regular file */
	snprintf(p, sizeof(p), "%s/data", exp);
	CHECKEQ(setxattr(p, "user.xnu-um.rw", "1", 1, 0), 0);
	snprintf(p, sizeof(p), "%s/sys/cache", exp);
	CHECKEQ(setxattr(p, "user.xnu-um.rw", "1", 1, 0), 0);
	snprintf(p, sizeof(p), "%s/markedfile", exp);
	CHECKEQ(setxattr(p, "user.xnu-um.rw", "1", 1, 0), 0);
	snprintf(p, sizeof(p), "%s/sys/f", exp);
	CHECKEQ(chmod(p, 0444), 0);         /* get_iofd must not "restore" u+w on a sealed file */

	memset(&o, 0, sizeof(o));
	o.sealed = 1;
	CHECKEQ(hostfs_export_add(3, exp, &o), 0);
	CHECKEQ(hostfs_root(3, &root), 0);
	sys = lk(root, "sys", NULL);
	sf = lkp(root, "sys/f");
	data = lk(root, "data", NULL);
	b = lkp(root, "data/a/b");
	cache = lkp(root, "sys/cache");
	CHECK(sys > 0 && sf > 0 && data > 0 && b > 0 && cache > 0);

	/* EROFS outside the writable subtrees; reads still work */
	CHECKEQ(hostfs_read(sf, 0, buf, sizeof(buf)), 3);
	CHECKEQ(hostfs_write(sf, 0, "X", 1), -D_EROFS);
	CHECKEQ(hostfs_setattr(sf, &a, UM_HFS_SET_MODE), -D_EROFS);
	memset(&a, 0, sizeof(a));
	CHECKEQ(hostfs_setattr(sf, &a, UM_HFS_SET_SIZE), -D_EROFS);
	CHECKEQ(hostfs_setxattr(sf, "com.example.x", "v", 1, 0), -D_EROFS);
	CHECKEQ(hostfs_removexattr(sf, "com.example.x"), -D_EROFS);
	CHECKEQ(hostfs_setattr(root, &a, UM_HFS_SET_MODE), -D_EROFS);
	CHECKEQ(hostfs_create(sys, "n", 0644, D_VREG, NULL, &h, &a), -D_EROFS);
	CHECKEQ(hostfs_create(sys, "nd", D_S_IFDIR | 0755, D_VDIR, NULL, &h, &a), -D_EROFS);
	CHECKEQ(hostfs_create(sys, "nl", D_S_IFLNK | 0755, D_VLNK, "f", &h, &a), -D_EROFS);
	CHECKEQ(hostfs_create(root, "data2", D_S_IFDIR | 0755, D_VDIR, NULL, &h, &a), -D_EROFS);
	CHECKEQ(hostfs_remove(sys, "f", 0), -D_EROFS);
	CHECKEQ(hostfs_remove(root, "data", 1), -D_EROFS);          /* the mark's own entry is in a sealed dir */
	CHECKEQ(hostfs_remove(sys, "cache", 1), -D_EROFS);
	CHECKEQ(hostfs_rename(sys, "f", sys, "g", 0), -D_EROFS);
	CHECKEQ(hostfs_rename(root, "data", root, "data3", 0), -D_EROFS);
	CHECKEQ(hostfs_link(sf, sys, "f2"), -D_EROFS);
	CHECKEQ(hostfs_link(sf, b, "alias"), -D_EROFS);              /* no writable name for a sealed inode */
	snprintf(p, sizeof(p), "%s/sys/f", exp);
	CHECK(stat(p, &st) == 0 && (st.st_mode & 07777) == 0444 && st.st_size == 3 && st.st_nlink == 1);
	CHECK(getxattr(p, "user.xnu-um.x.com.example.x", buf, sizeof(buf)) < 0);
	snprintf(p, sizeof(p), "%s/sys/g", exp);
	CHECK(access(p, F_OK) != 0);
	snprintf(p, sizeof(p), "%s/data/a/b/alias", exp);
	CHECK(access(p, F_OK) != 0);

	/* success inside: create/write/read/setattr/xattrs/link/rename/remove below data/a/b (inherited) */
	f = mk(b, "new", D_S_IFREG | 0644, D_VREG, NULL);
	CHECK(f > 0);
	CHECKEQ(hostfs_write(f, 0, "hello", 5), 5);
	CHECKEQ(hostfs_read(f, 0, buf, sizeof(buf)), 5);
	hostfs_close(f);
	f = lk(b, "new", &a);                                          /* fresh handle: bit comes from lookup */
	CHECK(f > 0);
	CHECKEQ(hostfs_write(f, 5, "!", 1), 1);
	a.mode = D_S_IFREG | 0600;
	CHECKEQ(hostfs_setattr(f, &a, UM_HFS_SET_MODE), 0);
	CHECKEQ(hostfs_setxattr(f, "com.example.x", "v", 1, 0), 0);
	CHECKEQ(hostfs_removexattr(f, "com.example.x"), 0);
	CHECKEQ(hostfs_link(f, data, "hard"), 0);
	CHECKEQ(hostfs_rename(b, "new", b, "renamed", 0), 0);
	h = mk(b, "sub", D_S_IFDIR | 0755, D_VDIR, NULL);
	CHECK(h > 0);
	x = mk(h, "deeper", D_S_IFREG | 0644, D_VREG, NULL);          /* a created dir is writable too */
	CHECK(x > 0);
	hostfs_close(x);
	CHECKEQ(hostfs_remove(h, "deeper", 0), 0);
	hostfs_close(h);
	CHECKEQ(hostfs_remove(b, "sub", 1), 0);
	x = mk(b, "sl", D_S_IFLNK | 0755, D_VLNK, "renamed");
	CHECK(x > 0);
	hostfs_close(x);
	CHECKEQ(hostfs_remove(b, "sl", 0), 0);
	CHECKEQ(hostfs_remove(data, "hard", 0), 0);
	hostfs_close(f);
	snprintf(p, sizeof(p), "%s/data/a/b/renamed", exp);
	CHECK(stat(p, &st) == 0 && st.st_size == 6);

	/* rename across the boundary: either side sealed -> EROFS; writable -> writable (other mark) works */
	CHECKEQ(hostfs_rename(b, "renamed", sys, "renamed", 0), -D_EROFS);
	CHECKEQ(hostfs_rename(sys, "f", b, "f", 0), -D_EROFS);
	CHECKEQ(hostfs_rename(root, "top", data, "top", 0), -D_EROFS);
	CHECKEQ(hostfs_rename(b, "renamed", cache, "moved", 0), 0);
	CHECKEQ(hostfs_rename(cache, "moved", b, "renamed", 0), 0);
	snprintf(p, sizeof(p), "%s/sys/renamed", exp);
	CHECK(access(p, F_OK) != 0);
	snprintf(p, sizeof(p), "%s/data/a/b/renamed", exp);
	CHECK(access(p, F_OK) == 0);

	/* inheritance chain: data(mark) -> a -> b, "." keeps the bit, ".." is recomputed */
	up = lk(b, "..", NULL);                                         /* data/a: writable via data's mark */
	CHECK(up > 0);
	x = mk(up, "via-dotdot", D_S_IFREG | 0644, D_VREG, NULL);
	CHECK(x > 0);
	hostfs_close(x);
	CHECKEQ(hostfs_remove(up, "via-dotdot", 0), 0);
	up2 = lk(data, "..", NULL);                                     /* the export root: sealed */
	CHECK(up2 > 0);
	CHECKEQ(hostfs_create(up2, "n", 0644, D_VREG, NULL, &h, &a), -D_EROFS);
	hostfs_close(up2);
	up2 = lk(cache, "..", NULL);                                    /* sys: sealed, even though cache is not */
	CHECK(up2 > 0);
	CHECKEQ(hostfs_create(up2, "n", 0644, D_VREG, NULL, &h, &a), -D_EROFS);
	hostfs_close(up2);
	dot = lk(sys, ".", NULL);
	CHECK(dot > 0);
	CHECKEQ(hostfs_create(dot, "n", 0644, D_VREG, NULL, &h, &a), -D_EROFS);
	hostfs_close(dot);
	dot = lk(b, ".", NULL);
	CHECK(dot > 0);
	x = mk(dot, "via-dot", D_S_IFREG | 0644, D_VREG, NULL);
	CHECK(x > 0);
	hostfs_close(x);
	CHECKEQ(hostfs_remove(dot, "via-dot", 0), 0);
	hostfs_close(dot);
	hostfs_close(up);
	x = mk(cache, "c", D_S_IFREG | 0644, D_VREG, NULL);            /* mark nested in a sealed dir */
	CHECK(x > 0);
	hostfs_close(x);
	CHECKEQ(hostfs_remove(cache, "c", 0), 0);
	x = lkp(root, "sys/lib");                                      /* sibling of the mark: sealed */
	CHECK(x > 0);
	CHECKEQ(hostfs_create(x, "n", 0644, D_VREG, NULL, &h, &a), -D_EROFS);
	hostfs_close(x);
	x = lk(root, "markedfile", NULL);                              /* marked regular file */
	CHECK(x > 0);
	CHECKEQ(hostfs_write(x, 0, "M", 1), 1);
	CHECKEQ(hostfs_remove(root, "markedfile", 0), -D_EROFS);
	hostfs_close(x);

	/* the mark is a host-only attribute: invisible and not settable through Darwin xattr names */
	CHECKEQ(hostfs_listxattr(data, NULL, 0), 0);
	CHECKEQ(hostfs_getxattr(data, "xnu-um.rw", NULL, 0), -D_ENOATTR);
	CHECKEQ(hostfs_setxattr(sys, "xnu-um.rw", "1", 1, 0), -D_EROFS);
	cookie = 0;
	CHECK(hostfs_readdir(sys, &cookie, buf, sizeof(buf)) > 0);    /* readdir of a sealed dir works */
	hostfs_close(cache);
	hostfs_close(b);
	hostfs_close(data);
	hostfs_close(sf);
	hostfs_close(sys);
	hostfs_close(root);
	CHECKEQ(hostfs_open_handles(), 0);
	CHECKEQ(hostfs_export_remove(3), 0);

	/* ro=1 wins over the marks */
	memset(&o, 0, sizeof(o));
	o.sealed = 1;
	o.read_only = 1;
	CHECKEQ(hostfs_export_add(3, exp, &o), 0);
	CHECKEQ(hostfs_root(3, &root), 0);
	data = lk(root, "data", NULL);
	CHECK(data > 0);
	CHECKEQ(hostfs_create(data, "n", 0644, D_VREG, NULL, &h, &a), -D_EROFS);
	hostfs_close(data);
	hostfs_close(root);
	CHECKEQ(hostfs_export_remove(3), 0);
	snprintf(p, sizeof(p), "%s/sys/f", exp);
	CHECKEQ(chmod(p, 0644), 0);
}

/* fold cache byte cap: the running counters equal the per-table sums (hostfs_mem_stats walks the tables) */
static void
fc_same(void)
{
	uint64_t nt, nb, lt, lb;
	hostfs_fold_stats(&nt, &nb, NULL, NULL);
	hostfs_mem_stats(NULL, &lt, &lb);
	CHECKEQ(nt, lt);
	CHECKEQ(nb, lb);
}

/*
 * Byte cap on the case-insensitive fold cache (XNU_UM_HOSTFS_FOLD_MAX_KB): with 64 KiB, 40 directories of ~5 KiB
 * tables evict each other (LRU across sets) and the total stays under the cap; hits, misses and rebuilt tables still
 * resolve; creates and removes keep the counters exact; one directory larger than the cap is kept alone.
 */
static void
test_fold_cap(void)
{
	enum { FC_DIRS = 40, FC_FILES = 100, FC_BIG = 3000, FC_NEW = 400, FC_KB = 64 };
	char exp[4200], p[4400], nm[64], en[64];
	struct hostfs_export_opts o;
	struct um_hfs_attr a, b;
	uint64_t nt, nb, mx, ev, ev0, ev1, c0[5], c1[5];
	um_hfd_t root, d, g, x;
	int fd, bad = 0;
	const char *env = getenv("XNU_UM_HOSTFS_FOLD_MAX_KB");   /* set for the whole run: the earlier tests ran under it */
	char saved[32];
	uint64_t mx0 = env ? strtoull(env, NULL, 10) << 10 : 8u << 20;

	snprintf(saved, sizeof(saved), "%s", env ? env : "");
	fc_same();   /* after the earlier tests' builds, creates, renames and removes */
	hostfs_fold_stats(NULL, NULL, &mx, NULL);
	CHECKEQ(mx, mx0);
	snprintf(exp, sizeof(exp), "%s/fcap", base);
	mkdir(exp, 0755);
	for (int i = 0; i < FC_DIRS; i++) {
		snprintf(p, sizeof(p), "%s/D%02d", exp, i);
		mkdir(p, 0755);
		for (int j = 0; j < FC_FILES; j++) {
			snprintf(p, sizeof(p), "%s/D%02d/File%03d.Txt", exp, i, j);
			fd = open(p, O_CREAT | O_WRONLY | O_CLOEXEC, 0644);
			bad += fd < 0;
			if (fd >= 0)
				close(fd);
		}
	}
	snprintf(p, sizeof(p), "%s/Big", exp);
	mkdir(p, 0755);
	for (int j = 0; j < FC_BIG; j++) {
		snprintf(p, sizeof(p), "%s/Big/Big%04d.Dat", exp, j);
		fd = open(p, O_CREAT | O_WRONLY | O_CLOEXEC, 0644);
		bad += fd < 0;
		if (fd >= 0)
			close(fd);
	}
	CHECKEQ(bad, 0);

	setenv("XNU_UM_HOSTFS_FOLD_MAX_KB", "64", 1);
	memset(&o, 0, sizeof(o));
	o.case_insensitive = 1;
	CHECKEQ(hostfs_export_add(6, exp, &o), 0);
	hostfs_fold_stats(&nt, &nb, &mx, &ev0);
	CHECKEQ(mx, FC_KB << 10);
	CHECK(nb <= mx);
	fc_same();
	CHECKEQ(hostfs_root(6, &root), 0);

	/* two rounds over all directories: the second finds most tables evicted and rebuilds them */
	hostfs_fold_counts(&c0[0], &c0[1], &c0[2], &c0[3], &c0[4]);
	bad = 0;
	ev1 = ev0;
	for (int r = 0; r < 2; r++) {
		for (int i = 0; i < FC_DIRS; i++) {
			int j = (i * 7 + r) % FC_FILES;
			snprintf(nm, sizeof(nm), "d%02d", i);
			d = lk(root, nm, NULL);
			if (d <= 0) {
				bad++;
				continue;
			}
			snprintf(nm, sizeof(nm), "FILE%03d.TXT", j);
			snprintf(en, sizeof(en), "File%03d.Txt", j);
			g = lk(d, nm, &a);
			x = lk(d, en, &b);
			bad += g <= 0 || x <= 0 || a.ino != b.ino;
			bad += lk(d, "No-Such-Name.TXT", NULL) != -D_ENOENT;
			if (g > 0)
				hostfs_close(g);
			if (x > 0)
				hostfs_close(x);
			hostfs_close(d);
			hostfs_fold_stats(&nt, &nb, NULL, NULL);
			bad += nb > mx;
		}
		hostfs_fold_stats(NULL, NULL, NULL, &ev);
		printf("  fold cap: round %d, %" PRIu64 " evictions\n", r, ev - ev1);
		CHECK(ev > ev1);
		ev1 = ev;
	}
	CHECKEQ(bad, 0);
	hostfs_fold_counts(&c1[0], &c1[1], &c1[2], &c1[3], &c1[4]);
	printf("  fold counts: %" PRIu64 " finds, %" PRIu64 " found, %" PRIu64 " builds, %" PRIu64 " stale, %" PRIu64
	    " way evictions\n", c1[0] - c0[0], c1[1] - c0[1], c1[2] - c0[2], c1[3] - c0[3], c1[4] - c0[4]);
	CHECKEQ(c1[0] - c0[0], 2 * FC_DIRS * 3);   /* per directory: its name in root, a case variant, a miss */
	CHECKEQ(c1[1] - c0[1], 2 * FC_DIRS * 2);
	CHECK(c1[2] - c0[2] >= (uint64_t)FC_DIRS + 1);   /* each directory and the root at least once */
	CHECK(c1[2] - c0[2] <= c1[0] - c0[0]);   /* at most one build per find */
	CHECKEQ(c1[3] - c0[3], 0);
	fc_same();
	hostfs_fold_stats(&nt, &nb, NULL, NULL);
	printf("  fold cap: %" PRIu64 " tables, %" PRIu64 " bytes (cap %" PRIu64 ")\n", nt, nb, mx);
	CHECK(nt > 1 && nb <= mx);

	/* creates grow a cached table's arrays and index, removes shrink it: the counters follow */
	d = lk(root, "d00", NULL);
	CHECK(d > 0);
	CHECKEQ(lk(d, "NEW000.TXT", NULL), -D_ENOENT);   /* builds D00's table */
	bad = 0;
	for (int j = 0; j < FC_NEW; j++) {
		snprintf(nm, sizeof(nm), "New%03d.txt", j);
		g = mk(d, nm, 0644, D_VREG, NULL);
		bad += g <= 0;
		if (g > 0)
			hostfs_close(g);
	}
	CHECKEQ(bad, 0);
	fc_same();
	g = lk(d, "NEW399.TXT", NULL);
	CHECK(g > 0);
	if (g > 0)
		hostfs_close(g);
	for (int j = 0; j < FC_NEW; j += 2) {
		snprintf(nm, sizeof(nm), "New%03d.txt", j);
		bad += hostfs_remove(d, nm, 0) != 0;
	}
	CHECKEQ(bad, 0);
	fc_same();
	CHECKEQ(lk(d, "new000.TXT", NULL), -D_ENOENT);
	g = lk(d, "new001.TXT", NULL);
	CHECK(g > 0);
	if (g > 0)
		hostfs_close(g);
	hostfs_fold_stats(&nt, &nb, NULL, NULL);
	CHECK(nb <= mx);
	hostfs_close(d);

	/* one directory larger than the cap is kept, alone; the next directory's build then drops it */
	d = lk(root, "BIG", NULL);
	CHECK(d > 0);
	g = lk(d, "big2999.dat", &a);
	CHECK(g > 0);
	if (g > 0)
		hostfs_close(g);
	hostfs_fold_stats(&nt, &nb, NULL, &ev);
	printf("  fold cap: one big directory, %" PRIu64 " tables, %" PRIu64 " bytes\n", nt, nb);
	CHECKEQ(nt, 1);
	CHECK(nb > mx);
	g = lk(d, "BIG0000.DAT", NULL);   /* hit in the kept table, no rebuild */
	CHECK(g > 0);
	if (g > 0)
		hostfs_close(g);
	hostfs_fold_stats(NULL, NULL, NULL, &ev1);
	CHECKEQ(ev1, ev);
	fc_same();
	hostfs_close(d);
	d = lk(root, "d01", NULL);   /* the root table's build drops the big one */
	CHECK(d > 0);
	if (d > 0)
		hostfs_close(d);
	hostfs_fold_stats(&nt, &nb, NULL, NULL);
	CHECKEQ(nt, 1);
	CHECK(nb <= mx);
	fc_same();

	hostfs_close(root);
	CHECKEQ(hostfs_export_remove(6), 0);
	if (saved[0])
		setenv("XNU_UM_HOSTFS_FOLD_MAX_KB", saved, 1);
	else
		unsetenv("XNU_UM_HOSTFS_FOLD_MAX_KB");
	CHECKEQ(hostfs_export_add(6, exp, &o), 0);   /* back to the run's cap */
	CHECKEQ(hostfs_export_remove(6), 0);
	hostfs_fold_stats(NULL, NULL, &mx, NULL);
	CHECKEQ(mx, mx0);
}

#ifdef UM_HOSTOPS_HFS_ATTR2
/* hfs_setattr2 / hfs_write2 return what hfs_getattr says right after the change */
static void
test_attr2(void)
{
	char exp[4200];
	struct hostfs_export_opts o;
	struct um_hfs_attr a, g, b;
	um_hfd_t root, f, d;
	snprintf(exp, sizeof(exp), "%s/attr2", base);
	CHECKEQ(mkdir(exp, 0755), 0);
	memset(&o, 0, sizeof(o));
	CHECKEQ(hostfs_export_add(4, exp, &o), 0);
	CHECKEQ(hostfs_root(4, &root), 0);
	CHECKEQ(hostfs_create(root, "f", 0644, D_VREG, NULL, &f, &a), 0);
	CHECKEQ(hostfs_write2(f, 0, "hello world", 11, &a), 11);
	CHECKEQ(hostfs_getattr(f, &g), 0);
	CHECK(a.ino != 0 && a.ino == g.ino);
	CHECKEQ(a.size, 11);
	CHECK(a.mtime_ns == g.mtime_ns && a.ctime_ns == g.ctime_ns && a.mode == g.mode && a.nlink == g.nlink);
	memset(&b, 0, sizeof(b));
	b.size = 3;
	CHECKEQ(hostfs_setattr2(f, &b, UM_HFS_SET_SIZE, &a), 0);
	CHECKEQ(hostfs_getattr(f, &g), 0);
	CHECK(a.size == 3 && g.size == 3 && a.ctime_ns == g.ctime_ns && a.mtime_ns == g.mtime_ns);
	b.mode = 0600;
	b.mtime_ns = 1234567890000000000ll;
	CHECKEQ(hostfs_setattr2(f, &b, UM_HFS_SET_MODE | UM_HFS_SET_MTIME, &a), 0);
	CHECKEQ(hostfs_getattr(f, &g), 0);
	CHECK((a.mode & 07777) == 0600 && a.mode == g.mode && a.mtime_ns == 1234567890000000000ll && a.ctime_ns == g.ctime_ns);
	/* failures leave *out zero; out is required */
	memset(&a, 0xff, sizeof(a));
	b.flags = 0x00000020u;          /* UF_COMPRESSED: refused (HOSTFS_FLAGS_UNSUPPORTED) */
	CHECK(hostfs_setattr2(f, &b, UM_HFS_SET_FLAGS, &a) < 0);
	CHECK(a.ino == 0 && a.size == 0);
	CHECKEQ(hostfs_setattr2(f, &b, UM_HFS_SET_SIZE, NULL), -D_EINVAL);
	CHECKEQ(hostfs_write2(f, 0, "x", 1, NULL), -D_EINVAL);
	memset(&a, 0xff, sizeof(a));
	CHECKEQ(hostfs_write2(f, 3, "", 0, &a), 0);
	CHECK(a.ino == 0);
	CHECKEQ(hostfs_create(root, "d", 0755, D_VDIR, NULL, &d, &g), 0);
	memset(&a, 0xff, sizeof(a));
	CHECKEQ(hostfs_write2(d, 0, "x", 1, &a), -D_EISDIR);
	CHECK(a.ino == 0);
	hostfs_close(d);
	hostfs_close(f);
	hostfs_close(root);
	CHECKEQ(hostfs_export_remove(4), 0);
}
#endif

int
main(int argc, char **argv)
{
	const char *t = argc > 1 ? argv[1] : (getenv("TMPDIR") ? getenv("TMPDIR") : "/tmp");
	snprintf(base, sizeof(base), "%s/hostfs-test-XXXXXX", t);
	if (!mkdtemp(base)) {
		perror("mkdtemp");
		return 2;
	}
	printf("test_hostfs: scratch %s (uid %d)\n", base, (int)getuid());
	test_basic();
	test_case_insensitive();
	test_fold_churn();
	test_fold_race();
	test_fold_outside();
	test_fold_clash();
	test_readonly();
	test_sealed();
	test_fold_cap();
#ifdef UM_HOSTOPS_HFS_ATTR2
	test_attr2();
#else
	printf("  hfs_setattr2 / hfs_write2: not in this hostops.h, skipped\n");
#endif
	printf("  lookups via %s\n", hostfs_uses_openat2() ? "openat2(RESOLVE_BENEATH|NO_MAGICLINKS|NO_SYMLINKS|NO_XDEV)" : "openat(O_NOFOLLOW) fallback");
	sh("rm -rf %s", base);
	printf("test_hostfs: %d checks, %d failures\n", checks, fails);
	return fails ? 1 : 0;
}
