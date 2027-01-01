/*
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 *
 * test_linkmeta DIR [LOWERLINK]: owner, mode, flags and birth time of symbolic links. DIR is an empty folder, or an
 * overlay mount whose lower layer holds the symbolic link LOWERLINK (linkmeta.sh makes both). Leaves its files in DIR.
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <unistd.h>

#include "hostfs.h"
#include "hostfs_darwin.h"

static int fails, checks;
#define CHECK(c) do { checks++; if (!(c)) { fails++; fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)
#define CHECKEQ(a, b) do { long long _a = (long long)(a), _b = (long long)(b); checks++; if (_a != _b) { fails++; \
	fprintf(stderr, "FAIL %s:%d: %s = %lld, want %lld\n", __FILE__, __LINE__, #a, _a, _b); } } while (0)

static const char *dir;
static um_hfd_t root;

static um_hfd_t
mk(um_hfd_t d, const char *name, uint32_t vtype, const char *tgt)
{
	um_hfd_t h = -1;
	struct um_hfs_attr a;
	CHECKEQ(hostfs_create(d, name, vtype == D_VLNK ? 0755 : 0644, vtype, tgt, &h, &a), 0);
	return h;
}

/* what a guest's symlink(2) by user uid does: create, then the owner */
static void
mkl(const char *name, uint32_t uid)
{
	struct um_hfs_attr a, o;
	um_hfd_t h = mk(root, name, D_VLNK, "target");
	memset(&a, 0, sizeof(a));
	a.uid = uid;
	a.gid = 20;
	CHECKEQ(hostfs_setattr2(h, &a, UM_HFS_SET_UID | UM_HFS_SET_GID, &o), 0);
	CHECKEQ(o.uid, uid);
	CHECKEQ(o.gid, 20);
	CHECKEQ(o.mode, D_S_IFLNK | 0755);
	hostfs_close(h);
}

/* each field of two answers for one name; a field that differs is printed with a third answer, which says if it stays */
static void
same_attr(const char *name, um_hfd_t h, const struct um_hfs_attr *a, const struct um_hfs_attr *b)
{
	struct um_hfs_attr c;
	memset(&c, 0, sizeof(c));
	CHECKEQ(hostfs_getattr(h, &c), 0);
#define SAME(f) do { checks++; if (a->f != b->f) { fails++; fprintf(stderr, "FAIL %s: " #f ": lookup %lld, getattr %lld, " \
	"again %lld\n", name, (long long)a->f, (long long)b->f, (long long)c.f); } } while (0)
	SAME(ino); SAME(size); SAME(blocks); SAME(nlink); SAME(mode); SAME(uid); SAME(gid); SAME(flags);
	SAME(atime_ns); SAME(mtime_ns); SAME(ctime_ns); SAME(btime_ns); SAME(rdev); SAME(gen);
#undef SAME
}

static struct um_hfs_attr
look(um_hfd_t d, const char *name)
{
	struct um_hfs_attr a, b;
	um_hfd_t h = -1;
	memset(&a, 0, sizeof(a));
	memset(&b, 0, sizeof(b));
	CHECKEQ(hostfs_lookup(d, name, 0, &h, &a), 0);
	CHECKEQ(hostfs_getattr(h, &b), 0);
	same_attr(name, h, &a, &b);
	hostfs_close(h);
	return a;
}

static int
records(void)
{
	char p[4200];
	struct dirent *de;
	int n = 0;
	DIR *d;
	snprintf(p, sizeof(p), "%s/.xnu-um/link", dir);
	d = opendir(p);
	while (d && (de = readdir(d))) {
		n += de->d_name[0] != '.';
	}
	if (d) {
		closedir(d);
	}
	return n;
}

