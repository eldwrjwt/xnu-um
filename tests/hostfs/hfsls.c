/*
 * hfsls: list a hostfs export THROUGH the hostfs backend (the same ops the XNU kernel uses).
 * Output, one line per object, sorted by readdir order of each directory:
 *   <path> <type> mode=0<oct> uid=<n> gid=<n> flags=0x<hex> size=<n> nlink=<n> rdev=0x<hex> ino=<n>
 *          [xattrs=name:len,...] [-> target] [fnv=<hash of data>]
 * Usage: hfsls [-i] <export-dir>      (-i: case-insensitive export)
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#define _GNU_SOURCE
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "hostfs.h"
#include "hostfs_darwin.h"

static int errors;

static const char *
tname(uint32_t mode)
{
	switch (mode & D_S_IFMT) {
	case D_S_IFDIR: return "dir";
	case D_S_IFREG: return "file";
	case D_S_IFLNK: return "link";
	case D_S_IFCHR: return "char";
	case D_S_IFBLK: return "block";
	case D_S_IFIFO: return "fifo";
	case D_S_IFSOCK: return "socket";
	default: return "?";
	}
}

static void
show(um_hfd_t h, const char *path, const struct um_hfs_attr *a)
{
	char buf[65536];
	int64_t r;
	printf("%s %s mode=0%o uid=%u gid=%u flags=0x%x size=%" PRIu64 " nlink=%" PRIu64 " rdev=0x%x ino=%" PRIu64,
	    path, tname(a->mode), a->mode & 07777, a->uid, a->gid, a->flags, a->size, a->nlink, a->rdev, a->ino);
	r = hostfs_listxattr(h, buf, sizeof(buf));
	if (r > 0) {
		printf(" xattrs=");
		for (int64_t off = 0; off < r;) {
			int64_t vl = hostfs_getxattr(h, buf + off, NULL, 0);
			printf("%s%s:%" PRId64, off ? "," : "", buf + off, vl);
			off += (int64_t)strlen(buf + off) + 1;
		}
	}
	if ((a->mode & D_S_IFMT) == D_S_IFLNK) {
		r = hostfs_readlink(h, buf, sizeof(buf) - 1);
		if (r >= 0) {
			buf[r] = 0;
			printf(" -> %s", buf);
		}
	}
	if ((a->mode & D_S_IFMT) == D_S_IFREG) {
		uint64_t off = 0;
		uint32_t fnv = 2166136261u;
		while ((r = hostfs_read(h, off, buf, sizeof(buf))) > 0) {
			for (int64_t i = 0; i < r; i++) {
				fnv = (fnv ^ (unsigned char)buf[i]) * 16777619u;
			}
			off += (uint64_t)r;
		}
		if (r < 0) {
			errors++;
		}
		printf(" fnv=%08x", fnv);
	}
	printf("\n");
}

static void
walk(um_hfd_t dir, const char *path)
{
	static char buf[65536];
	uint64_t cookie = 0;
	int64_t r;
	char **names = NULL;
	size_t n = 0;
	while ((r = hostfs_readdir(dir, &cookie, buf, sizeof(buf))) > 0) {
		for (int64_t off = 0; off < r;) {
			struct um_hfs_dirent *de = (struct um_hfs_dirent *)(buf + off);
			off += de->reclen;
			if (!strcmp(de->name, ".") || !strcmp(de->name, "..")) {
				continue;
			}
			names = realloc(names, (n + 1) * sizeof(*names));
			names[n++] = strdup(de->name);
		}
	}
	if (r < 0) {
		fprintf(stderr, "readdir %s: %" PRId64 "\n", path, r);
		errors++;
	}
	for (size_t i = 0; i < n; i++) {
		for (size_t j = i + 1; j < n; j++) {
			if (strcmp(names[j], names[i]) < 0) {
				char *t = names[i];
				names[i] = names[j];
				names[j] = t;
			}
		}
	}
	for (size_t i = 0; i < n; i++) {
		char p[4096];
		um_hfd_t h;
		struct um_hfs_attr a;
		snprintf(p, sizeof(p), "%s/%s", strcmp(path, "/") ? path : "", names[i]);
		if ((r = hostfs_lookup(dir, names[i], 0, &h, &a)) != 0) {
			fprintf(stderr, "lookup %s: %" PRId64 "\n", p, r);
			errors++;
			continue;
		}
		show(h, p, &a);
		if ((a.mode & D_S_IFMT) == D_S_IFDIR) {
			walk(h, p);
		}
		hostfs_close(h);
		free(names[i]);
	}
	free(names);
}

int
main(int argc, char **argv)
{
	struct hostfs_export_opts o;
	struct um_hfs_attr a;
	um_hfd_t root;
	int ai = 1;
	memset(&o, 0, sizeof(o));
	if (argc > 1 && !strcmp(argv[1], "-i")) {
		o.case_insensitive = 1;
		ai++;
	}
	if (ai >= argc) {
		fprintf(stderr, "usage: hfsls [-i] <export-dir>\n");
		return 2;
	}
	if (hostfs_export_add(0, argv[ai], &o) || hostfs_root(0, &root) || hostfs_getattr(root, &a)) {
		fprintf(stderr, "cannot open export %s\n", argv[ai]);
		return 2;
	}
	show(root, "/", &a);
	walk(root, "/");
	hostfs_close(root);
	if (hostfs_open_handles() != 0) {
		fprintf(stderr, "handle leak: %" PRIu64 "\n", hostfs_open_handles());
		errors++;
	}
	return errors ? 1 : 0;
}
