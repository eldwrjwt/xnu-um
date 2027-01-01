/*
 * tests/hostfs/guest/rofs.c: guest half of the UMHostFS "read-only workloads do not write the host" test.
 * Installed as /sbin/launchd of a scratch hostfs root by tests/hostfs/guest/run.sh, which checks the host side
 * (mtime, ctime, atime, content of every fixture) after the guest halts.
 *
 * Every step works on its own fixture under /t, then the guest calls sync() (the vfs_sync path that pushes
 * dirty UBC pages) and fsync() on each fixture:
 *   read    open + read() the whole file                                  -> host file must not change
 *   mmapp   mmap PROT_READ MAP_PRIVATE, touch every page, munmap          -> must not change
 *   mmaps   mmap PROT_READ MAP_SHARED, touch every page, munmap           -> must not change
 *   cow     mmap PROT_READ|PROT_WRITE MAP_PRIVATE, write every page       -> must not change (copy-on-write)
 *   sig     fcntl(F_ADDFILESIGS_RETURN) on an ad-hoc signed Mach-O        -> must not change
 *   exec    posix_spawn of that Mach-O's twin (exits at once)              -> must not change
 *   write   write() 4 bytes at offset 8192                                -> must change (control)
 *   mshared mmap PROT_READ|PROT_WRITE MAP_SHARED, store, munmap, no msync -> must change after sync (control)
 *   getpath fcntl(F_GETPATH) on a deep hostfs file (also via "..", "." and a symlink), on directories, on "/"
 *           and across the devfs mount (/dev, /dev/null, /dev/console, /dev/dtracehelper if present): the
 *           kernel's vn_getpath, which Sandbox uses to match path rules, must return the full path
 *   coh     MAP_SHARED mapping + read()/write() on the same file: the mapping sees write() data, read() sees
 *           unsynced stores, a write into a dirty page keeps the store, a write past EOF leaves a hole -> must change
 *           (UMHostFS read/write bypass UBC: hostfs_dio, umhostfs_vnops.c)
 *   cache   stat/getxattr right after each change made through the guest (create, write, truncate, chmod, utimes,
 *           link/unlink, rename, mkdir/rmdir, setxattr/removexattr) must show the change at once: UMHostFS caches
 *           attributes and xattr names per node and must drop them on every such change. Works in /t/cache,
 *           which the host verdict does not look at
 *   bulk    getattrlistbulk(2) on a 41-entry directory with a small buffer: every entry exactly once, names, types and
 *           file ids equal to stat(2), "." and ".." never listed (the native UMHostFS path when the host has
 *           hfs_readdirplus; the VFS emulation otherwise)
 *   bulkx   getattrlistbulk with Finder's attributes (FinderInfo, CMNEXT, GEN_COUNT, ...), the resource fork and the
 *           size attributes, entry by entry equal to getattrlist(2) on the path, for files with FinderInfo, a resource
 *           fork (sidecar), other or no xattrs, a directory with FinderInfo, a symlink and a fifo
 *   fileid  the root of a hostfs mount is file ID 2 with parent 1, as on APFS (CarbonCore's FileIDTree): stat
 *           st_ino of "/" and of the dslocal mount's root, readdir of "/" ("." 2, ".." 1), getattrlist ATTR_CMN_FILEID /
 *           ATTR_CMN_PARENTID of "/" and of a top-level directory (parent 2), and fsgetpath(fsid, 2) = "/"
 *   volattr what the volume lists as supported attributes (ATTR_VOL_ATTRIBUTES, all five groups) is what getattrlist(2)
 *           returns for /, a directory, a regular file and a symlink, in both directions
 *   dslocal /sbin/mount_hostfs -o update / (what launchd's mount -P 2 runs): it must exit 0, mount host export 1 at
 *           /System/Volumes/Data (apfs, from-name "hostfs1", unchanged) and, when the host has export 2, export 2 at
 *           /private/var/db/dslocal with f_fstypename "apfs" and f_mntfromname "/dev/hostfs2" (opendirectoryd takes
 *           strrchr(from, '/') + 1 as an IOKit BSD name); reads and a write go to export 2. Without export 2 (run.sh
 *           NODSL=1, which leaves /t/nodsl) dslocal stays a plain directory of /. Then both are unmounted
 * After that, three more syncs must leave the mtime of write.bin and mshared.bin unchanged: a page that was
 * written back is clean and must not be written again ("rewrite" step).
 * Prints "rofs: <step> ok|FAIL ..." lines and "rofs: DONE fail=N", then reboot(RB_HALT).
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#include "lib/sys.h"

#define SYS_sync 36
#define PG 4096

static int g_fail;

static void say(const char *step, int ok, const char *what, long v)
{
	if (!ok) {
		g_fail++;
	}
	um_printf("rofs: %s %s %s (%ld)\n", step, ok ? "ok" : "FAIL", what, v);
}

static long openr(const char *p, int fl)
{
	return sys3(SYS_open, p, fl, 0);
}

static long fsize(long fd)
{
	struct stat64 st;
	return sys2(SYS_fstat64, fd, &st) == 0 ? (long)st.st_size : -1;
}

static void step_read(void)
{
	static char buf[65536];
	long fd = openr("/t/read.bin", O_RDONLY), n = 0, r;
	say("read", fd >= 0, "open", fd);
	if (fd < 0) return;
	while ((r = sys3(SYS_read, fd, buf, sizeof(buf))) > 0) n += r;
	say("read", n == 65536, "read() returned the whole file", n);
	sys1(SYS_close, fd);
}

static void step_map(const char *step, const char *path, int prot, int flags, int dirty)
{
	long fd = openr(path, (prot & PROT_WRITE) && (flags & MAP_SHARED) ? O_RDWR : O_RDONLY), sz;
	volatile char *p;
	unsigned sum = 0;
	say(step, fd >= 0, "open", fd);
	if (fd < 0) return;
	sz = fsize(fd);
	p = um_mmap(0, (size_t)sz, prot, flags, (int)fd, 0);
	say(step, p != MAP_FAILED, "mmap", sz);
	if (p != MAP_FAILED) {
		for (long o = 0; o < sz; o += PG) {
			sum += (unsigned char)p[o];
			if (dirty) p[o + 1] = (char)(p[o + 1] ^ 0x5a);
		}
		say(step, sum == (unsigned)(sz / PG) * 'A', "page contents", sum);
		sys2(SYS_munmap, p, sz);
	}
	sys1(SYS_close, fd);
}

/* thin x86_64 Mach-O: find LC_CODE_SIGNATURE and register it (the path dyld and the kernel use for dylibs) */
static void step_sig(void)
{
	static unsigned char h[8192];
	struct { s64 file_start; u64 blob_start; u64 blob_size; u64 fsig_size; char cdhash[20]; s32 hash_type; } fs;
	long fd = openr("/t/sig.bin", O_RDONLY), r;
	u32 ncmds, off = 32, dataoff = 0, datasize = 0;
	say("sig", fd >= 0, "open", fd);
	if (fd < 0) return;
	r = sys3(SYS_read, fd, h, sizeof(h));
	ncmds = *(u32 *)(h + 16);
	for (u32 i = 0; i < ncmds && off + 8 <= (u32)r; i++) {
		u32 cmd = *(u32 *)(h + off), cs = *(u32 *)(h + off + 4);
		if (cmd == 0x1d) {
			dataoff = *(u32 *)(h + off + 8);
			datasize = *(u32 *)(h + off + 12);
		}
		off += cs;
	}
	say("sig", datasize != 0, "LC_CODE_SIGNATURE found", datasize);
	memset(&fs, 0, sizeof(fs));
	fs.blob_start = dataoff;
	fs.blob_size = datasize;
	fs.fsig_size = sizeof(fs);
	r = sys3(SYS_fcntl, fd, F_ADDFILESIGS_RETURN, &fs);
	say("sig", r == 0, "fcntl(F_ADDFILESIGS_RETURN)", r);
	sys1(SYS_close, fd);
}

