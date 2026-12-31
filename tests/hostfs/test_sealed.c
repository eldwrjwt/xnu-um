/* test_sealed.c DIR (run by sealed.sh): readdirplusx on a sealed export against lookup, entry by entry, with every kind of metadata.
 * tests/hostfs lists only unsealed exports with readdirplusx, so it never takes the fast listing path; this does. */
#define _GNU_SOURCE
#include <errno.h>
#include <inttypes.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/xattr.h>
#include <unistd.h>
#include "hostfs.h"
#include "hostfs_darwin.h"
static int fails, checks;
#define CHECKEQ(a, b) do { long long _a = (long long)(a), _b = (long long)(b); checks++; \
	if (_a != _b) { fails++; printf("FAIL line %d: %s == %lld, want %lld\n", __LINE__, #a, _a, _b); } } while (0)
static uint64_t hs = 1469598103934665603ull;
static void mix(const void *p, size_t n) { for (const unsigned char *c = p; n--; c++) hs = (hs ^ *c) * 1099511628211ull; }
static um_hfd_t mk(um_hfd_t d, const char *n, uint32_t mode, uint32_t t, const char *l)
{ um_hfd_t h = -1; struct um_hfs_attr a; CHECKEQ(hostfs_create(d, n, mode, t, l, &h, &a), 0); return h; }
static um_hfd_t lk(um_hfd_t d, const char *n)
{ um_hfd_t h = -1; struct um_hfs_attr a; CHECKEQ(hostfs_lookup(d, n, 0, &h, &a), 0); return h; }

/* lists d; each record must equal lookup's attributes and what listxattr/getxattr say */
static int list(um_hfd_t d, size_t bl)
{
	static char buf[65536]; uint64_t c = 0; int64_t r; int n = 0;
	while ((r = hostfs_readdirplusx(d, &c, buf, bl)) > 0)
		for (int64_t off = 0; off < r;) {
			struct um_hfs_direntplusx *p = (void *)(buf + off); um_hfd_t h; struct um_hfs_attr la;
			char fi[64], nm[4096]; static const char z[32]; uint32_t want = 0; int64_t x;
			off += p->reclen;
			if (!strcmp(p->name, ".") || !strcmp(p->name, "..")) { CHECKEQ(p->attr_err, -D_EINVAL); CHECKEQ(p->xflags, 0); continue; }
			n++;
			CHECKEQ(strlen(p->name), p->namelen); CHECKEQ(p->attr_err, 0);
			CHECKEQ(hostfs_lookup(d, p->name, 0, &h, &la), 0);
			CHECKEQ(memcmp(&la, &p->attr, sizeof la), 0); CHECKEQ(p->ino, la.ino); CHECKEQ(p->type, (la.mode & D_S_IFMT) >> 12);
			x = hostfs_listxattr(h, nm, sizeof nm); if (x > 0) want |= UM_HFS_X_ANY;
			x = hostfs_getxattr(h, "com.apple.FinderInfo", fi, sizeof fi); if (x == 32) want |= UM_HFS_X_FINDERINFO;
			CHECKEQ(memcmp(p->finderinfo, x == 32 ? fi : z, 32), 0);
			x = hostfs_getxattr(h, "com.apple.ResourceFork", NULL, 0); if (x >= 0) want |= UM_HFS_X_RSRC;
			CHECKEQ(p->rsrc_length, x > 0 ? x : 0); CHECKEQ(p->xflags, want);
			hostfs_close(h);
			mix(p->name, p->namelen); mix(&p->attr.mode, sizeof p->attr.mode); mix(&p->attr.size, sizeof p->attr.size);
			mix(&p->xflags, sizeof p->xflags); mix(&p->rsrc_length, sizeof p->rsrc_length);
		}
	CHECKEQ(r, 0);
	return n;
}

int main(int c, char **v)
{
	char exp[4096], p[4600], fi[32], big[2048], nm[256]; struct hostfs_export_opts o; um_hfd_t root, d, w, x; struct um_hfs_attr b;
	if (c < 2) return 2;
	snprintf(exp, sizeof exp, "%s/sealXXXXXX", v[1]); if (!mkdtemp(exp)) return 2;
	memset(big, 'r', sizeof big); for (int i = 0; i < 32; i++) fi[i] = (char)(i + 1);
	memset(&o, 0, sizeof o); CHECKEQ(hostfs_export_add(0, exp, &o), 0); CHECKEQ(hostfs_root(0, &root), 0);
	d = mk(root, "d", 0755, D_VDIR, NULL); w = mk(root, "w", 0755, D_VDIR, NULL);
	for (int i = 0; i < 300; i++) { snprintf(nm, sizeof nm, "plain%03d", i); x = mk(d, nm, 0644, D_VREG, NULL); hostfs_write(x, 0, big, (uint32_t)i); hostfs_close(x); }
	x = mk(d, "fi", 0644, D_VREG, NULL); CHECKEQ(hostfs_setxattr(x, "com.apple.FinderInfo", fi, 32, 0), 0); hostfs_close(x);
	x = mk(d, "rsrc", 0644, D_VREG, NULL); CHECKEQ(hostfs_setxattr(x, "com.apple.ResourceFork", big, sizeof big, 0), 0); hostfs_close(x);
	x = mk(d, "other", 0644, D_VREG, NULL); CHECKEQ(hostfs_setxattr(x, "com.apple.quarantine", "q", 1, 0), 0); hostfs_close(x);
	x = mk(d, "dirx", 0755, D_VDIR, NULL); CHECKEQ(hostfs_setxattr(x, "com.apple.FinderInfo", fi, 32, 0), 0); hostfs_close(x);
	hostfs_close(mk(d, "dir", 0755, D_VDIR, NULL)); hostfs_close(mk(d, "lnk", 0777, D_VLNK, "fi")); hostfs_close(mk(d, "dangling", 0777, D_VLNK, "../../nowhere"));
	hostfs_close(mk(d, "-dash", 0644, D_VREG, NULL)); hostfs_close(mk(d, " sp\tace\n", 0644, D_VREG, NULL)); hostfs_close(mk(d, ".hidden", 0600, D_VREG, NULL));
	hostfs_close(mk(d, "caf\xc3\xa9", 0644, D_VREG, NULL)); memset(nm, 'L', 255); nm[255] = 0; hostfs_close(mk(d, nm, 0644, D_VREG, NULL));
	x = mk(d, "suid", 0644, D_VREG, NULL); memset(&b, 0, sizeof b); b.mode = 04755; b.uid = 0; b.gid = 20; b.flags = D_UF_HIDDEN | D_SF_RESTRICTED;
	b.btime_ns = 1000000000LL * 1234567; b.mtime_ns = 1000000000LL * 2345678 + 5;
	CHECKEQ(hostfs_setattr(x, &b, UM_HFS_SET_MODE | UM_HFS_SET_UID | UM_HFS_SET_GID | UM_HFS_SET_FLAGS | UM_HFS_SET_BTIME | UM_HFS_SET_MTIME), 0); hostfs_close(x);
	hostfs_close(mk(w, "a", 0644, D_VREG, NULL));
	snprintf(p, sizeof p, "%s/d/fifo", exp); CHECKEQ(mkfifo(p, 0644), 0);
	snprintf(p, sizeof p, "%s/d/plain000", exp); snprintf(nm, sizeof nm, "%s", "hard"); { char q[4600]; snprintf(q, sizeof q, "%s/d/hard", exp); CHECKEQ(link(p, q), 0); }
	snprintf(p, sizeof p, "%s/w", exp); CHECKEQ(setxattr(p, "user.xnu-um.rw", "1", 1, 0), 0);
	hostfs_close(d); hostfs_close(w); hostfs_close(root); CHECKEQ(hostfs_export_remove(0), 0);
	for (int ci = 0; ci < 2; ci++) {
		memset(&o, 0, sizeof o); o.sealed = 1; o.case_insensitive = ci; CHECKEQ(hostfs_export_add(1, exp, &o), 0); CHECKEQ(hostfs_root(1, &root), 0);
		d = lk(root, "d"); w = lk(root, "w");
		CHECKEQ(list(d, 65536), 315); CHECKEQ(list(d, 600), 315); CHECKEQ(list(w, 4096), ci ? 3 : 1);
		/* a file made after the first listing in the writable part shows up at once */
		hostfs_close(mk(w, ci ? "c" : "b", 0644, D_VREG, NULL)); hostfs_close(mk(w, ci ? "e" : "f", 0644, D_VREG, NULL)); CHECKEQ(list(w, 4096), ci ? 5 : 3);
		hostfs_close(d); hostfs_close(w); hostfs_close(root); CHECKEQ(hostfs_export_remove(1), 0);
	}
	printf("sealtest: %d checks, %d failures, hash %016" PRIx64 "\n", checks, fails, hs);
	return fails != 0;
}
