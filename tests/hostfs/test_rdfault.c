/*
 * test_rdfault DIR: hostfs_read when the host read fails after some bytes (built with -DHOSTFS_TEST_FAULT, which
 * only this test defines). Callers (VNOP_STRATEGY, direct reads) zero-fill a short count as end of file, so:
 *  1. an error after partial data fails the call (-D_EIO), it is never a short count;
 *  2. an error at the first byte fails it too; a read wholly before the fault offset succeeds with the right bytes;
 *  3. a real end of file is still a short count with the right bytes (no false error), also with the hook armed
 *     beyond end of file, and a read at or past end of file returns 0;
 *  4. the handle still reads everything once the fault is gone; reads across the 1 GiB chunk step are not needed
 *     (the error path is the same per chunk);
 *  5. a buffer read as VNOP_STRATEGY reads it (strat_read: one hostfs_read per run, as umhfs_strategy_phys does per
 *     physically contiguous run; an error fails the buffer, a short count zero-fills the run's tail): a fault in the
 *     LAST run fails the buffer (the old code zero-filled it and reported success, as no later run failed), with one
 *     run (the mapped path), 16 KiB runs and page runs; a fault in a middle run fails it too; a real end of file in
 *     the last run still zero-fills the tail and succeeds, with the bytes before it right.
 * Unprivileged.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "hostfs.h"
#include "hostfs_darwin.h"
#include "hostfs_internal.h"

#ifndef HOSTFS_TEST_FAULT
#error "test_rdfault needs -DHOSTFS_TEST_FAULT"
#endif

#ifdef HOSTFS_IP_STUB
int um_ip_on;   /* fast tree: hostfs.c includes user/fast/inproc.h; the in-process mode is off here */
#endif

extern int64_t hostfs_test_rdfail_off;
extern int64_t hostfs_test_rdfail_size;
extern int hostfs_test_rdfail_errno;