static void step_exec(void)
{
	char *argv[] = { "/t/exec.bin", "child", 0 }, *envp[] = { 0 };
	s32 pid = 0;
	long r = sys5(SYS_posix_spawn, &pid, "/t/exec.bin", 0, argv, envp);
	int st = 0;
	say("exec", r == 0, "posix_spawn", r);
	if (r == 0) {
		sys4(SYS_wait4, pid, &st, 0, 0);
		say("exec", WIFEXITED(st) && WEXITSTATUS(st) == 7, "child exit status 7", st);
	}
}

static void step_write(void)
{
	long fd = openr("/t/write.bin", O_RDWR), r;
	say("write", fd >= 0, "open", fd);
	if (fd < 0) return;
	sys3(SYS_lseek, fd, 8192, 0);
	r = sys3(SYS_write, fd, "WXYZ", 4);
	say("write", r == 4, "write()", r);
	sys1(SYS_close, fd);
}

static long pio(long fd, int wr, long off, void *b, long n)
{
	sys3(SYS_lseek, fd, off, 0);
	return sys3(wr ? SYS_write : SYS_read, fd, b, n);
}

/* coherence of the UBC-bypassing read()/write() with a live MAP_SHARED mapping of the same file */
static void step_coh(void)
{
	long fd = openr("/t/coh.bin", O_RDWR), sz, r;
	volatile char *p;
	char b[4];
	say("coh", fd >= 0, "open", fd);
	if (fd < 0) return;
	sz = fsize(fd);
	p = um_mmap(0, (size_t)sz, PROT_READ | PROT_WRITE, MAP_SHARED, (int)fd, 0);
	say("coh", p != MAP_FAILED, "mmap MAP_SHARED", sz);
	if (p == MAP_FAILED) {
		sys1(SYS_close, fd);
		return;
	}
	say("coh", p[0] == 'A' && p[PG] == 'A', "mapping faulted in", p[0]);
	r = pio(fd, 1, 0, "BBBB", 4);
	say("coh", r == 4 && p[0] == 'B' && p[3] == 'B' && p[4] == 'A', "mapping sees write() at 0", p[0]);
	p[PG] = 'C';                                   /* dirty page, no msync */
	memset(b, 0, sizeof(b));
	r = pio(fd, 0, PG, b, 2);
	say("coh", r == 2 && b[0] == 'C' && b[1] == 'A', "read() sees the unsynced store", b[0]);
	r = pio(fd, 1, PG + 1, "D", 1);                /* write into the dirty page */
	say("coh", r == 1 && p[PG] == 'C' && p[PG + 1] == 'D', "store kept, write() visible in the mapping", p[PG + 1]);
	r = pio(fd, 1, 70000, "E", 1);                 /* past EOF: hole 65536..69999 */
	say("coh", r == 1 && fsize(fd) == 70001, "write() past EOF extends the file", fsize(fd));
	memset(b, 1, sizeof(b));
	r = pio(fd, 0, 69998, b, 4);
	say("coh", r == 3 && b[0] == 0 && b[1] == 0 && b[2] == 'E', "read() of hole + tail, short at EOF", r);
	sys2(SYS_munmap, p, sz);
	sys1(SYS_close, fd);
}

/* attribute and xattr-name caches must follow every change made through the guest */
#define SYS_link 9
#define SYS_chmod 15
#define SYS_rename 128
#define SYS_utimes 138
#define SYS_truncate 200
#define SYS_getxattr 234
#define SYS_setxattr 236
#define SYS_removexattr 238
#define ENOENT 2
#define ENOATTR 93
static long st_of(const char *p, struct stat64 *st)
{
	return sys2(SYS_stat64, p, st);
}
static int ts_eq(const struct timespec *a, const struct timespec *b)
{
	return a->tv_sec == b->tv_sec && a->tv_nsec == b->tv_nsec;
}
static void step_cache(void)
{
	static const char *f = "/t/cache/f", *g = "/t/cache/g", *xn = "org.xnu-um.test";
	struct stat64 st, st0, d0, d1;
	struct timeval tv[2];
	char xb[16];
	long fd, r;

	say("cache", sys2(SYS_mkdir, "/t/cache", 0755) == 0, "mkdir /t/cache", 0);
	say("cache", st_of("/t/cache", &d0) == 0, "stat dir", d0.st_nlink);
	um_sleep_ms(20);                               /* host timestamps are coarse (jiffies) */
	fd = sys3(SYS_open, f, O_RDWR | O_CREAT, 0644);
	say("cache", fd >= 0, "create", fd);
	if (fd < 0) return;
	say("cache", st_of(f, &st0) == 0 && st0.st_size == 0 && (st0.st_mode & 07777) == 0644, "new file: size 0 mode 0644", st0.st_size);
	say("cache", st_of("/t/cache", &d1) == 0 && !ts_eq(&d1.st_mtimespec, &d0.st_mtimespec), "create changed the dir mtime", d1.st_mtimespec.tv_nsec);
	um_sleep_ms(20);
	r = sys3(SYS_write, fd, "0123456789", 10);
	say("cache", r == 10 && st_of(f, &st) == 0 && st.st_size == 10, "stat after write: size 10", st.st_size);
	say("cache", !ts_eq(&st.st_mtimespec, &st0.st_mtimespec), "stat after write: new mtime", st.st_mtimespec.tv_nsec);
	say("cache", sys2(SYS_ftruncate, fd, 4) == 0 && st_of(f, &st) == 0 && st.st_size == 4, "stat after ftruncate: size 4", st.st_size);
	say("cache", sys2(SYS_truncate, f, 7) == 0 && st_of(f, &st) == 0 && st.st_size == 7, "stat after truncate: size 7", st.st_size);
	say("cache", sys2(SYS_chmod, f, 0600) == 0 && st_of(f, &st) == 0 && (st.st_mode & 07777) == 0600, "stat after chmod: 0600", st.st_mode & 07777);
	tv[0].tv_sec = tv[1].tv_sec = 1234567890; tv[0].tv_usec = tv[1].tv_usec = 0;
	say("cache", sys2(SYS_utimes, f, tv) == 0 && st_of(f, &st) == 0 && st.st_mtimespec.tv_sec == 1234567890, "stat after utimes", st.st_mtimespec.tv_sec);
	r = sys6(SYS_getxattr, f, xn, xb, sizeof(xb), 0, 0);
	say("cache", r == -ENOATTR, "getxattr before setxattr: ENOATTR", r);
	r = sys6(SYS_setxattr, f, xn, "v1", 2, 0, 0);
	say("cache", r == 0, "setxattr", r);
	memset(xb, 0, sizeof(xb));
	r = sys6(SYS_getxattr, f, xn, xb, sizeof(xb), 0, 0);
	say("cache", r == 2 && xb[0] == 'v' && xb[1] == '1', "getxattr after setxattr", r);
	r = sys3(SYS_removexattr, f, xn, 0);
	say("cache", r == 0 && sys6(SYS_getxattr, f, xn, xb, sizeof(xb), 0, 0) == -ENOATTR, "getxattr after removexattr: ENOATTR", r);
	say("cache", sys2(SYS_link, f, g) == 0 && st_of(f, &st) == 0 && st.st_nlink == 2, "stat after link: nlink 2", st.st_nlink);
	say("cache", sys1(SYS_unlink, g) == 0 && st_of(f, &st) == 0 && st.st_nlink == 1, "stat after unlink: nlink 1", st.st_nlink);
	say("cache", sys2(SYS_rename, f, g) == 0 && st_of(g, &st) == 0 && st.st_size == 7 && st_of(f, &st0) == -ENOENT,
	    "rename: new name stats, old name ENOENT", st.st_size);
	say("cache", st_of("/t/cache", &d0) == 0 && sys2(SYS_mkdir, "/t/cache/sub", 0755) == 0 && st_of("/t/cache", &d1) == 0 &&
	    d1.st_nlink == d0.st_nlink + 1, "stat dir after mkdir: nlink + 1", d1.st_nlink);
	say("cache", sys1(SYS_rmdir, "/t/cache/sub") == 0 && st_of("/t/cache", &d1) == 0 && d1.st_nlink == d0.st_nlink,
	    "stat dir after rmdir: nlink back", d1.st_nlink);
	sys1(SYS_close, fd);
	say("cache", sys1(SYS_unlink, g) == 0 && st_of(g, &st) == -ENOENT, "unlink: ENOENT", 0);
}

