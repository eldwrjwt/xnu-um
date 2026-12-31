/*
 * xnu-um host: image snapshot cache and the registry of file-backed mappings.
 *
 * Images are mapped from files (um_image_open, the kernel's shared read-only segments, KC entry sources). If such a
 * file is truncated or rewritten in place while a VM runs, every page of it still to be faulted in raises SIGBUS (or
 * shows the new bytes). So with a cache dir set (um_image_set_cache_dir, main.c), um_image_open() maps a snapshot
 * instead: <dir>/<name>-<dev>-<ino>-<mtime>-<size>, created once per source version by reflink (FICLONE; else a
 * copy), mode 0444, published with link() (never replaces an entry another VM published first). Every VM booting
 * the same file version maps the same snapshot inode, so they still share its page cache; replacing or overwriting
 * the original no longer reaches running VMs.
 *
 * Eviction (in the host, on insert): every process holds a shared flock on each cache entry it maps, for its whole
 * life (the fd stays open). After creating a new entry, um_image_snapshot() runs um_image_cache_evict(): an entry is
 * unlinked only if a non-blocking exclusive flock on it succeeds (no running VM maps it) and it is either unused for
 * more than 3 days (mtime, refreshed on every reuse) or the cache is over its cap (XNU_UM_IMGCACHE_MB, default
 * 1024; oldest first). A locked entry is never evicted. Each eviction logs one stderr line.
 *
 * Every file-backed range is also recorded here (append-only, read by the fault handler without locks), so a SIGBUS
 * inside one is reported as what it is.
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#define _GNU_SOURCE
#include "loader.h"
#include <errno.h>
#include <fcntl.h>
#include <linux/fs.h>
#include <stdatomic.h>
#include <stdio.h>
#include <dirent.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

static char g_dir[2048];

int um_image_set_cache_dir(const char *dir)
{
	g_dir[0] = 0;
	if (!dir || !*dir)
		return 0;
	if (mkdir(dir, 0755) && errno != EEXIST)
		return -1;
	snprintf(g_dir, sizeof(g_dir), "%s", dir);
	return 0;
}

const char *um_image_cache_dir(void) { return g_dir[0] ? g_dir : NULL; }

static int copy_fd(int in, int out, off_t size)
{
	if (ioctl(out, FICLONE, in) == 0)
		return 0;   /* reflink: shares the extents until either side changes */
	off_t done = 0;
	while (done < size) {
		ssize_t n = copy_file_range(in, NULL, out, NULL, (size_t)(size - done), 0);
		if (n <= 0)
			break;
		done += n;
	}
	if (done == size)
		return 0;
	char buf[1 << 16];
	if (lseek(in, done, SEEK_SET) < 0 || lseek(out, done, SEEK_SET) < 0)
		return -1;
	while (done < size) {
		ssize_t n = read(in, buf, sizeof(buf));
		if (n <= 0 || write(out, buf, (size_t)n) != n)
			return -1;
		done += n;
	}
	return 0;
}

/* ---------------- entry locks and eviction ---------------- */

#define MAX_HELD 128
static struct { dev_t dev; ino_t ino; int fd; } g_held[MAX_HELD];
static unsigned g_nheld;

static int held(const struct stat *st)
{
	for (unsigned i = 0; i < g_nheld; i++)
		if (g_held[i].dev == st->st_dev && g_held[i].ino == st->st_ino)
			return 1;
	return 0;
}

/* Keep fd open with a shared lock for the life of the process: this entry is in use, evictors must skip it. */
static void hold_fd(int fd, const struct stat *st)
{
	if (g_nheld < MAX_HELD) {
		g_held[g_nheld].dev = st->st_dev;
		g_held[g_nheld].ino = st->st_ino;
		g_held[g_nheld].fd = fd;
		g_nheld++;
	}
	/* fd intentionally not closed */
}

/* Take a shared lock on the existing entry at path, which must still be the inode we checked. 0 = held. */
static int lock_existing(const char *path, off_t size)
{
	for (int tries = 0; tries < 3; tries++) {
		struct stat cs, fs;
		if (stat(path, &cs) || cs.st_size != size || (cs.st_mode & 0222))
			return -1;
		if (held(&cs))
			return 0;
		int fd = open(path, O_RDONLY | O_CLOEXEC);
		if (fd < 0)
			return -1;   /* evicted between stat and open: recreate */
		if (flock(fd, LOCK_SH) == 0 && !fstat(fd, &fs) && !stat(path, &cs) && fs.st_dev == cs.st_dev &&
		    fs.st_ino == cs.st_ino) {
			futimens(fd, NULL);   /* mark used now (age is time since last use); owner only, best effort */
			hold_fd(fd, &fs);
			return 0;
		}
		close(fd);   /* an evictor won the race and unlinked it: look again */
	}
	return -1;
}

struct ent { char name[256]; off_t size; time_t mtime; };

static int ent_cmp(const void *a, const void *b)
{
	time_t x = ((const struct ent *)a)->mtime, y = ((const struct ent *)b)->mtime;
	return x < y ? -1 : x > y;
}

