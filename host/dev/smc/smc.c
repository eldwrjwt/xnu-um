/*
 * xnu-um host: virtual Apple SMC key table (see smc.h; include/um/PROPOSALS.md P-SMC1..3).
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#define _GNU_SOURCE
#include "smc.h"
#include <errno.h>
#include <fcntl.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#define T_CH8 UMSMC_KEY('c', 'h', '8', '*')
#define T_UI32 UMSMC_KEY('u', 'i', '3', '2')
#define T_REV UMSMC_KEY('{', 'r', 'e', 'v')

struct key {
	uint32_t name, type;
	uint8_t size, secret;    /* secret: value lives in the OSK page */
	uint8_t val[6];          /* constant values (non-secret keys) */
	atomic_uint reads;
};

/* the OSK page: [0, 32) OSK0, [32, 64) OSK1 */
static uint8_t *g_osk;
static size_t g_pg;
static int g_have_osk;

static struct key g_keys[] = {
	{ UMSMC_KEY('O', 'S', 'K', '0'), T_CH8, 32, 1, { 0 }, 0 },
	{ UMSMC_KEY('O', 'S', 'K', '1'), T_CH8, 32, 1, { 0 }, 0 },
	{ UMSMC_KEY('#', 'K', 'E', 'Y'), T_UI32, 4, 0, { 0 }, 0 },
	/* QEMU hw/misc/applesmc.c's revision */
	{ UMSMC_KEY('R', 'E', 'V', ' '), T_REV, 6, 0, { 0x01, 0x13, 0x0f, 0x00, 0x00, 0x03 }, 0 },
};
#define NKEYS (sizeof(g_keys) / sizeof(g_keys[0]))

/* unknown key names seen (first 32), for the measurement log */
#define NUNK 32
static atomic_uint g_unk[NUNK];
static atomic_uint g_unk_reads[NUNK];
static atomic_uint g_unk_more;

static void name4(uint32_t k, char out[5])
{
	for (int i = 0; i < 4; i++) {
		unsigned c = (k >> (24 - 8 * i)) & 0xff;
		out[i] = (c >= 0x20 && c < 0x7f) ? (char)c : '?';
	}
	out[4] = 0;
}

/* lock-free one-line note on stderr (callable with the guest's interrupts off: no stdio lock) */
static void note_key(const char *what, uint32_t k)
{
	char n[5], line[96];
	name4(k, n);
	size_t a = strlen(what), o = 0;
	static const char pfx[] = "xnu-um: smc: key '";
	memcpy(line + o, pfx, sizeof(pfx) - 1); o += sizeof(pfx) - 1;
	memcpy(line + o, n, 4); o += 4;
	line[o++] = '\'';
	line[o++] = ' ';
	if (a > sizeof(line) - o - 1) a = sizeof(line) - o - 1;
	memcpy(line + o, what, a); o += a;
	line[o++] = '\n';
	ssize_t w = write(2, line, o);
	(void)w;
}

static int load_osk(const char *path, void (*log)(const char *), char *err, size_t errlen)
{
	int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOCTTY);
	if (fd < 0) {
		int e = errno;
		snprintf(err, errlen, "smc: cannot open the OSK file %s: %s", path, strerror(e));
		return -e;
	}
	struct stat st;
	if (fstat(fd, &st) || !S_ISREG(st.st_mode)) {
		close(fd);
		snprintf(err, errlen, "smc: the OSK file %s is not a regular file", path);
		return -EISDIR;
	}
	if (st.st_size != UMSMC_OSK_LEN && st.st_size != UMSMC_OSK_LEN + 1) {
		close(fd);
		snprintf(err, errlen, "smc: the OSK file %s has %lld bytes, want %u (OSK0 then OSK1)", path,
		         (long long)st.st_size, UMSMC_OSK_LEN);
		return -EINVAL;
	}
	/* read straight into the secret page: no other copy */
	ssize_t got = 0;
	while (got < st.st_size) {
		ssize_t r = read(fd, g_osk + got, (size_t)st.st_size - (size_t)got);
		if (r < 0 && errno == EINTR) continue;
		if (r <= 0) break;
		got += r;
	}
	close(fd);
	int ok = got == st.st_size;
	for (unsigned i = 0; ok && i < UMSMC_OSK_LEN; i++)
		ok = g_osk[i] >= 0x20 && g_osk[i] < 0x7f;
	if (ok && got == UMSMC_OSK_LEN + 1)
		ok = g_osk[UMSMC_OSK_LEN] == '\n';
	if (!ok) {
		explicit_bzero(g_osk, g_pg);
		snprintf(err, errlen, "smc: the OSK file %s is not %u printable bytes (optionally plus one newline)", path,
		         UMSMC_OSK_LEN);
		return -EINVAL;
	}
	g_osk[UMSMC_OSK_LEN] = 0;
	if (log) {
		char m[600];
		snprintf(m, sizeof(m), "smc: OSK0/OSK1 loaded from %s (%u bytes)%s", path, UMSMC_OSK_LEN,
		         (st.st_mode & 077) ? "; note: the file is readable by group/others (chmod 600)" : "");
		log(m);
	}
	return 0;
}