/*
 * A listxattr result larger than KHEAP_MAX_SIZE (16 KiB): UMHostFS sizes that buffer by the host's reply, and must
 * not allocate it with Z_NOFAIL (panic "kalloc(Z_NOFAIL) with a large size"). 300 names of 64 bytes = 19.5 KiB of
 * names; the size query and the full read must both work. Runs unless ROFS_XLIST=0 (run.sh then leaves no
 * /t/xlist.on).
 */
#define SYS_listxattr 240
static void step_xlist(void)
{
	static const char *f = "/t/xlist";
	static char list[32768];
	struct stat64 st;
	char nm[65];
	long fd, r, sz, n = 0, ok = 1;

	if (sys2(SYS_stat64, "/t/xlist.on", &st) != 0) {
		um_printf("rofs: xlist skipped (ROFS_XLIST=0)\n");
		return;
	}
	fd = sys3(SYS_open, f, O_RDWR | O_CREAT, 0644);
	say("xlist", fd >= 0, "create", fd);
	if (fd < 0) return;
	sys1(SYS_close, fd);
	memset(nm, 'x', 64);
	nm[64] = 0;
	memcpy(nm, "org.xnu-um.xlist.", 17);
	for (int i = 0; i < 300; i++) {
		nm[17] = (char)('0' + i / 100);
		nm[18] = (char)('0' + i / 10 % 10);
		nm[19] = (char)('0' + i % 10);
		if (sys6(SYS_setxattr, f, nm, "v", 1, 0, 0) != 0) {
			ok = 0;
		}
	}
	say("xlist", ok, "setxattr x300 (64-byte names)", 300);
	sz = sys6(SYS_listxattr, f, 0, 0, 0, 0, 0);
	say("xlist", sz >= 300 * 65, "listxattr size query > 16 KiB", sz);
	r = sys6(SYS_listxattr, f, list, sizeof(list), 0, 0, 0);
	for (long i = 0; r > 0 && i < r; i++) {
		n += list[i] == 0;
	}
	say("xlist", r == sz && n >= 300, "listxattr into a 32 KiB buffer: every name", n);
	say("xlist", sys1(SYS_unlink, f) == 0, "unlink", 0);
}

#define ATTR_CMN_FILEID 0x02000000
/* "/t/bulk/eNN" */
static void bulkname(char *b, int i)
{
	memcpy(b, "/t/bulk/e", 9);
	b[9] = (char)('0' + i / 10);
	b[10] = (char)('0' + i % 10);
	b[11] = 0;
}
static void step_bulk(void)
{
	static char abuf[300];
	static int seen[41];
	struct attrlist al;
	struct stat64 st;
	char path[64];
	long dfd, n, total = 0, bad = 0, calls = 0;
	say("bulk", sys2(SYS_mkdir, "/t/bulk", 0755) == 0, "mkdir /t/bulk", 0);
	for (int i = 0; i < 40; i++) {
		long f;
		bulkname(path, i);
		f = sys3(SYS_open, path, O_RDWR | O_CREAT, 0644);
		if (f >= 0) {
			sys3(SYS_write, f, "0123456789", (long)(i % 10));
			sys1(SYS_close, f);
		}
	}
	sys2(SYS_mkdir, "/t/bulk/e40", 0755);
	dfd = sys3(SYS_open, "/t/bulk", O_RDONLY, 0);
	say("bulk", dfd >= 0, "open dir", dfd);
	if (dfd < 0) return;
	memset(&al, 0, sizeof(al));
	al.bitmapcount = ATTR_BIT_MAP_COUNT;
	al.commonattr = ATTR_CMN_RETURNED_ATTRS | ATTR_CMN_NAME | ATTR_CMN_OBJTYPE | ATTR_CMN_FILEID;
	while ((n = sys5(SYS_getattrlistbulk, dfd, &al, abuf, sizeof(abuf), 0)) > 0) {
		char *p = abuf;
		calls++;
		for (long i = 0; i < n; i++) {
			u32 len, type;
			struct attrreference nr;
			u64 fid;
			const char *nm;
			memcpy(&len, p, 4);
			memcpy(&nr, p + 4 + 20, sizeof(nr));
			memcpy(&type, p + 4 + 20 + 8, 4);
			memcpy(&fid, p + 4 + 20 + 12, 8);
			nm = p + 4 + 20 + nr.attr_dataoffset;
			if (nm[0] == 'e' && nm[1] >= '0' && nm[1] <= '4' && nm[2] >= '0' && nm[2] <= '9' && nm[3] == 0 &&
			    (nm[1] - '0') * 10 + (nm[2] - '0') <= 40) {
				int idx = (nm[1] - '0') * 10 + (nm[2] - '0');
				seen[idx]++;
				bulkname(path, idx);
				if (sys2(SYS_lstat64, path, &st) != 0 || st.st_ino != fid ||
				    (u32)((st.st_mode & S_IFMT) == S_IFDIR ? VDIR : VREG) != type || (idx == 40) != (type == VDIR)) {
					bad++;
				}
			} else {
				bad++;              /* ".", ".." or a name that does not exist */
			}
			total++;
			p += len;
		}
	}
	say("bulk", n == 0, "getattrlistbulk ends with 0", n);
	say("bulk", total == 41 && bad == 0, "41 entries, names/types/file ids as stat", bad);
	{
		int once = 1;
		for (int i = 0; i < 41; i++) once &= seen[i] == 1;
		say("bulk", once, "every entry exactly once", calls);
	}
	say("bulk", calls > 3, "small buffer: several calls", calls);
	sys1(SYS_close, dfd);
	for (int i = 0; i < 40; i++) {
		bulkname(path, i);
		sys1(SYS_unlink, path);
	}
	sys1(SYS_rmdir, "/t/bulk/e40");
	say("bulk", sys1(SYS_rmdir, "/t/bulk") == 0, "rmdir /t/bulk", 0);
}

/*
 * getattrlistbulk with what Finder and init_featureflags ask for (FinderInfo, GEN_COUNT/DOCUMENT_ID/ADDEDTIME,
 * CMNEXT link id/real dev/clone id/ext flags) plus the resource fork and size attributes must return, entry by entry,
 * the same bytes as getattrlist(2) on the entry's path (the VFS's per-vnode path, which the emulation also uses).
 * Fixtures in /t/bulkx: FinderInfo on a file and a directory, a 2 KiB resource fork (the host's sidecar store), an
 * empty resource fork, another xattr only, none, a symlink, a fifo.
 */
