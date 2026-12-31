/*
 * Unit tests for hostfs pure logic (errno map, meta record, mode composition, case folding).
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#define _GNU_SOURCE
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>

#include "hostfs_darwin.h"
#include "hostfs_internal.h"

static int fails, checks;
#define CHECK(c) do { checks++; if (!(c)) { fails++; fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

static int
fold_eq(const char *a, const char *b)
{
	char fa[512], fb[512];
	size_t la = hostfs_fold(a, strlen(a), fa, sizeof(fa));
	size_t lb = hostfs_fold(b, strlen(b), fb, sizeof(fb));
	return la == lb && memcmp(fa, fb, la) == 0;
}

int
main(void)
{
	struct hostfs_meta m, d;
	char buf[256];
	int n;

	/* errno */
	CHECK(hostfs_errno_l2d(ENOENT) == D_ENOENT);
	CHECK(hostfs_errno_l2d(EAGAIN) == 35);
	CHECK(hostfs_errno_l2d(ENOTEMPTY) == 66);
	CHECK(hostfs_errno_l2d(ENAMETOOLONG) == 63);
	CHECK(hostfs_errno_l2d(ELOOP) == 62);
	CHECK(hostfs_errno_l2d(ENODATA) == D_ENOATTR);
	CHECK(hostfs_errno_l2d(EOPNOTSUPP) == D_ENOTSUP);
	CHECK(hostfs_errno_l2d(ENOSYS) == 78);
	CHECK(hostfs_errno_l2d(EDQUOT) == 69);
	CHECK(hostfs_errno_l2d(ESTALE) == 70);
	CHECK(hostfs_errno_l2d(EOVERFLOW) == 84);
	CHECK(hostfs_errno_l2d(EDEADLK) == 11);
	CHECK(hostfs_errno_l2d(ERANGE) == 34);
	CHECK(hostfs_errno_l2d(9999) == D_EIO);

	/* meta round trip */
	memset(&m, 0, sizeof(m));
	m.have = HM_MODE | HM_UID | HM_GID | HM_FLAGS | HM_RDEV | HM_BTIME;
	m.mode = D_S_IFREG | 04755;
	m.uid = 0;
	m.gid = 80;
	m.flags = D_SF_RESTRICTED | D_UF_HIDDEN;
	m.rdev = 0x10000003;
	m.btime_ns = -5;
	n = hostfs_meta_encode(&m, buf, sizeof(buf));
	CHECK(n > 0);
	CHECK(strcmp(buf, "v1 mode=0104755 uid=0 gid=80 flags=0x88000 rdev=0x10000003 btime=-5") == 0);
	CHECK(hostfs_meta_decode(buf, (size_t)n, &d) == 0);
	CHECK(d.have == m.have && d.mode == m.mode && d.uid == 0 && d.gid == 80 && d.flags == m.flags &&
	    d.rdev == m.rdev && d.btime_ns == -5);
	CHECK(hostfs_meta_encode(&m, buf, 10) == -1);
	CHECK(hostfs_meta_decode("v1", 2, &d) == 0 && d.have == 0);
	CHECK(hostfs_meta_decode("v1 uid=501 future=xyz\n", 22, &d) == 0 && d.have == HM_UID && d.uid == 501);
	CHECK(hostfs_meta_decode("v2 uid=1", 8, &d) == -1);
	CHECK(hostfs_meta_decode("v1 uid=-1", 9, &d) == -1);
	CHECK(hostfs_meta_decode("v1 uid", 6, &d) == -1);
	CHECK(hostfs_meta_decode("v1 mode=01000000", 16, &d) == -1);
	CHECK(hostfs_meta_decode("v1 uid=4294967296", 17, &d) == -1);

	/* mode composition */
	memset(&m, 0, sizeof(m));
	CHECK(hostfs_compose_mode(S_IFREG | 0644, &m) == (D_S_IFREG | 0644));
	m.have = HM_MODE;
	m.mode = D_S_IFCHR | 0620;
	CHECK(hostfs_compose_mode(S_IFREG | 0600, &m) == (D_S_IFCHR | 0620));
	CHECK(hostfs_compose_mode(S_IFDIR | 0700, &m) == (D_S_IFDIR | 0620));   /* host type wins for dirs */
	m.mode = D_S_IFREG | 06755;
	CHECK(hostfs_compose_mode(S_IFREG | 0755, &m) == (D_S_IFREG | 06755));
	CHECK(hostfs_host_perms(04755, 0) == 0755);
	CHECK(hostfs_host_perms(01000, 1) == 0700);
	CHECK(hostfs_host_perms(0444, 0) == 0644);
	CHECK(hostfs_mode_to_dtype(D_S_IFLNK | 0755) == D_DT_LNK);
	CHECK(hostfs_vtype_to_ifmt(D_VFIFO) == D_S_IFIFO);
	CHECK(hostfs_vtype_to_ifmt(99) == 0);

	/* names */
	CHECK(hostfs_name_ok("a"));
	CHECK(!hostfs_name_ok(""));
	CHECK(!hostfs_name_ok("a/b"));
	memset(buf, 'x', 255);
	buf[255] = 0;
	CHECK(hostfs_name_ok(buf));
	{
		char big[300];
		memset(big, 'x', 299);
		big[299] = 0;
		CHECK(!hostfs_name_ok(big));
	}

	/* folding */
	CHECK(fold_eq("Hello.TXT", "hello.txt"));
	CHECK(!fold_eq("hello", "hellp"));
	CHECK(fold_eq("\xC3\x84" "BC", "\xC3\xA4" "bc"));              /* Ä / ä */
	CHECK(fold_eq("\xC5\x81\xC3\xB3" "dz", "\xC5\x82\xC3\x93" "DZ")); /* Ł ó / ł Ó */
	CHECK(fold_eq("\xCE\xA3\xCE\xBF\xCF\x82", "\xCF\x83\xCE\x9F\xCE\xA3")); /* Σος / σΟΣ */
	CHECK(fold_eq("\xD0\x9C\xD0\xBE\xD1\x81\xD0\xBA\xD0\xB2\xD0\xB0", "\xD0\xBC\xD0\x9E\xD0\xA1\xD0\x9A\xD0\x92\xD0\x90")); /* Москва */
	CHECK(fold_eq("\xD0\x81", "\xD1\x91"));                           /* Ё / ё */
	CHECK(fold_eq("\xEF\xBC\xA1", "\xEF\xBD\x81"));                   /* fullwidth A / a */
	CHECK(fold_eq("\xC3\x9F", "\xC3\x9F"));
	CHECK(!fold_eq("\xC3\x9F", "ss"));                                /* simple folding only */
	CHECK(!fold_eq("\xFF" "A", "\xFF" "B"));
	CHECK(fold_eq("\xFF" "A", "\xFF" "a"));
	CHECK(!fold_eq("\xC3", "\xC3\xA4"));                              /* truncated sequence */
	{
		char out[4];
		CHECK(hostfs_fold("abcdef", 6, out, sizeof(out)) == (size_t)-1);
	}

	printf("test_pure: %d checks, %d failures\n", checks, fails);
	return fails ? 1 : 0;
}
