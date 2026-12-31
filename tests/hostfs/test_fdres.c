/*
 * test_fdres DIR: the hostfs fd reserve (rdp/patch-res.py). Unprivileged.
 *  1. exact count: lookups (hits, misses, dirhint on files and dirs), reads (P-FD2: the read fd replaces the
 *     O_PATH fd), listings, creates (the create fd only), write upgrades (one fd again after the op) and closes;
 *     after every phase (fds of this process) - hostfs_handle_fds() is unchanged, and after closing everything both are back where they started.
 *  2. reserve: soft limit 5000 -> cap 5000 - 4096 = 904; lookups succeed until hostfs holds exactly 904 handle fds,
 *     then fail with ENFILE (a read on a handle without iofd too); meanwhile this process still opens 1000 fds; no held
 *     handle lost its fd; closing 100 handles lets 100 lookups through; the old limit back lets the rest through.
 *  3. a hard limit of 20000: hostfs_export_add prints the warning line (checked in the log).
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <unistd.h>

#include "hostfs.h"
#include "hostfs_darwin.h"
#include "hostfs_internal.h"

#ifdef UM_HFS_LOOKUP_DIRHINT
#define DX 0            /* a hinted directory lists through its handle fd */
#else
#define UM_HFS_LOOKUP_DIRHINT 0u
#define DX 1            /* no hint in this hostops.h: the directory gets a listing fd */
#endif

#ifdef FDRES_IP_STUB
int um_ip_on;   /* fast tree: hostfs.c includes user/fast/inproc.h; the in-process mode is off here */
#endif

static int checks, fails;
#define CHECK(c) do { checks++; if (!(c)) { fails++; fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)
#define CHECKEQ(a, b) do { long long _a = (long long)(a), _b = (long long)(b); checks++; if (_a != _b) { fails++; \
	fprintf(stderr, "FAIL %s:%d: %s = %lld, want %lld\n", __FILE__, __LINE__, #a, _a, _b); } } while (0)

#define NF 3000
static um_hfd_t held[NF + 16];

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
		if (de->d_name[0] != '.') {
			n++;
		}
	}
	closedir(d);
	return n - 1;   /* the DIR's own fd */
}

static int64_t
lk(um_hfd_t dir, const char *name, uint32_t fl, um_hfd_t *h)
{
	struct um_hfs_attr a;
	return hostfs_lookup(dir, name, fl, h, &a);
}