#define SYS_getattrlist_ 220
#define SYS_symlink_ 57
#define SYS_mkfifo_ 132
#define FSOPT_NOFOLLOW_ 0x1
#define FSOPT_ATTR_CMN_EXTENDED_ 0x20
#define FSOPT_PACK_INVAL_ATTRS_ 0x8
static long bulkx_cmp(const char *tag, u32 cmn, u32 fil, u32 dir, u32 fork, long opts, int *ents)
{
	static char bb[3000], gb[1024], path[128];
	struct attrlist al;
	long dfd, n, bad = 0, first = -1;
	int ret = (cmn & ATTR_CMN_RETURNED_ATTRS) != 0;
	memset(&al, 0, sizeof(al));
	al.bitmapcount = ATTR_BIT_MAP_COUNT;
	al.commonattr = cmn; al.fileattr = fil; al.dirattr = dir; al.forkattr = fork;
	*ents = 0;
	dfd = sys3(SYS_open, "/t/bulkx", O_RDONLY, 0);
	if (dfd < 0) return -1;
	while ((n = sys5(SYS_getattrlistbulk, dfd, &al, bb, sizeof(bb), FSOPT_ATTR_CMN_EXTENDED_ | opts)) > 0) {
		char *p = bb;
		for (long i = 0; i < n; i++) {
			u32 len, glen;
			struct attrreference nr;
			char *nrp = p + 4 + (ret ? 20 : 0);
			size_t l;
			memcpy(&len, p, 4);
			memcpy(&nr, nrp, sizeof(nr));
			memcpy(path, "/t/bulkx/", 9);
			l = strlen(nrp + nr.attr_dataoffset);
			memcpy(path + 9, nrp + nr.attr_dataoffset, l + 1);
			memset(gb, 0, sizeof(gb));
			if (sys5(SYS_getattrlist_, path, &al, gb, sizeof(gb), FSOPT_NOFOLLOW_ | FSOPT_ATTR_CMN_EXTENDED_ | opts) != 0) {
				bad++;
			} else {
				memcpy(&glen, gb, 4);
				if (len < glen || len - glen >= 8 || glen < 4 || memcmp(p + 4, gb + 4, glen - 4) != 0) {
					if (first < 0) {
						first = 0;
						while (first + 4 < (long)glen && p[4 + first] == gb[4 + first]) first++;
						um_printf("rofs: bulkx %s first difference: %s at byte %d (bulk len %u, getattrlist len %u)\n",
						    tag, path, (int)first + 4, len, glen);
						for (int k = 0; k < 2; k++) {
							const unsigned char *q = (const unsigned char *)(k ? gb : p);
							um_printf("rofs: bulkx %s %s ret %x %x %x %x %x @%d: %x %x %x %x %x %x %x %x\n", tag,
							    k ? "getattrlist" : "bulk", *(const u32 *)(q + 4), *(const u32 *)(q + 8),
							    *(const u32 *)(q + 12), *(const u32 *)(q + 16), *(const u32 *)(q + 20), (int)first + 4,
							    q[first + 4], q[first + 5], q[first + 6], q[first + 7], q[first + 8], q[first + 9],
							    q[first + 10], q[first + 11]);
						}
					}
					bad++;
				}
			}
			(*ents)++;
			p += len;
		}
	}
	sys1(SYS_close, dfd);
	return n < 0 ? n : bad;
}
static void step_bulkx(void)
{
	static const char fi[32] = "FinderInfo-of-32-bytes-0123456";
	static char big[2048];
	long f, r;
	int ents;
	memset(big, 'r', sizeof(big));
	say("bulkx", sys2(SYS_mkdir, "/t/bulkx", 0755) == 0, "mkdir /t/bulkx", 0);
	f = sys3(SYS_open, "/t/bulkx/fi", O_RDWR | O_CREAT, 0644);
	sys3(SYS_write, f, "0123456789", 10);
	sys1(SYS_close, f);
	r = sys6(SYS_setxattr, "/t/bulkx/fi", "com.apple.FinderInfo", fi, 32, 0, 0);
	say("bulkx", r == 0, "setxattr FinderInfo (file)", r);
	f = sys3(SYS_open, "/t/bulkx/rsrc", O_RDWR | O_CREAT, 0644);
	sys3(SYS_write, f, "abc", 3);
	sys1(SYS_close, f);
	r = sys6(SYS_setxattr, "/t/bulkx/rsrc", "com.apple.ResourceFork", big, sizeof(big), 0, 0);
	say("bulkx", r == 0, "setxattr 2 KiB ResourceFork", r);
	f = sys3(SYS_open, "/t/bulkx/rsrc0", O_RDWR | O_CREAT, 0644);
	sys1(SYS_close, f);
	r = sys6(SYS_setxattr, "/t/bulkx/rsrc0", "com.apple.ResourceFork", "", 0, 0, 0);
	say("bulkx", r == 0, "setxattr empty ResourceFork", r);
	f = sys3(SYS_open, "/t/bulkx/other", O_RDWR | O_CREAT, 0644);
	sys1(SYS_close, f);
	r = sys6(SYS_setxattr, "/t/bulkx/other", "org.xnu-um.test", "v", 1, 0, 0);
	say("bulkx", r == 0, "setxattr other", r);
	f = sys3(SYS_open, "/t/bulkx/none", O_RDWR | O_CREAT, 0600);
	sys1(SYS_close, f);
	sys2(SYS_mkdir, "/t/bulkx/dir", 0755);
	r = sys6(SYS_setxattr, "/t/bulkx/dir", "com.apple.FinderInfo", fi, 32, 0, 0);
	say("bulkx", r == 0, "setxattr FinderInfo (dir)", r);
	sys2(SYS_symlink_, "fi", "/t/bulkx/lnk");
	sys2(SYS_mkfifo_, "/t/bulkx/fifo", 0644);
	/* Finder's mask without ATTR_CMN_ERROR (getattrlist does not take it) */
	r = bulkx_cmp("finder", 0xd61fde0du, 0x1, 0x5, 0x350, 0, &ents);
	say("bulkx", r == 0 && ents == 8, "Finder attributes: bulk == getattrlist for 8 entries", r);
	/* + every size and resource fork attribute, + PRIVATESIZE/REALFSID/RECURSIVE_GENCOUNT */
	r = bulkx_cmp("sizes", 0xd61fde0du, 0x3607, 0x5, 0x7d8, 0, &ents);
	say("bulkx", r == 0 && ents == 8, "+ sizes, resource fork: bulk == getattrlist", r);
	/* FSOPT_PACK_INVAL_ATTRS: absent attributes are packed as zeros */
	r = bulkx_cmp("inval", 0xd61fde0du, 0x3607, 0x5, 0x350, FSOPT_PACK_INVAL_ATTRS_, &ents);
	say("bulkx", r == 0 && ents == 8, "FSOPT_PACK_INVAL_ATTRS: bulk == getattrlist", r);
	/* init_featureflags (no FinderInfo) */
	r = bulkx_cmp("iff", 0xd01f9e0du, 0x1, 0x5, 0x240, 0, &ents);
	say("bulkx", r == 0 && ents == 8, "init_featureflags attributes: bulk == getattrlist", r);
	/* the basic mask with the sizes: TOTALSIZE / ALLOCSIZE include the resource fork */
	r = bulkx_cmp("basic", 0x82008c0bu, 0x207, 0, 0, 0, &ents);
	say("bulkx", r == 0 && ents == 8, "basic + TOTALSIZE/ALLOCSIZE: bulk == getattrlist", r);
	/* the kext's listing cache must not serve what changed since: a chmod, a write, an xattr, a new entry */
	r = bulkx_cmp("warm", 0xd61fde0du, 0x3607, 0x5, 0x350, 0, &ents);
	say("bulkx", r == 0 && ents == 8, "again (from the listing cache): bulk == getattrlist", r);
	sys2(SYS_chmod, "/t/bulkx/none", 0640);
	f = sys3(SYS_open, "/t/bulkx/fi", O_RDWR, 0);
	sys3(SYS_write, f, "0123456789abcdef", 16);
	sys1(SYS_close, f);
	sys6(SYS_setxattr, "/t/bulkx/other", "com.apple.FinderInfo", fi, 32, 0, 0);
	r = bulkx_cmp("mut", 0xd61fde0du, 0x3607, 0x5, 0x350, 0, &ents);
	say("bulkx", r == 0 && ents == 8, "after chmod, write, setxattr: bulk == getattrlist", r);
	f = sys3(SYS_open, "/t/bulkx/new", O_RDWR | O_CREAT, 0644);
	sys1(SYS_close, f);
	r = bulkx_cmp("new", 0xd61fde0du, 0x3607, 0x5, 0x350, 0, &ents);
	say("bulkx", r == 0 && ents == 9, "after a create: 9 entries, bulk == getattrlist", ents);
}