int umsmc_init(const char *osk_path, void (*log)(const char *msg), char *err, size_t errlen)
{
	char dummy[1];
	if (!err || !errlen) { err = dummy; errlen = sizeof(dummy); }
	err[0] = 0;
	umsmc_fini();
	long pg = sysconf(_SC_PAGESIZE);
	g_pg = pg > 0 ? (size_t)pg : 4096;
	g_osk = mmap(NULL, g_pg, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (g_osk == MAP_FAILED) {
		g_osk = NULL;
		snprintf(err, errlen, "smc: no memory for the key page");
		return -ENOMEM;
	}
	(void)madvise(g_osk, g_pg, MADV_DONTDUMP);   /* keep the keys out of host core dumps */
	(void)mlock(g_osk, g_pg);                      /* and out of swap, when RLIMIT_MEMLOCK allows */
	int r = 0;
	if (osk_path && *osk_path) {
		r = load_osk(osk_path, log, err, errlen);
		if (!r)
			g_have_osk = 1;
	}
	(void)mprotect(g_osk, g_pg, PROT_READ);
	/* #KEY: the number of keys this SMC has */
	uint32_t n = (uint32_t)NKEYS - (g_have_osk ? 0u : 2u);
	for (unsigned i = 0; i < NKEYS; i++)
		if (g_keys[i].name == UMSMC_KEY('#', 'K', 'E', 'Y')) {
			g_keys[i].val[0] = (uint8_t)(n >> 24); g_keys[i].val[1] = (uint8_t)(n >> 16);
			g_keys[i].val[2] = (uint8_t)(n >> 8); g_keys[i].val[3] = (uint8_t)n;
		}
	return r;
}

void umsmc_fini(void)
{
	if (g_osk) {
		(void)mprotect(g_osk, g_pg, PROT_READ | PROT_WRITE);
		explicit_bzero(g_osk, g_pg);
		munlock(g_osk, g_pg);
		munmap(g_osk, g_pg);
		g_osk = NULL;
	}
	g_have_osk = 0;
	for (unsigned i = 0; i < NKEYS; i++)
		atomic_store(&g_keys[i].reads, 0);
	for (unsigned i = 0; i < NUNK; i++) {
		atomic_store(&g_unk[i], 0);
		atomic_store(&g_unk_reads[i], 0);
	}
	atomic_store(&g_unk_more, 0);
}

int umsmc_has_osk(void) { return g_have_osk; }

static void count_unknown(uint32_t k)
{
	for (unsigned i = 0; i < NUNK; i++) {
		unsigned cur = atomic_load(&g_unk[i]);
		if (cur == k) { atomic_fetch_add(&g_unk_reads[i], 1); return; }
		if (cur == 0) {
			unsigned z = 0;
			if (atomic_compare_exchange_strong(&g_unk[i], &z, k)) {
				atomic_fetch_add(&g_unk_reads[i], 1);
				note_key("requested: not found (first request)", k);
				return;
			}
			if (z == k) { atomic_fetch_add(&g_unk_reads[i], 1); return; }
		}
	}
	atomic_fetch_add(&g_unk_more, 1);
}

int64_t umsmc_read_key(uint32_t k, void *buf, uint32_t len)
{
	if (k == 0) {
		count_unknown(0xffffffffu);
		return -ENOENT;
	}
	for (unsigned i = 0; i < NKEYS; i++) {
		struct key *e = &g_keys[i];
		if (e->name != k)
			continue;
		if (e->secret && !g_have_osk)
			break;   /* no OSK file: key not found, as on an SMC without them */
		int64_t info = ((int64_t)e->type << 32) | e->size;
		if (!buf && !len)
			return info;
		if (!buf || len != e->size)
			return -EINVAL;
		if (atomic_fetch_add(&e->reads, 1) == 0)
			note_key("requested (first request; value not logged)", k);
		memcpy(buf, e->secret ? g_osk + (k == UMSMC_KEY('O', 'S', 'K', '1') ? 32 : 0) : e->val, e->size);
		return info;
	}
	count_unknown(k);
	return -ENOENT;
}

void umsmc_stats(char *buf, size_t len)
{
	size_t o = 0;
	if (!len) return;
	buf[0] = 0;
	for (unsigned i = 0; i < NKEYS && o + 1 < len; i++) {
		unsigned r = atomic_load(&g_keys[i].reads);
		if (!r) continue;
		char n[5];
		name4(g_keys[i].name, n);
		int w = snprintf(buf + o, len - o, "%s%s:%u", o ? " " : "", n, r);
		if (w < 0) break;
		o += (size_t)w < len - o ? (size_t)w : len - o - 1;
	}
	for (unsigned i = 0; i < NUNK && o + 1 < len; i++) {
		unsigned k = atomic_load(&g_unk[i]);
		if (!k) continue;
		char n[5];
		name4(k, n);
		int w = snprintf(buf + o, len - o, "%s%s:%u(not found)", o ? " " : "", n, atomic_load(&g_unk_reads[i]));
		if (w < 0) break;
		o += (size_t)w < len - o ? (size_t)w : len - o - 1;
	}
	unsigned more = atomic_load(&g_unk_more);
	if (more && o + 1 < len)
		snprintf(buf + o, len - o, "%s+%u other unknown", o ? " " : "", more);
}
