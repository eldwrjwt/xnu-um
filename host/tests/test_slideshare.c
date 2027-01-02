/*
 * Unit test for shared slid pages, strict variant (mem/slideshare.c): read-only lookups in an
 * XNU_UM_SLIDE_DIR written as um-slidegen writes it, over the real mem.c (RAM memfd with the slide window) and
 * dax.c (DAX window), in this process; the commit op refuses. The dir is a fresh mkdtemp under $TMPDIR (left in
 * place: a few KiB).
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#define _GNU_SOURCE
#include "runtime_int.h"
#include <errno.h>
#include <fcntl.h>
#include <setjmp.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

int um_kwin_init(void);
int um_physmem_init(uint64_t base, uint64_t size, uint64_t host_mem);

/* runtime.c / crash.c stand-ins */
int um_verbose = 1;
void um_log(const char *fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	fputs("xnu-um: ", stderr);
	vfprintf(stderr, fmt, ap);
	fputc('\n', stderr);
	va_end(ap);
}
void um_add_fault_hook(um_fault_hook_t hook) { (void)hook; }

static int g_checks, g_fail;
#define CHECK(c, ...) do { g_checks++; if (!(c)) { g_fail++; printf("FAIL %s:%d: ", __FILE__, __LINE__); \
	printf(__VA_ARGS__); printf("\n"); } } while (0)

static sigjmp_buf g_jb;
static volatile int g_sig;
static void on_fault(int sig, siginfo_t *si, void *uc)
{
	(void)si;
	(void)uc;
	g_sig = sig;
	siglongjmp(g_jb, 1);
}
static int try_write(volatile uint8_t *p, uint8_t v)
{
	g_sig = 0;
	if (sigsetjmp(g_jb, 1))
		return g_sig;
	*p = v;
	return 0;
}

static uint8_t *hva(uint64_t pa) { return (uint8_t *)um_physmem_map() + (pa - um_physmem_base()); }

static void key_path(char *out, size_t n, const char *dir, const uint8_t key[32])
{
	int o = snprintf(out, n, "%s/slide-", dir);
	for (int i = 0; i < 32 && o > 0 && (size_t)o + 3 <= n; i++)
		o += snprintf(out + o, n - (size_t)o, "%02x", key[i]);
}