/* vn_getpath through hostfs and across the devfs mount on /dev (what Sandbox needs to match path rules) */
#define F_GETPATH 50
#define SYS_fsgetpath 427
#define SYS_fstatfs64 346
#define SYS_openat 463
static void getpath(const char *open_path, const char *want, int dir)
{
	static char buf[1024];
	long fd = sys3(SYS_open, open_path, dir ? (O_RDONLY | O_DIRECTORY) : O_RDONLY, 0), r;
	if (fd < 0) {
		um_printf("rofs: getpath FAIL open %s (%ld)\n", open_path, fd);
		g_fail++;
		return;
	}
	memset(buf, 0, sizeof(buf));
	r = sys3(SYS_fcntl, fd, F_GETPATH, buf);
	um_printf("rofs: getpath %s F_GETPATH(%s) = %ld \"%s\" (want \"%s\")\n", (r == 0 && !strcmp(buf, want)) ? "ok" : "FAIL",
	          open_path, r, buf, want);
	if (r != 0 || strcmp(buf, want)) g_fail++;
	sys1(SYS_close, fd);
}

static void step_getpath(void)
{
	static char buf[1024];
	struct stat64 st;
	unsigned char sfs[2168];
	long fd, r;
	getpath("/t/deep/a/b/c/d/e/f.txt", "/t/deep/a/b/c/d/e/f.txt", 0);
	getpath("/t/deep/a/b/../b/c/./d/e/f.txt", "/t/deep/a/b/c/d/e/f.txt", 0);
	getpath("/link/a/b/c/d/e/f.txt", "/t/deep/a/b/c/d/e/f.txt", 0);
	getpath("/t/deep/a/b/c", "/t/deep/a/b/c", 1);
	getpath("/", "/", 1);
	getpath("/dev", "/dev", 1);
	getpath("/dev/null", "/dev/null", 0);
	getpath("/dev/console", "/dev/console", 0);
	fd = sys3(SYS_open, "/dev/dtracehelper", O_RDONLY, 0);
	um_printf("rofs: getpath info open(/dev/dtracehelper) = %ld\n", fd);
	if (fd >= 0) {
		sys1(SYS_close, fd);
		getpath("/dev/dtracehelper", "/dev/dtracehelper", 0);
	}
	/* a directory vnode looked up through ".." of an open directory */
	fd = sys3(SYS_open, "/t/deep/a/b/c/d", O_RDONLY | O_DIRECTORY, 0);
	if (fd >= 0) {
		long up = sys4(SYS_openat, fd, "..", O_RDONLY | O_DIRECTORY, 0);
		memset(buf, 0, sizeof(buf));
		r = up >= 0 ? sys3(SYS_fcntl, up, F_GETPATH, buf) : up;
		um_printf("rofs: getpath %s F_GETPATH(openat(d, \"..\")) = %ld \"%s\"\n", (r == 0 && !strcmp(buf, "/t/deep/a/b/c")) ? "ok" : "FAIL", r, buf);
		if (r != 0 || strcmp(buf, "/t/deep/a/b/c")) g_fail++;
		if (up >= 0) sys1(SYS_close, up);
		sys1(SYS_close, fd);
	}
	/* fsgetpath(fsid, inode): resolves through VFS_VGET; reported, not required (hostfs can only vget vnodes it holds) */
	fd = sys3(SYS_open, "/t/deep/a/b/c/d/e/f.txt", O_RDONLY, 0);
	if (fd >= 0 && sys2(SYS_fstat64, fd, &st) == 0 && sys2(SYS_fstatfs64, fd, sfs) == 0) {
		memset(buf, 0, sizeof(buf));
		r = sys4(SYS_fsgetpath, buf, sizeof(buf), sfs + 48, st.st_ino);
		um_printf("rofs: getpath info fsgetpath(ino %ld) = %ld \"%s\" (file held open)\n", (long)st.st_ino, r, buf);
	}
	if (fd >= 0) sys1(SYS_close, fd);
}

/* root file ID 2, parent 1 */
#define SYS_getattrlist 220
#define ATTR_CMN_PARENTID 0x04000000u
struct attrlist_ {
	unsigned short bitmapcount, reserved;
	unsigned int commonattr, volattr, dirattr, fileattr, forkattr;
};
static int fileids(const char *p, unsigned long long *fid, unsigned long long *pid)
{
	struct attrlist_ al = { ATTR_BIT_MAP_COUNT, 0, ATTR_CMN_FILEID | ATTR_CMN_PARENTID, 0, 0, 0, 0 };
	struct { unsigned int len; unsigned long long fid, pid; } __attribute__((packed)) b;
	long r = sys5(SYS_getattrlist, p, &al, &b, sizeof(b), 0);
	*fid = b.fid;
	*pid = b.pid;
	return r == 0 ? 0 : -1;
}
static void step_fileid(void)
{
	struct stat64 st;
	unsigned char sfs[2168];
	static char buf[8192], path[1024];
	unsigned long long fid = 0, pid = 0;
	long r = sys2(SYS_stat64, "/", &st), fd;
	long dot = -1, dotdot = -1;
	say("fileid", r == 0 && st.st_ino == 2, "stat(/).st_ino == 2", (long)st.st_ino);
	r = sys2(SYS_stat64, "/t", &st);
	say("fileid", r == 0 && st.st_ino != 2 && st.st_ino != 1, "stat(/t).st_ino is not 1 or 2", (long)st.st_ino);
	say("fileid", fileids("/", &fid, &pid) == 0 && fid == 2 && pid == 1, "getattrlist(/): fileid 2, parentid 1", (long)pid);
	say("fileid", fileids("/t", &fid, &pid) == 0 && pid == 2, "getattrlist(/t): parentid 2", (long)pid);
	fd = sys3(SYS_open, "/", O_RDONLY | O_DIRECTORY, 0);
	if (fd >= 0) {
		long base = 0;
		r = sys4(SYS_getdirentries64, fd, buf, sizeof(buf), &base);
		for (long off = 0; r > 0 && off < r;) {
			/* struct direntry: d_ino u64, d_seekoff u64, d_reclen u16, d_namlen u16, d_type u8, d_name[] */
			unsigned long long ino = *(unsigned long long *)(void *)(buf + off);
			unsigned short rl = *(unsigned short *)(void *)(buf + off + 16);
			const char *nm = buf + off + 21;
			if (!strcmp(nm, ".")) dot = (long)ino;
			if (!strcmp(nm, "..")) dotdot = (long)ino;
			if (rl == 0) break;
			off += rl;
		}
		sys1(SYS_close, fd);
	}
	say("fileid", dot == 2, "readdir(/): \".\" is 2", dot);
	say("fileid", dotdot == 1 || dotdot == -1, "readdir(/): \"..\" is 1 (if listed)", dotdot);
	fd = sys3(SYS_open, "/", O_RDONLY, 0);
	if (fd >= 0 && sys2(SYS_fstatfs64, fd, sfs) == 0) {
		memset(path, 0, sizeof(path));
		r = sys4(SYS_fsgetpath, path, sizeof(path), sfs + 48, 2ull);
		say("fileid", r >= 0 && !strcmp(path, "/"), "fsgetpath(fsid, 2) is /", r);
	}
	if (fd >= 0) sys1(SYS_close, fd);
}

