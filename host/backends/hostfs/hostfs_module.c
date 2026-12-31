/*
 * Glue between the hostfs backend (host/backends/hostfs.c) and host/runtime (UM_HOST_MODULE).
 *
 *   --hostfs root=<dir>[,id=<n>][,ci=1][,ro=1][,sealed=1][,xdev=1][,uid=<n>][,gid=<n>][,inline=<bytes>]
 *
 * may be given several times (one export each; id defaults to the option's position). The guest
 * mounts export 0 as / with the boot-arg rd=hostfs (drivers/UMHostFS/INTEGRATION.md).
 * sealed=1: read-only except below objects carrying the host xattr user.xnu-um.rw (hostfs.md).
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#define _GNU_SOURCE
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include "runtime/runtime.h"
#include "backends/hostfs.h"

static unsigned long
kv_num(const char *o, const char *key, unsigned long dflt)
{
	char v[32];
	return um_opt_kv(o, key, v, sizeof(v)) ? strtoul(v, NULL, 0) : dflt;
}

/*
 * P-S4 DAX on an overlay root (run-macos.sh RUN/OVL): mmap of an overlayfs file maps the real layer file underneath
 * (the VMA's vm_file is swapped), and Linux then never merges a later adjacent mmap of the overlay file into it, so
 * every page a stub maps would stay its own VMA. The window and the stubs map the real file instead: the overlay
 * mounts and their layers come from /proc/self/mountinfo (upperdir first, then lowerdir left to right, the order
 * overlayfs looks them up), and the first layer holding the same relative path as a regular file with the same
 * size and mtime is the file the overlay shows. Not found (or not an overlay): the handle's own fd.
 */
#define OVL_MAX 8
#define OVL_LAYERS 16
static struct ovl_mnt { char *mnt; size_t len; char *layer[OVL_LAYERS]; int n; } g_ovl[OVL_MAX];
static int g_novl;
static pthread_once_t g_ovl_once = PTHREAD_ONCE_INIT;   /* vCPU threads map concurrently */

static void
ovl_add_layers(struct ovl_mnt *m, char *list)
{
	for (char *sp = NULL, *t = strtok_r(list, ":", &sp); t && m->n < OVL_LAYERS; t = strtok_r(NULL, ":", &sp))
		m->layer[m->n++] = strdup(t);
}

static void
ovl_scan(void)
{
	FILE *f = fopen("/proc/self/mountinfo", "r");
	char line[4096];
	if (!f)
		return;
	while (g_novl < OVL_MAX && fgets(line, sizeof(line), f)) {
		/* id parent maj:min root MOUNTPOINT opts... - FSTYPE source SUPEROPTS */
		char *sep = strstr(line, " - "), *mp, *sp = NULL;
		if (!sep || strchr(line, '\\'))
			continue;   /* octal escapes (spaces in paths): leave those on the overlay fd */
		if (strncmp(sep + 3, "overlay ", 8) != 0)
			continue;
		*sep = 0;
		strtok_r(line, " ", &sp);
		for (int i = 0; i < 3; i++)
			strtok_r(NULL, " ", &sp);
		mp = strtok_r(NULL, " ", &sp);
		char *opts = strrchr(sep + 3, ' ');
		if (!mp || !opts)
			continue;
		opts++;
		opts[strcspn(opts, "\n")] = 0;
		struct ovl_mnt *m = &g_ovl[g_novl];
		char *up = NULL, *low = NULL;
		for (char *sp2 = NULL, *o = strtok_r(opts, ",", &sp2); o; o = strtok_r(NULL, ",", &sp2)) {
			if (!strncmp(o, "upperdir=", 9))
				up = o + 9;
			else if (!strncmp(o, "lowerdir=", 9))
				low = o + 9;
		}
		if (!low)
			continue;
		m->mnt = strdup(mp);
		m->len = strlen(mp);
		if (up)
			m->layer[m->n++] = strdup(up);
		ovl_add_layers(m, low);
		g_novl++;
	}
	fclose(f);
}