/* Try to remove dir/name: only if nobody holds a lock on it and it is still the inode we looked at. */
static int evict_one(const char *dir, const struct ent *e, const char *why, time_t now)
{
	char p[2400];
	snprintf(p, sizeof(p), "%s/%s", dir, e->name);
	int fd = open(p, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
	if (fd < 0)
		return 0;
	struct stat fs, cs;
	int ok = flock(fd, LOCK_EX | LOCK_NB) == 0 && !fstat(fd, &fs) && !lstat(p, &cs) && fs.st_dev == cs.st_dev &&
	         fs.st_ino == cs.st_ino && !unlink(p);
	close(fd);
	if (ok)
		fprintf(stderr, "xnu-um: imgcache: evicted %s (%lld KiB, unused %.1f h, %s)\n", p,
		        (long long)(e->size >> 10), (double)(now - e->mtime) / 3600.0, why);
	return ok;
}

int um_image_cache_evict(const char *dir, uint64_t cap_bytes, uint64_t max_age_s)
{
	DIR *d = dir ? opendir(dir) : NULL;
	if (!d)
		return -1;
	struct ent *v = NULL;
	size_t n = 0, cap = 0;
	uint64_t total = 0;
	struct dirent *de;
	while ((de = readdir(d))) {
		struct stat st;
		if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..") || strlen(de->d_name) >= sizeof(v->name) ||
		    fstatat(dirfd(d), de->d_name, &st, AT_SYMLINK_NOFOLLOW) || !S_ISREG(st.st_mode))
			continue;
		if (n == cap) {
			size_t nc = cap ? cap * 2 : 64;
			struct ent *nv = realloc(v, nc * sizeof(*v));
			if (!nv)
				break;
			v = nv;
			cap = nc;
		}
		snprintf(v[n].name, sizeof(v[n].name), "%s", de->d_name);
		v[n].size = st.st_size;
		v[n].mtime = st.st_mtim.tv_sec;
		total += (uint64_t)st.st_size;
		n++;
	}
	closedir(d);
	if (n)
		qsort(v, n, sizeof(*v), ent_cmp);
	time_t now = time(NULL);
	int evicted = 0;
	for (size_t i = 0; i < n; i++) {   /* oldest first */
		int old = now > v[i].mtime && (uint64_t)(now - v[i].mtime) > max_age_s;
		if (!old && total <= cap_bytes)
			continue;
		if (evict_one(dir, &v[i], old ? "older than the age limit" : "cache over its size cap", now)) {
			total -= (uint64_t)v[i].size;
			evicted++;
		}
	}
	free(v);
	return evicted;
}

static uint64_t cache_cap_bytes(void)
{
	const char *e = getenv("XNU_UM_IMGCACHE_MB");
	char *end;
	unsigned long long mb = e && *e ? strtoull(e, &end, 0) : 0;
	if (!e || !*e || *end)
		mb = 1024;
	return (uint64_t)mb << 20;
}

#define UM_IMGCACHE_MAX_AGE (3u * 24 * 3600)

int um_image_snapshot(const char *path, char *out, size_t outlen)
{
	struct stat st, st2;
	if (!g_dir[0] || stat(path, &st) || !S_ISREG(st.st_mode) || st.st_size <= 0)
		return -1;
	const char *b = strrchr(path, '/');
	b = b ? b + 1 : path;
	char name[256];
	size_t k = 0;
	for (; b[k] && k < 96; k++)
		name[k] = (b[k] == '/' || b[k] == ' ') ? '_' : b[k];
	name[k] = 0;
	snprintf(out, outlen, "%s/%s-%llx-%llx-%llx.%09ld-%llx", g_dir, name, (unsigned long long)st.st_dev,
	         (unsigned long long)st.st_ino, (unsigned long long)st.st_mtim.tv_sec, (long)st.st_mtim.tv_nsec,
	         (unsigned long long)st.st_size);
	if (!lock_existing(out, st.st_size))
		return 0;   /* made by an earlier boot, now held by us */
	char tmp[2400];
	snprintf(tmp, sizeof(tmp), "%s/.%s.XXXXXX", g_dir, name);
	int o = mkostemp(tmp, O_CLOEXEC);
	if (o < 0)
		return -1;
	flock(o, LOCK_SH);   /* held from creation on, so an evictor never takes a half-made or fresh entry */
	int in = open(path, O_RDONLY | O_CLOEXEC);
	int ok = in >= 0 && !copy_fd(in, o, st.st_size) && !fstat(in, &st2) && st2.st_size == st.st_size &&
	         st2.st_mtim.tv_sec == st.st_mtim.tv_sec && st2.st_mtim.tv_nsec == st.st_mtim.tv_nsec &&
	         !fchmod(o, 0444);
	if (in >= 0)
		close(in);
	/* Publish with link(), not rename(): if another VM published the same version meanwhile, keep its inode (every
	 * VM must map the same one to share the page cache) and drop ours. */
	int pub = ok ? link(tmp, out) : -1;
	int lost = pub && ok && errno == EEXIST;
	unlink(tmp);
	if (pub) {   /* the source changed while copying, no space, or we lost the race */
		close(o);
		return lost && !lock_existing(out, st.st_size) ? 0 : -1;
	}
	struct stat os;
	if (!fstat(o, &os))
		hold_fd(o, &os);
	else
		close(o);
	um_image_cache_evict(g_dir, cache_cap_bytes(), UM_IMGCACHE_MAX_AGE);
	return 0;
}

/* ---------------- file-backed ranges (for the fault handler) ---------------- */

#define MAX_FILEMAPS 512
static struct { uint64_t lo, hi; const char *path; } g_fm[MAX_FILEMAPS];
static _Atomic unsigned g_nfm;

void um_filemap_add(const void *p, uint64_t len, const char *path)
{
	unsigned n = atomic_load(&g_nfm);
	if (!p || !len || n >= MAX_FILEMAPS)
		return;
	g_fm[n].lo = (uint64_t)(uintptr_t)p;
	g_fm[n].hi = g_fm[n].lo + len;
	g_fm[n].path = path;
	atomic_store(&g_nfm, n + 1);
}

const char *um_filemap_find(uint64_t addr)
{
	unsigned n = atomic_load(&g_nfm);
	for (unsigned i = 0; i < n; i++)
		if (addr >= g_fm[i].lo && addr < g_fm[i].hi)
			return g_fm[i].path;
	return NULL;
}