/* the volume's list of attributes (ATTR_VOL_ATTRIBUTES) against what getattrlist returns, one attribute per call */
/* returned: with the list of returned attributes; otherwise the call itself must succeed */
static unsigned int answered(const char *path, int group, unsigned int bit, int returned)
{
	static unsigned int b[2048];
	struct attrlist_ al = { ATTR_BIT_MAP_COUNT, 0, 0, 0, 0, 0, 0 };
	unsigned int *req = &al.commonattr;
	req[group] = bit;
	if (returned) {
		al.commonattr |= 0x80000000u;   /* ATTR_CMN_RETURNED_ATTRS */
	}
	if (group == 1) {
		al.volattr |= 0x80000000u;      /* ATTR_VOL_INFO */
	}
	memset(b, 0, sizeof(b));
	if (sys5(SYS_getattrlist, path, &al, b, sizeof(b), 0x21) != 0) {        /* NOFOLLOW | ATTR_CMN_EXTENDED */
		return 0;
	}
	return returned ? b[1 + group] & bit : bit;
}
static void step_volattr(void)
{
	static const char *const name[5] = { "common", "volume", "directory", "file", "extended" };
	/*
	 * Listed but not returned, or only for some files: what XNU adds to every volume's list by itself (script, Finder
	 * info, generation count, document id, ACL and both UUIDs, encodings used) and the request flag ATTR_VOL_INFO.
	 */
	static const unsigned int mayfail[5] = { 0x01d84100u, 0x80010000u, 0, 0, 0 };
	static const char *const path[4] = { "/", "/t", "/t/read.bin", "/link" };
	struct attrlist_ al = { ATTR_BIT_MAP_COUNT, 0, 0, 0x80000000u | 0x40000000u, 0, 0, 0 };
	unsigned int v[11];     /* length, valid[5], native[5] */
	long r = sys5(SYS_getattrlist, "/", &al, v, sizeof(v), 0);
	say("volattr", r == 0 && v[0] == sizeof(v), "ATTR_VOL_ATTRIBUTES of /", r);
	if (r != 0) {
		return;
	}
	for (int g = 0; g < 5; g++) {
		unsigned int notret = 0, notlist = 0;
		um_printf("rofs: volattr info %s valid %x native %x\n", name[g], v[1 + g], v[6 + g]);
		say("volattr", (v[6 + g] & ~v[1 + g]) == 0, "native is part of valid", g);
		for (int p = 0; p < 4; p++) {
			if ((g == 1 || g == 2) && p > 1) continue;      /* a directory */
			if (g == 3 && p != 2) continue;                 /* a regular file */
			for (unsigned int bit = 1; bit != 0; bit <<= 1) {
				unsigned int a = answered(path[p], g, bit, 1);
				if ((v[1 + g] & bit & ~mayfail[g]) != 0 &&
				    (a == 0 || answered(path[p], g, bit, 0) == 0)) notret |= bit;
				if (a != 0 && (v[1 + g] & bit) == 0) notlist |= bit;
			}
		}
		if (notret | notlist) {
			um_printf("rofs: volattr %s listed, not returned: %x; returned, not listed: %x\n", name[g], notret, notlist);
		}
		say("volattr", notret == 0, "every listed attribute is returned", g);
		say("volattr", notlist == 0, "every returned attribute is listed", g);
	}
}

/* the dslocal mount made by mount_hostfs (struct statfs64: f_fstypename at 72, f_mntonname 88, f_mntfromname 1112) */
#define SYS_statfs64 345
#define SYS_unmount 159
#define SYS_mount 167
static const char *sfs_type(const unsigned char *b) { return (const char *)b + 72; }
static const char *sfs_on(const unsigned char *b) { return (const char *)b + 88; }
static const char *sfs_from(const unsigned char *b) { return (const char *)b + 1112; }
/* mount_hostfs mounts the root's export again at /System/Volumes/Preboot, rooted at that directory
   (struct umhostfs_args2, UMHOSTFS_ARGS_F_ROOTEXPORT), so statfs("/") and statfs(Preboot) differ as on macOS */
struct hfs_args2 { unsigned int version, export_id, flags, reserved; char subdir[256]; };
static long mount_subdir(const char *node, const char *subdir)
{
	static struct hfs_args2 a;
	memset(&a, 0, sizeof(a));
	a.version = 2;
	a.flags = 0x4;            /* UMHOSTFS_ARGS_F_ROOTEXPORT */
	for (unsigned i = 0; subdir[i] && i < sizeof(a.subdir) - 1; i++) a.subdir[i] = subdir[i];
	return sys4(SYS_mount, "hostfs", node, 0, &a);
}

/* fds opened through / before mount_hostfs mounts Preboot over System/Volumes/Preboot (step_dslocal) */
static long pre_fd = -1, pre_fd2 = -1;