/* every entry of the folder as a listing shows it must equal what a lookup says */
static int
list_same(um_hfd_t d)
{
	static _Alignas(8) char buf[65536];
	uint64_t ck = 0;
	int links = 0;
	int64_t r;
	while ((r = hostfs_readdirplusx(d, &ck, buf, sizeof(buf))) > 0) {
		for (int64_t off = 0; off < r;) {
			struct um_hfs_direntplusx *x = (struct um_hfs_direntplusx *)(void *)(buf + off);
			off += x->reclen;
			if (x->name[0] == '.') {
				continue;
			}
			struct um_hfs_attr a = look(d, x->name);
			CHECKEQ(x->attr_err, 0);
			CHECKEQ(x->attr.uid, a.uid);
			CHECKEQ(x->attr.gid, a.gid);
			CHECKEQ(x->attr.mode, a.mode);
			CHECKEQ(x->attr.flags, a.flags);
			CHECKEQ(x->attr.btime_ns, a.btime_ns);
			links += (a.mode & D_S_IFMT) == D_S_IFLNK;
		}
	}
	CHECKEQ(r, 0);
	return links;
}

static void *
changer(void *p)
{
	uint32_t uid = (uint32_t)(uintptr_t)p;
	struct um_hfs_attr a, o;
	um_hfd_t h = -1;
	CHECKEQ(hostfs_lookup(root, "busy", 0, &h, &o), 0);
	memset(&a, 0, sizeof(a));
	a.uid = uid;
	a.gid = uid;
	for (int i = 0; i < 3000; i++) {
		if (hostfs_setattr2(h, &a, UM_HFS_SET_UID | UM_HFS_SET_GID, &o) != 0 || o.uid < 601 || o.uid > 604 ||
		    o.uid != o.gid) {
			CHECK(!"a change was lost or torn");
			break;
		}
	}
	hostfs_close(h);
	return NULL;
}

static int64_t left[200][2];
static int nleft;

/* a link was made here: a record of that name is gone. 1 if there was one */
static int
forget(const struct um_hfs_attr *a)
{
	for (int i = 0; i < nleft; i++) {
		if (left[i][0] == (int64_t)a->ino && left[i][1] == a->btime_ns) {
			nleft--;
			left[i][0] = left[nleft][0];
			left[i][1] = left[nleft][1];
			return 1;
		}
	}
	return 0;
}

static void *
maker(void *p)
{
	uint32_t uid = (uint32_t)(uintptr_t)p;
	char name[16];
	snprintf(name, sizeof(name), "u%u", uid);
	for (int i = 0; i < 3000; i++) {
		struct um_hfs_attr a, o;
		um_hfd_t h = -1;
		memset(&a, 0, sizeof(a));
		a.uid = uid;
		if (hostfs_create(root, name, 0755, D_VLNK, "t", &h, &o) != 0 || o.uid != 0 ||
		    hostfs_getattr(h, &o) != 0 || o.uid != 0 || hostfs_setattr(h, &a, UM_HFS_SET_UID) != 0 ||
		    (i % 2 && sched_yield() != 0) || hostfs_getattr(h, &o) != 0 || o.uid != uid ||
		    hostfs_remove(root, name, 0) != 0) {
			CHECK(!"a link had another link's owner, or lost its own");
			hostfs_close(h);
			break;
		}
		hostfs_close(h);
	}
	return NULL;
}

static void *
remover(void *name)
{
	CHECKEQ(hostfs_remove(root, name, 0), 0);
	return NULL;
}