/* a run file as um-slidegen leaves it: regular, size bytes, then the given mode */
static int put_run(const char *path, const uint8_t *buf, uint64_t size, mode_t mode)
{
	int fd = open(path, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
	if (fd < 0)
		return -1;
	int ok = write(fd, buf, size) == (ssize_t)size && fchmod(fd, mode) == 0;
	close(fd);
	return ok ? 0 : -1;
}

int main(void)
{
	setenv("XNU_UM_DAX_GB", "1", 1);
	setenv("XNU_UM_WINDOW_CLAMP", "0", 1); /* the windows are sparse and this test uses little: also in a small container */
	setenv("XNU_UM_SLIDE_MB", "64", 1);
	setenv("XNU_UM_GPU_MB", "64", 1);
	setenv("XNU_UM_GPU_HOST_MB", "4", 1);
	struct sigaction sa = { 0 };
	sa.sa_sigaction = on_fault;
	sa.sa_flags = SA_SIGINFO | SA_NODEFER;
	sigaction(SIGSEGV, &sa, NULL);
	sigaction(SIGBUS, &sa, NULL);

	const uint64_t base = 0x800000000ull, ram = 64ull << 20, pg = (uint64_t)sysconf(_SC_PAGESIZE);
	CHECK(um_kwin_init() == 0, "um_kwin_init");
	CHECK(um_physmem_init(base, ram, 0) == 0, "um_physmem_init");
	uint64_t spa, ssz, soff, dpa, dsz;
	CHECK(um_slide_window(&spa, &ssz, &soff) == 1 && ssz == (64ull << 20), "slide window 64 MiB");
	CHECK(um_dax_window(&dpa, &dsz) == 1 && dsz == (1ull << 30), "DAX window 1 GiB");

	const char *t = getenv("TMPDIR");
	char dir[512], sdir[600], missing[600];
	snprintf(dir, sizeof(dir), "%s/umss-test.XXXXXX", t && *t ? t : "/tmp");
	CHECK(mkdtemp(dir) != NULL, "mkdtemp %s", dir);
	snprintf(sdir, sizeof(sdir), "%s/slide", dir);
	snprintf(missing, sizeof(missing), "%s/none", dir);
	CHECK(mkdir(sdir, 0700) == 0, "mkdir %s", sdir);

	struct um_hostops ops;
	memset(&ops, 0, sizeof ops);
	ops.slide_share = (void *)1;
	unsetenv("XNU_UM_SLIDE_DIR");
	unsetenv("XNU_UM_SLIDE_SHARE");
	um_slideshare_setup(&ops);
	CHECK(!ops.slide_share && !ops.slide_share_commit, "ops NULL without XNU_UM_SLIDE_DIR");
	setenv("XNU_UM_SLIDE_SHARE", "1", 1);
	um_slideshare_setup(&ops);
	CHECK(!ops.slide_share && !ops.slide_share_commit, "XNU_UM_SLIDE_SHARE=1 alone (old guest-commit switch): NULL");
	setenv("XNU_UM_SLIDE_DIR", missing, 1);
	um_slideshare_setup(&ops);
	CHECK(!ops.slide_share && !ops.slide_share_commit, "ops NULL with a missing dir");

	uint8_t key[32], key2[32], keyw[32], keyl[32], keyd[32], zero[32] = { 0 };
	for (int i = 0; i < 32; i++) {
		key[i] = (uint8_t)(0xa0 + i);
		key2[i] = (uint8_t)(0x10 + i);
		keyw[i] = (uint8_t)(0x30 + i);
		keyl[i] = (uint8_t)(0x50 + i);
		keyd[i] = (uint8_t)(0x70 + i);
	}
	const uint64_t len = 8 * pg;
	static uint8_t buf[8 * 65536];
	for (uint64_t i = 0; i < len && i < sizeof(buf); i++)
		buf[i] = (uint8_t)(i * 7 + 3);
	char path[1024], pathw[1024], pathl[1024], pathd[1024], path2[1024];
	key_path(path, sizeof(path), sdir, key);
	key_path(path2, sizeof(path2), sdir, key2);
	key_path(pathw, sizeof(pathw), sdir, keyw);
	key_path(pathl, sizeof(pathl), sdir, keyl);
	key_path(pathd, sizeof(pathd), sdir, keyd);
	CHECK(len <= sizeof(buf) && put_run(path, buf, len, 0444) == 0, "run file %s", path);
	CHECK(put_run(pathw, buf, len, 0644) == 0, "writable run file");
	CHECK(symlink(path, pathl) == 0, "symlink to the good run");
	CHECK(mkdir(pathd, 0500) == 0, "dir named like a run");

	setenv("XNU_UM_SLIDE_DIR", sdir, 1);
	um_slideshare_setup(&ops);
	CHECK(ops.slide_share && ops.slide_share_commit, "ops set with XNU_UM_SLIDE_DIR and the DAX window");
	if (!ops.slide_share)
		return 1;

	uint64_t pa = 0, pa2 = 0, pa3 = 0;
	CHECK(ops.slide_share(key, len, &pa) == 0, "lookup of a tool-written run");
	CHECK(pa >= dpa && pa + len <= dpa + dsz, "pa %#llx inside the DAX window", (unsigned long long)pa);
	CHECK(!memcmp(hva(pa), buf, len), "DAX range holds the file bytes");
	CHECK(try_write(hva(pa) + 5, 1) == SIGSEGV, "the shared range is read-only");
	CHECK(ops.slide_share(key, len, &pa2) == 0 && pa2 == pa, "second lookup reuses the same DAX range");
	CHECK(ops.slide_share(key2, len, &pa3) == -UM_DARWIN_ENOENT, "missing run: ENOENT");

	/* refused files */
	CHECK(ops.slide_share(key, 2 * len, &pa3) == -UM_DARWIN_EINVAL, "size other than the file's: EINVAL");
	CHECK(ops.slide_share(keyw, len, &pa3) == -UM_DARWIN_EINVAL, "writable file: EINVAL");
	int64_t rl = ops.slide_share(keyl, len, &pa3);
	CHECK(rl < 0 && rl != -UM_DARWIN_ENOENT, "symlink not followed: %lld", (long long)rl);
	CHECK(ops.slide_share(keyd, len, &pa3) == -UM_DARWIN_EINVAL, "directory: EINVAL");

	/* validation */
	CHECK(ops.slide_share(zero, len, &pa3) == -UM_DARWIN_EINVAL && ops.slide_share(NULL, len, &pa3) == -UM_DARWIN_EINVAL,
	      "all-zero or NULL key: EINVAL");
	CHECK(ops.slide_share(key2, 0, &pa3) == -UM_DARWIN_EINVAL && ops.slide_share(key2, len + 1, &pa3) == -UM_DARWIN_EINVAL &&
	      ops.slide_share(key2, 8ull << 30, &pa3) == -UM_DARWIN_EINVAL && ops.slide_share(key, len, NULL) == -UM_DARWIN_EINVAL,
	      "size 0, unaligned, over 4 GiB, NULL pa: EINVAL");

	/* strict variant: commits refused, nothing written */
	const uint64_t run = spa + 16 * pg;
	memset(hva(run), 0x5a, len);
	pa3 = 0x1234;
	CHECK(ops.slide_share_commit(key2, run, len, &pa3) == -30 && pa3 == 0x1234, "commit: EROFS, pa untouched");
	CHECK(ops.slide_share_commit(key, run, len, &pa3) == -30, "commit over an existing run: EROFS");
	struct stat st;
	CHECK(stat(path2, &st) != 0 && errno == ENOENT, "no file created by a commit");
	CHECK(stat(path, &st) == 0 && (st.st_mode & 0777) == 0444 && !memcmp(hva(pa), buf, len),
	      "existing run unchanged after a commit");
	CHECK(ops.slide_share(key2, len, &pa3) == -UM_DARWIN_ENOENT, "still a miss after the refused commit");

	um_slideshare_log();
	printf("test-slideshare: %d checks, %d failures\n", g_checks, g_fail);
	return g_fail != 0;
}