static void step_preboot(void)
{
	static unsigned char sfs[2168], rsfs[2168];
	static char buf[64];
	struct stat64 st, rst, vst;
	long r = sys2(SYS_statfs64, "/System/Volumes/Preboot/", sfs), fd;
	sys2(SYS_statfs64, "/", rsfs);
	um_printf("rofs: preboot info statfs(/System/Volumes/Preboot/) = %ld type \"%s\" from \"%s\" on \"%s\" fsid %x:%x (/ %x:%x)\n",
	          r, sfs_type(sfs), sfs_from(sfs), sfs_on(sfs), *(unsigned int *)(sfs + 48), *(unsigned int *)(sfs + 52),
	          *(unsigned int *)(rsfs + 48), *(unsigned int *)(rsfs + 52));
	say("preboot", r == 0 && !strcmp(sfs_on(sfs), "/System/Volumes/Preboot"), "Preboot is a mount", r);
	say("preboot", memcmp(sfs + 48, rsfs + 48, 8) != 0, "Preboot f_fsid differs from /'s", 0);
	say("preboot", !strcmp(sfs_from(sfs), "hostfs:/System/Volumes/Preboot"), "Preboot from hostfs:/System/Volumes/Preboot", 0);
	r = sys2(SYS_stat64, "/System/Volumes/Preboot", &st);
	sys2(SYS_stat64, "/", &rst);
	say("preboot", r == 0 && st.st_ino == 2 && st.st_dev != rst.st_dev, "Preboot root st_ino 2, own st_dev", (long)st.st_ino);
	r = sys2(SYS_stat64, "/System/Volumes/Preboot/..", &st);
	sys2(SYS_stat64, "/System/Volumes", &vst);
	say("preboot", r == 0 && st.st_ino == vst.st_ino && st.st_dev == rst.st_dev, "Preboot/.. is /System/Volumes", r);
	fd = openr("/System/Volumes/Preboot/probe.txt", O_RDONLY);
	memset(buf, 0, sizeof(buf));
	r = fd >= 0 ? sys3(SYS_read, fd, buf, sizeof(buf) - 1) : fd;
	say("preboot", r == 8 && !memcmp(buf, "preboot\n", 8), "read Preboot/probe.txt (the root's files)", r);
	/* one vnode per host file (struct umhfs_tree): probe.txt was opened through / before the Preboot mount; the open
	   through the Preboot mount must give that same vnode (same st_dev and st_ino), not a second one */
	{
		struct stat64 a, b;
		long ra = pre_fd >= 0 ? sys2(SYS_fstat64, pre_fd, &a) : pre_fd, rb = fd >= 0 ? sys2(SYS_fstat64, fd, &b) : fd;
		um_printf("rofs: preboot info probe.txt via / dev %x ino %lld, via Preboot dev %x ino %lld\n", ra == 0 ? a.st_dev : 0,
		          ra == 0 ? (long long)a.st_ino : 0, rb == 0 ? b.st_dev : 0, rb == 0 ? (long long)b.st_ino : 0);
		say("preboot", ra == 0 && rb == 0 && a.st_ino == b.st_ino && a.st_dev == b.st_dev,
		    "one vnode: probe.txt opened via / before the mount and via Preboot after", ra ? ra : rb);
	}
	if (fd >= 0) sys1(SYS_close, fd);
	/* a file whose vnode came from / stays renamable and removable through Preboot (DELETE/RENAME get a vnode of
	   the Preboot mount: rename/unlink refuse one of another mount) */
	r = sys2(128 /* SYS_rename */, "/System/Volumes/Preboot/probe2.txt", "/System/Volumes/Preboot/probe3.txt");
	say("preboot", r == 0, "rename Preboot/probe2.txt (open through /) to probe3.txt", r);
	r = sys1(SYS_unlink, "/System/Volumes/Preboot/probe3.txt");
	say("preboot", r == 0, "unlink Preboot/probe3.txt", r);
	memset(buf, 0, sizeof(buf));
	r = pre_fd2 >= 0 ? sys4(153 /* SYS_pread */, pre_fd2, buf, sizeof(buf) - 1, 0) : pre_fd2;
	say("preboot", r == 9 && !memcmp(buf, "preboot2\n", 9), "the fd opened through / still reads it", r);
	if (pre_fd >= 0) sys1(SYS_close, pre_fd);
	if (pre_fd2 >= 0) sys1(SYS_close, pre_fd2);
	r = mount_subdir("/t/deep", "t/deep/a/b");
	say("preboot", r == 0, "subdir mount t/deep/a/b at /t/deep", r);
	if (r == 0) {
		fd = openr("/t/deep/c/d/e/f.txt", O_RDONLY);
		memset(buf, 0, sizeof(buf));
		r = fd >= 0 ? sys3(SYS_read, fd, buf, sizeof(buf) - 1) : fd;
		say("preboot", r == 5 && !memcmp(buf, "deep\n", 5), "read through the subdir mount", r);
		if (fd >= 0) sys1(SYS_close, fd);
		say("preboot", sys2(SYS_unmount, "/t/deep", 0) == 0, "unmount the subdir mount", 0);
	}
	say("preboot", mount_subdir("/t/deep", "t/../t") < 0, "subdir with .. refused", 0);
	say("preboot", mount_subdir("/t/deep", "link") < 0, "subdir through a symlink refused", 0);
	say("preboot", mount_subdir("/t/deep", "t/read.bin") < 0, "subdir that is a file refused", 0);
	say("preboot", mount_subdir("/t/deep", "t/none") < 0, "missing subdir refused", 0);
	r = sys2(SYS_unmount, "/System/Volumes/Preboot", 0);
	say("preboot", r == 0, "unmount /System/Volumes/Preboot", r);
}

/*
 * export 1 is the root's tree again. With a host and kext that have statfs tree_id, one vnode per file
 * across / and /System/Volumes/Data (whichever opened it first); without, a vnode per mount. Either way rename and
 * unlink through the other mount work, and the Data mount still unmounts once the fds are closed.
 */
static void step_datashare(void)
{
	static char buf[64];
	struct stat64 a, b, c, d;
	long fa = openr("/t/ds1.txt", O_RDONLY), fb = openr("/System/Volumes/Data/t/ds1.txt", O_RDONLY);
	long fc = openr("/System/Volumes/Data/t/ds2.txt", O_RDONLY), fd = openr("/t/ds2.txt", O_RDONLY), r;
	say("datashare", fa >= 0 && fb >= 0 && fc >= 0 && fd >= 0, "open ds1 via / then Data, ds2 via Data then /",
	    fa < 0 ? fa : fb < 0 ? fb : fc < 0 ? fc : fd);
	if (fa >= 0 && fb >= 0 && fc >= 0 && fd >= 0 && sys2(SYS_fstat64, fa, &a) == 0 && sys2(SYS_fstat64, fb, &b) == 0 &&
	    sys2(SYS_fstat64, fc, &c) == 0 && sys2(SYS_fstat64, fd, &d) == 0) {
		int s1 = a.st_dev == b.st_dev && a.st_ino == b.st_ino, s2 = c.st_dev == d.st_dev && c.st_ino == d.st_ino;
		um_printf("rofs: datashare info shared=%d ds1 / dev %x ino %lld, Data dev %x ino %lld; ds2 shared=%d\n",
		          s1, a.st_dev, (long long)a.st_ino, b.st_dev, (long long)b.st_ino, s2);
		say("datashare", a.st_ino == b.st_ino && c.st_ino == d.st_ino && s1 == s2, "same host inode, same sharing both ways", 0);
	}
	r = sys2(128 /* SYS_rename */, "/System/Volumes/Data/t/ds1.txt", "/System/Volumes/Data/t/ds3.txt");
	say("datashare", r == 0, "rename Data/t/ds1.txt (open through /) to ds3.txt", r);
	r = sys1(SYS_unlink, "/t/ds2.txt");
	say("datashare", r == 0, "unlink /t/ds2.txt (open through Data first)", r);
	memset(buf, 0, sizeof(buf));
	r = fc >= 0 ? sys4(153 /* SYS_pread */, fc, buf, sizeof(buf) - 1, 0) : fc;
	say("datashare", r == 4 && !memcmp(buf, "ds2\n", 4), "the Data fd still reads the unlinked ds2", r);
	if (fa >= 0) sys1(SYS_close, fa);
	if (fb >= 0) sys1(SYS_close, fb);
	if (fc >= 0) sys1(SYS_close, fc);
	if (fd >= 0) sys1(SYS_close, fd);
}

