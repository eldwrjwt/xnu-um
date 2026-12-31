/*
 * Unit test of the virtual SMC key table (smc.c). Uses random key files it writes itself into the directory given
 * as argv[1] (never the user's key file). Checks behaviour only; prints no key bytes.
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#define _GNU_SOURCE
#include "smc.h"
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/random.h>
#include <unistd.h>

static int g_fail, g_n;
#define CHECK(c) do { g_n++; if (!(c)) { g_fail++; fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

static const uint32_t K_OSK0 = UMSMC_KEY('O', 'S', 'K', '0'), K_OSK1 = UMSMC_KEY('O', 'S', 'K', '1');
static const uint32_t K_COUNT = UMSMC_KEY('#', 'K', 'E', 'Y'), K_REV = UMSMC_KEY('R', 'E', 'V', ' ');
static const uint32_t T_CH8 = UMSMC_KEY('c', 'h', '8', '*');

static void quiet(const char *m) { (void)m; }

static void write_file(const char *path, const void *b, size_t n)
{
	int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
	if (fd < 0 || write(fd, b, n) != (ssize_t)n) { perror(path); exit(1); }
	close(fd);
}

static void random_printable(uint8_t *b, size_t n)
{
	if (getrandom(b, n, 0) != (ssize_t)n) { perror("getrandom"); exit(1); }
	for (size_t i = 0; i < n; i++) b[i] = (uint8_t)(0x20 + b[i] % 0x5f);
}

int main(int argc, char **argv)
{
	if (argc != 2) { fprintf(stderr, "usage: test-smc DIR\n"); return 2; }
	char p[4096], err[768];
	uint8_t key[UMSMC_OSK_LEN + 1], buf[64];

	/* 1. no file: SMC without OSK */
	CHECK(umsmc_init(NULL, quiet, err, sizeof(err)) == 0);
	CHECK(!umsmc_has_osk());
	CHECK(umsmc_read_key(K_OSK0, buf, 32) == -ENOENT);
	CHECK(umsmc_read_key(K_OSK1, NULL, 0) == -ENOENT);
	uint8_t cnt[4];
	CHECK((umsmc_read_key(K_COUNT, cnt, 4) & 0xffffffff) == 4);
	CHECK(cnt[0] == 0 && cnt[1] == 0 && cnt[2] == 0 && cnt[3] == 2);
	CHECK((umsmc_read_key(K_REV, buf, 6) & 0xffffffff) == 6);
	CHECK(umsmc_read_key(UMSMC_KEY('N', 'O', 'P', 'E'), buf, 1) == -ENOENT);
	CHECK(umsmc_read_key(0, buf, 1) == -ENOENT);

	/* 2. a good 64-byte file */
	random_printable(key, UMSMC_OSK_LEN);
	snprintf(p, sizeof(p), "%s/osk64", argv[1]);
	write_file(p, key, UMSMC_OSK_LEN);
	CHECK(umsmc_init(p, quiet, err, sizeof(err)) == 0);
	CHECK(umsmc_has_osk());
	int64_t r = umsmc_read_key(K_OSK0, NULL, 0);
	CHECK(r == (((int64_t)T_CH8 << 32) | 32));
	memset(buf, 0, sizeof(buf));
	CHECK(umsmc_read_key(K_OSK0, buf, 32) == r);
	CHECK(umsmc_read_key(K_OSK1, buf + 32, 32) == r);
	CHECK(memcmp(buf, key, UMSMC_OSK_LEN) == 0);      /* bytes equal the file, compared here only */
	CHECK(umsmc_read_key(K_OSK0, buf, 31) == -EINVAL);
	CHECK(umsmc_read_key(K_OSK0, buf, 33) == -EINVAL);
	CHECK(umsmc_read_key(K_OSK0, NULL, 32) == -EINVAL);
	CHECK((umsmc_read_key(K_COUNT, cnt, 4) & 0xffffffff) == 4 && cnt[3] == 4);
	/* stats: names and counts, never values */
	char st[512];
	umsmc_stats(st, sizeof(st));
	CHECK(strstr(st, "OSK0:1") && strstr(st, "OSK1:1"));
	CHECK(memmem(st, strlen(st), key, 8) == NULL && memmem(st, strlen(st), key + 32, 8) == NULL);
	/* the error text of a later failure must not carry key bytes either */
	CHECK(memmem(err, strlen(err), key, 8) == NULL);
	explicit_bzero(buf, sizeof(buf));

	/* 3. 64 bytes plus a newline */
	key[UMSMC_OSK_LEN] = '\n';
	snprintf(p, sizeof(p), "%s/osk65", argv[1]);
	write_file(p, key, UMSMC_OSK_LEN + 1);
	CHECK(umsmc_init(p, quiet, err, sizeof(err)) == 0 && umsmc_has_osk());
	CHECK(umsmc_read_key(K_OSK1, buf, 32) > 0 && memcmp(buf, key + 32, 32) == 0);

	/* 4. bad files: wrong length, a non-newline 65th byte, a non-printable byte, missing, a directory */
	snprintf(p, sizeof(p), "%s/osk63", argv[1]);
	write_file(p, key, 63);
	CHECK(umsmc_init(p, quiet, err, sizeof(err)) == -EINVAL && !umsmc_has_osk());
	CHECK(umsmc_read_key(K_OSK0, buf, 32) == -ENOENT);
	key[UMSMC_OSK_LEN] = 'x';
	snprintf(p, sizeof(p), "%s/osk65x", argv[1]);
	write_file(p, key, UMSMC_OSK_LEN + 1);
	CHECK(umsmc_init(p, quiet, err, sizeof(err)) == -EINVAL && !umsmc_has_osk());
	CHECK(memmem(err, strlen(err), key, 8) == NULL);
	key[5] = 0x01;
	snprintf(p, sizeof(p), "%s/osknp", argv[1]);
	write_file(p, key, UMSMC_OSK_LEN);
	CHECK(umsmc_init(p, quiet, err, sizeof(err)) == -EINVAL && !umsmc_has_osk());
	snprintf(p, sizeof(p), "%s/missing", argv[1]);
	CHECK(umsmc_init(p, quiet, err, sizeof(err)) == -ENOENT);
	CHECK(umsmc_init(argv[1], quiet, err, sizeof(err)) == -EISDIR);
	explicit_bzero(key, sizeof(key));
	explicit_bzero(buf, sizeof(buf));
	umsmc_fini();

	printf("test-smc: %d checks, %d failures\n", g_n, g_fail);
	return g_fail != 0;
}