static int checks, fails;
#define CHECK(c) do { checks++; if (!(c)) { fails++; fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)
#define CHECKEQ(a, b) do { long long _a = (long long)(a), _b = (long long)(b); checks++; if (_a != _b) { fails++; \
	fprintf(stderr, "FAIL %s:%d: %s = %lld, want %lld\n", __FILE__, __LINE__, #a, _a, _b); } } while (0)

#define BIG (256 * 1024)        /* file "big": BIG bytes */
#define SMALL 10000             /* file "small": SMALL bytes */

static unsigned char
pat(uint64_t o)
{
	return (unsigned char)((o * 131u + (o >> 9) * 7u + 1u) & 0xff);
}

static int
same(const unsigned char *b, uint64_t off, uint64_t n)
{
	for (uint64_t i = 0; i < n; i++) {
		if (b[i] != pat(off + i)) {
			return 0;
		}
	}
	return 1;
}

/* the read branch of umhfs_strategy_run (drivers/UMHostFS/umhostfs_vnops.c), once per run of RUN bytes as
   umhfs_strategy_phys calls it per physically contiguous run: 0 or the (Darwin) errno of the buffer */
static int
strat_read(um_hfd_t h, uint64_t off, unsigned char *b, uint32_t count, uint32_t run)
{
	for (uint32_t done = 0; done < count; done += run) {
		uint32_t n = count - done < run ? count - done : run;
		int64_t r = hostfs_read(h, off + done, b + done, n);
		if (r < 0) {
			return (int)-r;
		}
		if ((uint64_t)r < n) {
			memset(b + done + r, 0, n - (uint32_t)r);   /* hole / beyond host EOF */
		}
	}
	return 0;
}

static int
allzero(const unsigned char *b, uint64_t n)
{
	for (uint64_t i = 0; i < n; i++) {
		if (b[i] != 0) {
			return 0;
		}
	}
	return 1;
}

static void
mkfile(const char *p, uint64_t n)
{
	unsigned char *b = malloc(n);
	int fd = open(p, O_CREAT | O_TRUNC | O_WRONLY, 0644);
	CHECK(b != NULL && fd >= 0);
	if (b == NULL || fd < 0) {
		exit(1);
	}
	for (uint64_t i = 0; i < n; i++) {
		b[i] = pat(i);
	}
	CHECKEQ(write(fd, b, n), (long long)n);
	close(fd);
	free(b);
}

int
main(int argc, char **argv)
{
	char base[2048], e[2100], p[2200];
	struct hostfs_export_opts o;
	struct um_hfs_attr a;
	um_hfd_t root, big, small;
	unsigned char *buf;
	if (argc < 2) {
		fprintf(stderr, "usage: test_rdfault DIR\n");
		return 64;
	}
	buf = malloc(2 * BIG);
	if (buf == NULL) {
		return 1;
	}
	snprintf(base, sizeof(base), "%s/rdfault-%d", argv[1], (int)getpid());
	snprintf(e, sizeof(e), "%s/exp", base);
	CHECK(mkdir(base, 0755) == 0);
	CHECK(mkdir(e, 0755) == 0);
	snprintf(p, sizeof(p), "%s/big", e);
	mkfile(p, BIG);
	snprintf(p, sizeof(p), "%s/small", e);
	mkfile(p, SMALL);
	memset(&o, 0, sizeof(o));
	CHECKEQ(hostfs_export_add(13, e, &o), 0);
	CHECKEQ(hostfs_root(13, &root), 0);
	CHECKEQ(hostfs_lookup(root, "big", 0, &big, &a), 0);
	CHECKEQ(hostfs_lookup(root, "small", 0, &small, &a), 0);

	/* the hook off: whole reads */
	hostfs_test_rdfail_off = -1;
	memset(buf, 0, BIG);
	CHECKEQ(hostfs_read(big, 0, buf, BIG), BIG);
	CHECK(same(buf, 0, BIG));

	/* 1. error after partial data, at several split points (a page, mid page, one byte in, one byte short) */
	{
		static const int64_t at[] = { 4096, 16384, 5000, 1, BIG - 1 };
		static const int ers[] = { EIO, EIO, EIO, EIO, ESTALE };
		static const int64_t dw[] = { -D_EIO, -D_EIO, -D_EIO, -D_EIO, -D_ESTALE };
		for (unsigned i = 0; i < sizeof(at) / sizeof(at[0]); i++) {
			int64_t r;
			hostfs_test_rdfail_off = at[i];
			hostfs_test_rdfail_errno = ers[i];
			memset(buf, 0xee, BIG);
			r = hostfs_read(big, 0, buf, BIG);
			if (r >= 0) {
				fprintf(stderr, "test_rdfault: error at %lld after %lld bytes came back as count %lld\n",
				    (long long)at[i], (long long)at[i], (long long)r);
			}
			CHECKEQ(r, dw[i]);
			/* also from an offset before the fault, ending after it */
			r = hostfs_read(big, (uint64_t)(at[i] > 1 ? at[i] - 1 : 0), buf, 4096);
			CHECKEQ(r, dw[i]);
		}
	}

	/* 2. error at the first byte; a read wholly before the fault offset is fine */
	hostfs_test_rdfail_off = 16384;
	hostfs_test_rdfail_errno = EIO;
	CHECKEQ(hostfs_read(big, 16384, buf, 4096), -D_EIO);
	CHECKEQ(hostfs_read(big, 20000, buf, 100), -D_EIO);
	memset(buf, 0, 16384);
	CHECKEQ(hostfs_read(big, 0, buf, 16384), 16384);
	CHECK(same(buf, 0, 16384));
	CHECKEQ(hostfs_read(big, 8192, buf, 4096), 4096);
	CHECK(same(buf, 8192, 4096));

	/* 3. real end of file: short count with the right bytes, with the hook off and armed beyond end of file */
	for (int armed = 0; armed < 2; armed++) {
		hostfs_test_rdfail_off = armed ? (int64_t)SMALL + 4096 : -1;
		memset(buf, 0xee, 2 * BIG);
		CHECKEQ(hostfs_read(small, 0, buf, BIG), SMALL);
		CHECK(same(buf, 0, SMALL));
		CHECKEQ(hostfs_read(small, 8192, buf, 4096), SMALL - 8192);
		CHECK(same(buf, 8192, SMALL - 8192));
		CHECKEQ(hostfs_read(small, SMALL, buf, 4096), 0);
		if (!armed) {   /* armed, the hook fails every pread from its offset on, also past end of file */
			CHECKEQ(hostfs_read(small, SMALL + 100000, buf, 4096), 0);
			CHECKEQ(hostfs_read(big, BIG - 100, buf, 4096), 100);
			CHECK(same(buf, BIG - 100, 100));
		}
	}
	/* at the end of file: an error where pread would have returned 0 is still an error; one byte further the
	   pread at SMALL runs (clamped to 1 byte) and returns 0, a real end of file */
	hostfs_test_rdfail_off = SMALL;
	CHECKEQ(hostfs_read(small, 0, buf, BIG), -D_EIO);
	hostfs_test_rdfail_off = SMALL + 1;
	CHECKEQ(hostfs_read(small, 0, buf, BIG), SMALL);

	/* the guest test's form: only files of one size fail (the hook's fstat check) */
	hostfs_test_rdfail_size = SMALL;
	hostfs_test_rdfail_off = 5000;
	CHECKEQ(hostfs_read(small, 0, buf, BIG), -D_EIO);
	CHECKEQ(hostfs_read(small, 0, buf, 4096), 4096);
	CHECK(same(buf, 0, 4096));
	memset(buf, 0, BIG);
	CHECKEQ(hostfs_read(big, 0, buf, BIG), BIG);   /* another size: untouched */
	CHECK(same(buf, 0, BIG));
	hostfs_test_rdfail_size = -1;

	/* 5. a 64 KiB buffer at 128 KiB read in runs, as VNOP_STRATEGY does */
	hostfs_test_rdfail_errno = EIO;
	{
		static const uint32_t runs[] = { 65536, 16384, 4096 };   /* mapped path: one run; physmap: per run */
		for (unsigned i = 0; i < sizeof(runs) / sizeof(runs[0]); i++) {
			int e;
			hostfs_test_rdfail_off = 131072 + 65536 - 100;    /* inside the last run, no run after it */
			memset(buf, 0xee, 65536);
			e = strat_read(big, 131072, buf, 65536, runs[i]);
			if (e == 0) {
				fprintf(stderr, "test_rdfault: runs of %u: fault in the last run, buffer reported fine (%s)\n",
				    runs[i], allzero(buf + 65536 - 100, 100) ? "zeros as data" : "?");
			}
			CHECKEQ(e, D_EIO);
			hostfs_test_rdfail_off = 131072 + 20000;          /* a middle run (or the only one) */
			CHECKEQ(strat_read(big, 131072, buf, 65536, runs[i]), D_EIO);
		}
	}
	/* a real end of file in the last run: tail zero-filled, success; also with the hook armed beyond end of file */
	for (int armed = 0; armed < 2; armed++) {
		static const uint32_t runs[] = { 16384, 4096 };
		for (unsigned i = 0; i < sizeof(runs) / sizeof(runs[0]); i++) {
			hostfs_test_rdfail_off = armed ? (int64_t)SMALL + 4096 : -1;
			memset(buf, 0xee, 16384);
			CHECKEQ(strat_read(small, 0, buf, 16384, runs[i]), 0);
			CHECK(same(buf, 0, SMALL));
			CHECK(allzero(buf + SMALL, 16384 - SMALL));
		}
	}

	/* 4. fault gone: everything reads again through the same handle */
	hostfs_test_rdfail_off = -1;
	memset(buf, 0, BIG);
	CHECKEQ(hostfs_read(big, 0, buf, BIG), BIG);
	CHECK(same(buf, 0, BIG));
	CHECKEQ(hostfs_write(small, SMALL, "z", 1), 1);
	CHECKEQ(hostfs_read(small, SMALL, buf, 10), 1);
	CHECK(buf[0] == 'z');

	hostfs_close(big);
	hostfs_close(small);
	free(buf);
	printf("test_rdfault: %d checks, %d failures\n", checks, fails);
	return fails ? 1 : 0;
}