static void step_dslocal(void)
{
	static unsigned char sfs[2168];
	static char buf[64];
	char *argv[] = { "mount_hostfs", "-o", "update", "/", 0 }, *envp[] = { 0 };
	struct stat64 st;
	s32 pid = 0;
	int ws = -1, nodsl = sys2(SYS_stat64, "/t/nodsl", &st) == 0;
	long r, fd;
	pre_fd = openr("/System/Volumes/Preboot/probe.txt", O_RDONLY);    /* through /: Preboot is not mounted yet */
	pre_fd2 = openr("/System/Volumes/Preboot/probe2.txt", O_RDONLY);
	say("preboot", pre_fd >= 0 && pre_fd2 >= 0, "open Preboot/probe.txt, probe2.txt through / (before the mount)",
	    pre_fd < 0 ? pre_fd : pre_fd2);
	r = sys5(SYS_posix_spawn, &pid, "/sbin/mount_hostfs", 0, argv, envp);
	say("dslocal", r == 0, "posix_spawn /sbin/mount_hostfs -o update /", r);
	if (r == 0) {
		sys4(SYS_wait4, pid, &ws, 0, 0);
	}
	say("dslocal", WIFEXITED(ws) && WEXITSTATUS(ws) == 0, "mount_hostfs exit status 0", ws);
	step_preboot();
	r = sys2(SYS_statfs64, "/System/Volumes/Data", sfs);
	um_printf("rofs: dslocal info statfs(/System/Volumes/Data) = %ld type \"%s\" from \"%s\" on \"%s\"\n", r, sfs_type(sfs),
	          sfs_from(sfs), sfs_on(sfs));
	say("dslocal", r == 0 && !strcmp(sfs_type(sfs), "apfs") && !strcmp(sfs_from(sfs), "hostfs1") &&
	    !strcmp(sfs_on(sfs), "/System/Volumes/Data"), "Data: apfs, from hostfs1 (unchanged)", r);
	memset(sfs, 0, sizeof(sfs));
	r = sys2(SYS_statfs64, "/private/var/db/dslocal", sfs);
	um_printf("rofs: dslocal info statfs(/private/var/db/dslocal) = %ld type \"%s\" from \"%s\" on \"%s\"%s\n", r, sfs_type(sfs),
	          sfs_from(sfs), sfs_on(sfs), nodsl ? " (host without export 2)" : "");
	if (nodsl) {
		say("dslocal", r == 0 && !strcmp(sfs_on(sfs), "/") && strcmp(sfs_type(sfs), "apfs"),
		    "no export 2: dslocal is a directory of / (not mounted)", r);
		fd = openr("/private/var/db/dslocal/probe.txt", O_RDONLY);
		say("dslocal", fd < 0, "no export 2: export-2 files absent", fd);
		if (fd >= 0) sys1(SYS_close, fd);
	} else {
		const char *from = sfs_from(sfs), *slash = 0;
		for (const char *c = from; *c; c++) {
			if (*c == '/') slash = c;
		}
		say("dslocal", r == 0 && !strcmp(sfs_type(sfs), "apfs"), "dslocal f_fstypename apfs", r);
		say("dslocal", !strcmp(from, "/dev/hostfs2"), "dslocal f_mntfromname /dev/hostfs2", 0);
		say("dslocal", slash && !strcmp(slash + 1, "hostfs2"), "strrchr(from, '/') + 1 is hostfs2", 0);
		say("dslocal", !strcmp(sfs_on(sfs), "/private/var/db/dslocal"), "dslocal f_mntonname", 0);
		say("dslocal", sys2(SYS_stat64, "/private/var/db/dslocal", &st) == 0 && st.st_ino == 2,
		    "dslocal root st_ino == 2", (long)st.st_ino);
		fd = openr("/private/var/db/dslocal/probe.txt", O_RDONLY);
		memset(buf, 0, sizeof(buf));
		r = fd >= 0 ? sys3(SYS_read, fd, buf, sizeof(buf) - 1) : fd;
		say("dslocal", r == 8 && !memcmp(buf, "dslocal\n", 8), "read export 2's probe.txt", r);
		if (fd >= 0) sys1(SYS_close, fd);
		{   /* mmap of an export-2 file: DAX-eligible although f_fstypename says apfs (the kext checks the VFS name);
			   run.sh looks for the DAX pager's "size 8" line between the two info lines when booted with um_dax_log=1 */
			volatile char *p;
			fd = openr("/private/var/db/dslocal/probe.txt", O_RDONLY);
			um_printf("rofs: dslocal info mmap begin\n");
			p = fd >= 0 ? um_mmap(0, 8, PROT_READ, MAP_PRIVATE, (int)fd, 0) : MAP_FAILED;
			say("dslocal", p != MAP_FAILED && p[0] == 'd' && p[6] == 'l' && p[7] == '\n',
			    "mmap PROT_READ MAP_PRIVATE of export 2's probe.txt", fd);
			if (p != MAP_FAILED) sys2(SYS_munmap, p, 8);
			um_printf("rofs: dslocal info mmap end\n");
			if (fd >= 0) sys1(SYS_close, fd);
		}
		fd = sys3(SYS_open, "/private/var/db/dslocal/w.txt", O_RDWR | O_CREAT | O_TRUNC, 0644);
		r = fd >= 0 ? sys3(SYS_write, fd, "od\n", 3) : fd;
		say("dslocal", r == 3 && sys1(SYS_fsync, fd) == 0, "write w.txt through the dslocal mount", r);
		if (fd >= 0) sys1(SYS_close, fd);
		{   /* a new mount of an export the host does not have fails (what the default boot's dslocal mount does) */
			unsigned int args[4] = { 1, 7, 3, 0 };
			r = sys4(SYS_mount, "hostfs", "/t/deep", 0, args);
			say("dslocal", r < 0, "mount of a missing export fails", r);
		}
		r = sys2(SYS_unmount, "/private/var/db/dslocal", 0);
		say("dslocal", r == 0, "unmount /private/var/db/dslocal", r);
	}
	step_datashare();
	r = sys2(SYS_unmount, "/System/Volumes/Data", 0);
	say("dslocal", r == 0, "unmount /System/Volumes/Data", r);
}

int um_main(int argc, char **argv, char **envp)
{
	(void)envp;
	if (argc > 1 && !strcmp(argv[1], "child")) {
		return 7;
	}
	long fd = sys3(SYS_open, "/dev/console", O_RDWR | O_NOCTTY, 0);
	if (fd >= 0) {
		sys2(SYS_dup2, fd, 1);
		um_out_fd = 1;
	}
	um_printf("rofs: start\n");
	step_read();
	step_map("mmapp", "/t/mmapp.bin", PROT_READ, MAP_PRIVATE, 0);
	step_map("mmaps", "/t/mmaps.bin", PROT_READ, MAP_SHARED, 0);
	step_map("cow", "/t/cow.bin", PROT_READ | PROT_WRITE, MAP_PRIVATE, 1);
	step_sig();
	step_exec();
	step_write();
	step_getpath();
	step_map("mshared", "/t/mshared.bin", PROT_READ | PROT_WRITE, MAP_SHARED, 1);
	step_coh();
	step_cache();
	step_xlist();
	step_bulk();
	step_bulkx();
	step_fileid();
	step_volattr();
	step_dslocal();
	for (int i = 0; i < 2; i++) {
		say("sync", sys1(SYS_sync, 0) == 0, "sync()", i);
		um_sleep_ms(200);
	}
	/* once written back, a page is clean: further syncs must not write it again (host mtime stays put) */
	{
		static const char *wr[] = { "/t/write.bin", "/t/mshared.bin" };
		struct timespec before[2];
		struct stat64 st;
		for (int i = 0; i < 2; i++) {
			before[i].tv_sec = before[i].tv_nsec = -1;
			if (sys2(SYS_stat64, wr[i], &st) == 0) before[i] = st.st_mtimespec;
		}
		um_sleep_ms(1100);
		for (int i = 0; i < 3; i++) {
			sys1(SYS_sync, 0);
			um_sleep_ms(100);
		}
		for (int i = 0; i < 2; i++) {
			long ok = sys2(SYS_stat64, wr[i], &st) == 0 && st.st_mtimespec.tv_sec == before[i].tv_sec &&
			    st.st_mtimespec.tv_nsec == before[i].tv_nsec;
			say("rewrite", (int)ok, wr[i], st.st_mtimespec.tv_sec - before[i].tv_sec);
		}
	}
	{
		static const char *all[] = { "/t/read.bin", "/t/mmapp.bin", "/t/mmaps.bin", "/t/cow.bin", "/t/sig.bin",
			                     "/t/exec.bin", "/t/write.bin", "/t/mshared.bin", "/t/coh.bin" };
		for (unsigned i = 0; i < sizeof(all) / sizeof(all[0]); i++) {
			long f = openr(all[i], O_RDONLY);
			say("fsync", f >= 0 && sys1(SYS_fsync, f) == 0, all[i], f);
			if (f >= 0) sys1(SYS_close, f);
		}
	}
	um_printf("rofs: DONE fail=%d\n", g_fail);
	sys2(SYS_reboot, RB_HALT, 0);
	return g_fail ? 1 : 0;
}