int
main(int argc, char **argv)
{
	struct hostfs_export_opts o;
	struct um_hfs_attr a, b;
	char p[4400];
	um_hfd_t h, h2, d;
	int n0, same;
	if (argc < 2) {
		return 2;
	}
	dir = argv[1];
	memset(&o, 0, sizeof(o));
	CHECKEQ(hostfs_export_add(0, dir, &o), 0);
	CHECKEQ(hostfs_root(0, &root), 0);

	/* a link without a record: the default owner, and nothing is made on the host for it */
	snprintf(p, sizeof(p), "%s/plain", dir);
	CHECKEQ(symlink("target", p), 0);
	a = look(root, "plain");
	CHECKEQ(a.uid, 0);
	CHECKEQ(a.gid, 0);
	CHECKEQ(a.mode, D_S_IFLNK | 0755);
	snprintf(p, sizeof(p), "%s/.xnu-um", dir);
	CHECKEQ(access(p, F_OK), -1);

	/* a new link belongs to its maker; mode, flags and both kinds of times */
	mkl("mine", 501);
	a = look(root, "mine");
	CHECKEQ(a.uid, 501);
	CHECKEQ(hostfs_lookup(root, "mine", 0, &h, &a), 0);
	memset(&b, 0, sizeof(b));
	b.mode = 0700;
	b.flags = 2;
	b.btime_ns = 1000000001;
	b.mtime_ns = 2000000002;
	b.atime_ns = 3000000003;
	CHECKEQ(hostfs_setattr(h, &b, UM_HFS_SET_MODE | UM_HFS_SET_FLAGS | UM_HFS_SET_BTIME | UM_HFS_SET_MTIME |
	    UM_HFS_SET_ATIME), 0);
	hostfs_close(h);
	a = look(root, "mine");
	CHECKEQ(a.mode, D_S_IFLNK | 0700);
	CHECKEQ(a.flags, 2);
	CHECKEQ(a.uid, 501);
	CHECKEQ(a.gid, 20);
	CHECKEQ(a.btime_ns, 1000000001);
	CHECKEQ(a.mtime_ns, 2000000002);
	CHECKEQ(a.atime_ns, 3000000003);
	CHECKEQ(records(), 1);
	CHECKEQ(hostfs_lookup(root, "mine", 0, &h, &a), 0);
	CHECKEQ(hostfs_readlink(h, p, sizeof(p)), 6);
	hostfs_close(h);

	/* a second export of the same folder, which found no store before there was one */
	CHECKEQ(hostfs_export_add(1, dir, &o), 0);
	CHECKEQ(hostfs_root(1, &h2), 0);
	a = look(h2, "mine");
	CHECKEQ(a.uid, 501);
	hostfs_close(h2);

	/* rename, hard link, remove */
	d = mk(root, "dir", D_VDIR, NULL);
	CHECKEQ(hostfs_rename(root, "mine", d, "moved", 0), 0);
	a = look(d, "moved");
	CHECKEQ(a.uid, 501);
	CHECKEQ(a.mode, D_S_IFLNK | 0700);
	CHECKEQ(hostfs_lookup(d, "moved", 0, &h, &a), 0);
	CHECKEQ(hostfs_link(h, root, "second"), 0);
	hostfs_close(h);
	CHECKEQ(hostfs_remove(d, "moved", 0), 0);
	a = look(root, "second");
	CHECKEQ(a.uid, 501);
	CHECKEQ(a.mode, D_S_IFLNK | 0700);
	CHECKEQ(records(), 1);
	CHECKEQ(hostfs_remove(root, "second", 0), 0);
	CHECKEQ(records(), 0);

	/* replace: the record of the replaced link goes, the one of the moved link stays; a swap keeps both */
	mkl("x", 501);
	mkl("y", 502);
	CHECKEQ(records(), 2);
	CHECKEQ(hostfs_rename(root, "x", root, "y", D_RENAME_SWAP), 0);
	CHECKEQ(look(root, "x").uid, 502);
	CHECKEQ(look(root, "y").uid, 501);
	CHECKEQ(records(), 2);
	CHECKEQ(hostfs_rename(root, "x", root, "y", 0), 0);
	CHECKEQ(look(root, "y").uid, 502);
	CHECKEQ(records(), 1);
	hostfs_close(mk(root, "file", D_VREG, NULL));
	CHECKEQ(hostfs_rename(root, "file", root, "y", 0), 0);
	CHECKEQ(look(root, "y").mode, D_S_IFREG | 0644);
	CHECKEQ(look(root, "y").uid, 0);
	CHECKEQ(records(), 0);

	/* an inode number used again, also within one tick of the clock (ext4 does that at once): a new link never gets the
	   old owner. First removed by the guest, then by the host behind our back: there the old record stays until a
	   link made here has its name. left: the names whose records must still be there */
	n0 = same = nleft = 0;
	for (int i = 0; i < 400; i++) {
		mkl("re", 501);
		b = look(root, "re");
		same += forget(&b);
		if (i < 200) {
			CHECKEQ(hostfs_remove(root, "re", 0), 0);
			CHECKEQ(records(), 0);
		} else {
			snprintf(p, sizeof(p), "%s/re", dir);
			CHECKEQ(unlink(p), 0);
			left[nleft][0] = (int64_t)b.ino;
			left[nleft++][1] = b.btime_ns;
		}
		hostfs_close(mk(root, "re", D_VLNK, "other"));
		a = look(root, "re");
		n0 += a.ino == b.ino;
		same += forget(&a);
		CHECKEQ(a.uid, 0);
		CHECKEQ(a.gid, 0);
		CHECKEQ(hostfs_remove(root, "re", 0), 0);
	}
	printf("  inode number used again at once in %d of 400 rounds; %d new links had the name of an old record\n", n0, same);
	n0 = records();
	CHECKEQ(n0, nleft);
	CHECKEQ(nleft, 200 - same);
	/* take the old records away: a later link may rightly drop one of them, and from here every count is exact */
	for (int i = 0; i < nleft; i++) {
		snprintf(p, sizeof(p), "%s/.xnu-um/link/%llx.%llx", dir, (unsigned long long)left[i][0],
		    (unsigned long long)left[i][1]);
		CHECKEQ(unlink(p), 0);
	}
	CHECKEQ(records(), 0);
	/* the same without luck: a record for this inode number with another birth time, and one with the right name */
	a = look(root, "plain");
	snprintf(p, sizeof(p), "%s/.xnu-um/link/%llx.%llx", dir, (unsigned long long)a.ino, (unsigned long long)a.btime_ns - 1);
	CHECKEQ(symlink("v1 mode=0120700 uid=501 gid=20", p), 0);
	CHECKEQ(look(root, "plain").uid, 0);
	CHECKEQ(unlink(p), 0);
	snprintf(p, sizeof(p), "%s/.xnu-um/link/%llx.%llx", dir, (unsigned long long)a.ino, (unsigned long long)a.btime_ns);
	CHECKEQ(symlink("v1 mode=0120700 uid=501 gid=20", p), 0);
	CHECKEQ(look(root, "plain").uid, 501);
	CHECKEQ(unlink(p), 0);

	/* changes from four threads at once */
	mkl("busy", 601);
	pthread_t t[4];
	for (int i = 0; i < 4; i++) {
		pthread_create(&t[i], NULL, changer, (void *)(uintptr_t)(601 + i));
	}
	for (int i = 0; i < 4; i++) {
		pthread_join(t[i], NULL);
	}
	CHECKEQ(records(), 1);

	/* links of four users made and removed at once: each keeps its own owner, and no record stays */
	for (int i = 0; i < 4; i++) {
		pthread_create(&t[i], NULL, maker, (void *)(uintptr_t)(701 + i));
	}
	for (int i = 0; i < 4; i++) {
		pthread_join(t[i], NULL);
	}
	CHECKEQ(records(), 1);

	/* two names of one link removed at once: whoever is last drops the record */
	for (int i = 0; i < 500; i++) {
		mkl("h0", 501);
		CHECKEQ(hostfs_lookup(root, "h0", 0, &h, &a), 0);
		CHECKEQ(hostfs_link(h, root, "h1"), 0);
		hostfs_close(h);
		pthread_create(&t[0], NULL, remover, "h0");
		pthread_create(&t[1], NULL, remover, "h1");
		pthread_join(t[0], NULL);
		pthread_join(t[1], NULL);
	}
	CHECKEQ(records(), 1);

	/* a change after the removal leaves no record; a refused replace leaves the one that is there */
	mkl("gone", 501);
	CHECKEQ(hostfs_lookup(root, "gone", 0, &h, &a), 0);
	CHECKEQ(hostfs_remove(root, "gone", 0), 0);
	CHECKEQ(hostfs_setattr(h, &a, UM_HFS_SET_UID), 0);
	hostfs_close(h);
	CHECKEQ(records(), 1);
	mkl("keep", 501);
	hostfs_close(mk(root, "other", D_VLNK, "t"));
	CHECKEQ(hostfs_rename(root, "other", root, "keep", D_RENAME_EXCL), -D_EEXIST);
	CHECKEQ(hostfs_remove(root, "keep", 1) < 0, 1);
	CHECKEQ(look(root, "keep").uid, 501);
	CHECKEQ(records(), 2);

	/* a lower link of an overlay: changed, then copied up by a rename, then looked up again */
	if (argc > 2) {
		a = look(root, argv[2]);
		CHECKEQ(a.uid, 0);
		CHECKEQ(hostfs_lookup(root, argv[2], 0, &h, &a), 0);
		memset(&b, 0, sizeof(b));
		b.uid = 501;
		b.mode = 0700;
		CHECKEQ(hostfs_setattr(h, &b, UM_HFS_SET_UID | UM_HFS_SET_MODE), 0);
		CHECKEQ(hostfs_getattr(h, &a), 0);
		CHECKEQ(a.uid, 501);
		hostfs_close(h);
		CHECKEQ(hostfs_rename(root, argv[2], root, "lowmoved", 0), 0);
		a = look(root, "lowmoved");
		CHECKEQ(a.uid, 501);
		CHECKEQ(a.mode, D_S_IFLNK | 0700);
	}

	/* listings say the same as lookups, on a writable and on a sealed (fast listing) export */
	mkl("l1", 501);
	mkl("l2", 502);
	CHECK(list_same(root) >= 4);
	o.sealed = 1;
	CHECKEQ(hostfs_export_add(2, dir, &o), 0);
	CHECKEQ(hostfs_root(2, &h2), 0);
	CHECK(list_same(h2) >= 4);
	CHECKEQ(look(h2, "l2").uid, 502);
	CHECKEQ(hostfs_lookup(h2, "l2", 0, &h, &a), 0);
	CHECKEQ(hostfs_setattr(h, &a, UM_HFS_SET_UID), -D_EROFS);
	hostfs_close(h);
	CHECKEQ(hostfs_lookup(root, ".xnu-um", 0, &h, &a), -D_ENOENT);

	/* a new start: the records are still there */
	hostfs_close(h2);
	hostfs_close(root);
	CHECKEQ(hostfs_export_remove(0), 0);
	o.sealed = 0;
	CHECKEQ(hostfs_export_add(0, dir, &o), 0);
	CHECKEQ(hostfs_root(0, &root), 0);

	/* a record that cannot be read is an error, not "no record": one descriptor is left, for the link, none for the store */
	struct rlimit rl, rl0;
	int top = dup(0);
	close(top);
	CHECKEQ(getrlimit(RLIMIT_NOFILE, &rl0), 0);
	rl = rl0;
	rl.rlim_cur = (rlim_t)top + 1;
	CHECKEQ(setrlimit(RLIMIT_NOFILE, &rl), 0);
	int64_t lr = hostfs_lookup(root, "l1", 0, &h, &a);
	CHECKEQ(setrlimit(RLIMIT_NOFILE, &rl0), 0);
	CHECKEQ(lr, -D_EMFILE);
	CHECKEQ(look(root, "l1").uid, 501);
	printf("test_linkmeta%s: %d checks, %d failures\n", argc > 2 ? " (overlay)" : "", checks, fails);
	return fails ? 1 : 0;
}