/* the real layer file behind overlay fd, opened read-only, or -1 */
static int
ovl_real_fd(int fd)
{
	char lk[64], path[4096], cand[4096];
	struct stat st, rs;
	pthread_once(&g_ovl_once, ovl_scan);
	if (!g_novl || fstat(fd, &st) || !S_ISREG(st.st_mode))
		return -1;
	snprintf(lk, sizeof(lk), "/proc/self/fd/%d", fd);
	ssize_t l = readlink(lk, path, sizeof(path) - 1);
	if (l <= 0)
		return -1;
	path[l] = 0;
	for (int i = 0; i < g_novl; i++) {
		struct ovl_mnt *m = &g_ovl[i];
		if (strncmp(path, m->mnt, m->len) || path[m->len] != '/')
			continue;
		for (int j = 0; j < m->n; j++) {
			if ((size_t)snprintf(cand, sizeof(cand), "%s%s", m->layer[j], path + m->len) >= sizeof(cand))
				return -1;
			int rfd = open(cand, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
			if (rfd < 0)
				continue;   /* not in this layer (or a whiteout / symlink): the next one down */
			if (!fstat(rfd, &rs) && S_ISREG(rs.st_mode) && rs.st_size == st.st_size &&
			    rs.st_mtim.tv_sec == st.st_mtim.tv_sec && rs.st_mtim.tv_nsec == st.st_mtim.tv_nsec)
				return rfd;
			close(rfd);
			return -1;      /* the topmost entry is the visible one; it does not match: keep the overlay fd */
		}
	}
	return -1;
}

/* P-S4 (hostops v6): map [off, off+size) of file f read-only into the DAX window (runtime/dax.c). Any regular
   file is eligible, writable exports too: guest truncation zaps the DAX range first (UMHostFS setattr), and a
   host-side shrink is caught as SIGBUS (dax.c fault hook in the host, um_trap.c for stubs). The handle's current
   fd (after a copy-up the upper file) or, on an overlay root, the real layer file behind it (ovl_real_fd). */
static int64_t
hostfs_dax_map(um_hfd_t f, uint64_t off, uint64_t size, uint64_t *pa)
{
	int64_t fd = hostfs_dup_rdfd(f);
	if (fd < 0)
		return fd;
	int rfd = ovl_real_fd((int)fd);
	if (rfd >= 0) {
		close((int)fd);
		fd = rfd;
	}
	int64_t r = um_dax_map_fd((int)fd, off, size, pa);
	close((int)fd);
	return r;
}

/* fs_open (hostops_b.h): an fd of f, >= 64; *copied: this made the overlay copy the file up (another real file behind it than before) */
int64_t hostfs_dup_rwfd(um_hfd_t f);
int64_t hostfs_new_rdfd(um_hfd_t f);
int64_t um_hostfs_fs_open(um_hfd_t f, uint32_t write, uint32_t *copied);
int64_t
um_hostfs_fs_open(um_hfd_t f, uint32_t write, uint32_t *copied)
{
	struct stat a, b;
	int64_t rd, fd;
	int ra, rb = -1;
	*copied = 0;
	if (!write)
		return hostfs_new_rdfd(f);
	rd = hostfs_dup_rdfd(f);
	if (rd < 0)
		return rd;
	ra = ovl_real_fd((int)rd);
	fd = hostfs_dup_rwfd(f);
	if (fd >= 0 && ra >= 0 && (rb = ovl_real_fd((int)fd)) >= 0 && !fstat(ra, &a) && !fstat(rb, &b))
		*copied = a.st_dev != b.st_dev || a.st_ino != b.st_ino;
	if (ra >= 0)
		close(ra);
	if (rb >= 0)
		close(rb);
	close((int)rd);
	return fd;
}

static void
hostfs_install(struct um_hostops *ops)
{
	unsigned n = um_opt_count("hostfs"), ok = 0;
	for (unsigned i = 0; i < n; i++) {
		const char *o = um_opt_get("hostfs", i);
		char root[4096];
		struct hostfs_export_opts eo;
		if (!o || !um_opt_kv(o, "root", root, sizeof(root))) {
			um_log("hostfs: --hostfs needs root=<dir> (got \"%s\")", o ? o : "");
			continue;
		}
		memset(&eo, 0, sizeof(eo));
		eo.case_insensitive = (uint32_t)kv_num(o, "ci", 0);
		eo.read_only = (uint32_t)kv_num(o, "ro", 0);
		eo.sealed = (uint32_t)kv_num(o, "sealed", 0);
		eo.allow_xdev = (uint32_t)kv_num(o, "xdev", 0);
		eo.default_uid = (uint32_t)kv_num(o, "uid", 0);
		eo.default_gid = (uint32_t)kv_num(o, "gid", 0);
		eo.xattr_inline_max = (uint32_t)kv_num(o, "inline", 0);
		uint32_t id = (uint32_t)kv_num(o, "id", i);
		int64_t r = hostfs_export_add(id, root, &eo);
		if (r < 0) {
			um_log("hostfs: export %u (%s) failed: Darwin errno %lld", id, root, (long long)-r);
			continue;
		}
		ok++;
		if (um_verbose) {
			um_log("hostfs: export %u = %s%s%s%s (lookups via %s)", id, root, eo.case_insensitive ? " ci" : "",
			    eo.read_only ? " ro" : "", eo.sealed ? " sealed" : "",
			    hostfs_uses_openat2() ? "openat2" : "openat fallback");
		}
	}
	/* install the ops even without exports: hfs_root then fails with ENXIO instead of ENOSYS */
	hostfs_fill_ops(ops);
	uint64_t dpa, dsz;
	if (um_dax_window(&dpa, &dsz)) {
		ops->hfs_dax_map = hostfs_dax_map;
		ops->hfs_dax_unmap = um_dax_unmap;
	}
	if (n && !ok) {
		um_log("hostfs: no usable export");
	}
}

UM_HOST_MODULE(hostfs, 200, hostfs_install);