int
main(int argc, char **argv)
{
	char base[2048], e[2100], p[2200], buf[4096];
	struct hostfs_export_opts o;
	struct rlimit rl0, rl;
	um_hfd_t root, d, nf[50];
	long other, n0;
	int64_t h0;
	int nheld = 0, i, ok;
	if (argc < 2) {
		fprintf(stderr, "usage: test_fdres DIR\n");
		return 64;
	}
	snprintf(base, sizeof(base), "%s/fdres-%d", argv[1], (int)getpid());
	snprintf(e, sizeof(e), "%s/exp", base);
	CHECK(mkdir(base, 0755) == 0);
	CHECK(mkdir(e, 0755) == 0);
	for (i = 0; i < NF; i++) {
		int fd;
		snprintf(p, sizeof(p), "%s/f%04d", e, i);
		fd = open(p, O_CREAT | O_WRONLY, 0644);
		CHECK(fd >= 0 && write(fd, "x", 1) == 1);
		close(fd);
	}
	snprintf(p, sizeof(p), "%s/d", e);
	CHECK(mkdir(p, 0755) == 0);
	memset(&o, 0, sizeof(o));
	CHECKEQ(hostfs_export_add(13, e, &o), 0);
	CHECK(getrlimit(RLIMIT_NOFILE, &rl0) == 0);
	CHECKEQ(hostfs_root(13, &root), 0);
	n0 = nfds();
	h0 = hostfs_handle_fds();
	CHECKEQ(h0, 1);
	other = n0 - h0;
	printf("test_fdres: start: process fds %ld, handle fds %lld, limit %llu/%llu\n", n0, (long long)h0,
	    (unsigned long long)rl0.rlim_cur, (unsigned long long)rl0.rlim_max);

	/* 1. exact count */
	for (i = 0; i < 500; i++) {
		snprintf(p, sizeof(p), "f%04d", i);
		CHECKEQ(lk(root, p, i & 1 ? UM_HFS_LOOKUP_DIRHINT : 0, &held[nheld]), 0);   /* hint on a file: falls through */
		nheld++;
	}
	for (i = 0; i < 200; i++) {
		um_hfd_t x;
		snprintf(p, sizeof(p), "missing%d", i);
		CHECKEQ(lk(root, p, i & 1 ? UM_HFS_LOOKUP_DIRHINT : 0, &x), -D_ENOENT);
	}
	CHECKEQ(nfds() - hostfs_handle_fds(), other);
	CHECKEQ(hostfs_handle_fds(), 1 + 500);
	for (i = 0; i < 100; i++) {
		CHECKEQ(hostfs_read(held[i], 0, buf, sizeof(buf)), 1);
	}
	CHECKEQ(hostfs_handle_fds(), 1 + 500);            /* P-FD2: the read fd replaced the O_PATH one */
	CHECKEQ(lk(root, "d", UM_HFS_LOOKUP_DIRHINT, &d), 0);    /* hinted: one fd, the listing uses it */
	{
		uint64_t ck = 0;
		CHECK(hostfs_readdir(d, &ck, buf, sizeof(buf)) >= 0);
		ck = 0;
		CHECK(hostfs_readdir(root, &ck, buf, sizeof(buf)) > 0);   /* root's iofd */
	}
	CHECKEQ(hostfs_handle_fds(), 1 + 500 + 1 + 1 + DX);
	CHECKEQ(nfds() - hostfs_handle_fds(), other);
	for (i = 0; i < 50; i++) {
		struct um_hfs_attr a;
		snprintf(p, sizeof(p), "n%02d", i);
		CHECKEQ(hostfs_create(d, p, 0644, 1, NULL, &nf[i], &a), 0);   /* P-FD2: the create fd only, no dup */
		CHECKEQ(hostfs_write(nf[i], 0, "y", 1), 1);
	}
	CHECKEQ(hostfs_handle_fds(), 1 + 500 + 1 + 1 + DX + 50);
	for (i = 100; i < 110; i++) {
		CHECKEQ(hostfs_write(held[i], 1, "z", 1), 1);   /* no iofd yet: rw open, then it replaces the O_PATH fd */
	}
	for (i = 0; i < 10; i++) {
		CHECKEQ(hostfs_write(held[i], 1, "z", 1), 1);   /* read fd handle: rw open, then it replaces the read fd */
	}
	CHECKEQ(hostfs_handle_fds(), 1 + 500 + 1 + 1 + DX + 50);
	CHECKEQ(nfds() - hostfs_handle_fds(), other);
	for (i = 0; i < 50; i++) {
		hostfs_close(nf[i]);
		snprintf(p, sizeof(p), "n%02d", i);
		CHECKEQ(hostfs_remove(d, p, 0), 0);
	}
	hostfs_close(d);
	for (i = 0; i < nheld; i++) {
		hostfs_close(held[i]);
	}
	nheld = 0;
	CHECKEQ(hostfs_handle_fds(), 2);         /* root + its listing fd */
	CHECKEQ(nfds() - hostfs_handle_fds(), other);
	printf("test_fdres: exact: after 1 phase of %d checks, process fds %ld, handle fds %lld\n", checks, nfds(),
	    (long long)hostfs_handle_fds());

	/* 2. reserve */
	if (rl0.rlim_max < 5000 || nfds() > 300) {
		printf("test_fdres: SKIP reserve (hard limit %llu, fds %ld)\n", (unsigned long long)rl0.rlim_max, nfds());
	} else {
		uint64_t r0 = hostfs_fd_refusals();
		int fds[1000], got = 0;
		int64_t rc = 0;
		rl = rl0;
		rl.rlim_cur = 5000;
		CHECK(setrlimit(RLIMIT_NOFILE, &rl) == 0);
		for (i = 0; i < NF; i++) {
			snprintf(p, sizeof(p), "f%04d", i);
			rc = lk(root, p, 0, &held[nheld]);
			if (rc != 0) {
				break;
			}
			nheld++;
		}
		CHECKEQ(rc, -D_ENFILE);
		CHECKEQ(hostfs_handle_fds(), 904);
		CHECKEQ(hostfs_fd_refusals(), r0 + 1);
		CHECKEQ(nfds() - hostfs_handle_fds(), other);
		printf("test_fdres: reserve: %d handles then ENFILE at %lld handle fds, process fds %ld\n", nheld,
		    (long long)hostfs_handle_fds(), nfds());
		CHECKEQ(hostfs_read(held[0], 0, buf, sizeof(buf)), -D_ENFILE);   /* no iofd yet: refused too */
		CHECKEQ(lk(root, "d", UM_HFS_LOOKUP_DIRHINT, &d), -D_ENFILE);
		for (i = 0; i < 1000; i++) {
			fds[i] = open("/dev/null", O_RDONLY | O_CLOEXEC);
			got += fds[i] >= 0;
		}
		CHECKEQ(got, 1000);                    /* the rest of the process still opens fds */
		for (i = 0; i < 1000; i++) {
			if (fds[i] >= 0) {
				close(fds[i]);
			}
		}
		ok = 0;
		for (i = 0; i < nheld; i++) {
			struct um_hfs_attr a;
			ok += hostfs_getattr(held[i], &a) == 0;   /* nothing held was closed */
		}
		CHECKEQ(ok, nheld);
		CHECKEQ(hostfs_handle_fds(), 904);
		for (i = 0; i < 100; i++) {
			hostfs_close(held[--nheld]);
		}
		CHECKEQ(hostfs_handle_fds(), 804);
		for (i = 0; i < 100; i++) {
			snprintf(p, sizeof(p), "f%04d", nheld);    /* held[k] is file k throughout */
			CHECKEQ(lk(root, p, 0, &held[nheld]), 0);
			nheld++;
		}
		CHECKEQ(lk(root, "d", 0, &d), -D_ENFILE);
		CHECK(setrlimit(RLIMIT_NOFILE, &rl0) == 0);
		for (i = nheld; i < NF; i++) {
			snprintf(p, sizeof(p), "f%04d", i);
			CHECKEQ(lk(root, p, 0, &held[nheld]), 0);   /* the first refusal re-reads the limit */
			nheld++;
		}
		CHECKEQ(nheld, NF);
		CHECKEQ(hostfs_handle_fds(), 2 + NF);
		CHECKEQ(nfds() - hostfs_handle_fds(), other);
		for (i = 0; i < nheld; i++) {
			hostfs_close(held[i]);
		}
		nheld = 0;
		CHECKEQ(hostfs_handle_fds(), 2);
		printf("test_fdres: recovered: %d handles held at once after the limit came back, refusals %llu\n", NF,
		    (unsigned long long)(hostfs_fd_refusals() - r0));
	}
	hostfs_close(root);
	CHECKEQ(hostfs_handle_fds(), 0);
	CHECKEQ(nfds(), n0 - 1);
	CHECKEQ(hostfs_export_remove(13), 0);

	/* 3. the start-up line for a low hard limit (irreversible for this process: last) */
	rl.rlim_cur = rl.rlim_max = 20000;
	if (rl0.rlim_max >= 20000 && setrlimit(RLIMIT_NOFILE, &rl) == 0) {
		fprintf(stderr, "test_fdres: expect one warning line now\n");
		CHECKEQ(hostfs_export_add(14, e, &o), 0);
		CHECKEQ(hostfs_export_remove(14), 0);
	}
	printf("test_fdres: %s: %d checks, %d failed\n", base, checks, fails);
	return fails != 0;
}
