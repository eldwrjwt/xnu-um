/*
 * xnu-um loader: Mach-O parsing (fat slices, load commands, fileset entries). No mapping here.
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#define _GNU_SOURCE
#include "loader.h"
#include "loader_int.h"
#include "macho_defs.h"
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

void um_seterr(char *err, size_t n, const char *fmt, ...)
{
	if (!err || !n)
		return;
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(err, n, fmt, ap);
	va_end(ap);
}

const char *um_filetype_name(uint32_t ft)
{
	switch (ft) {
	case MH_OBJECT: return "MH_OBJECT";
	case MH_EXECUTE: return "MH_EXECUTE";
	case MH_PRELOAD: return "MH_PRELOAD";
	case MH_DYLIB: return "MH_DYLIB";
	case MH_BUNDLE: return "MH_BUNDLE";
	case MH_KEXT_BUNDLE: return "MH_KEXT_BUNDLE";
	case MH_FILESET: return "MH_FILESET";
	default: return "MH_?";
	}
}

uint32_t um_host_cputype(void)
{
#if defined(__x86_64__)
	return CPU_TYPE_X86_64;
#elif defined(__aarch64__)
	return CPU_TYPE_ARM64;
#else
	return 0;
#endif
}

static uint32_t be32(const uint8_t *p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }
static uint64_t be64(const uint8_t *p) { return (uint64_t)be32(p) << 32 | be32(p + 4); }

/* in-bounds check for [off, off+len) within the file */
static int fin(const struct um_image *im, uint64_t off, uint64_t len)
{
	return off <= im->file_size && len <= im->file_size - off;
}

/* Parse the header at im->mh (inside im->file). 'sub' = fileset sub-image (fileoffs are absolute). */
int um_parse_header(struct um_image *im, char *err, size_t errlen)
{
	const uint8_t *f = im->file;
	uint64_t hoff = (uint64_t)(im->mh - f);
	if (!fin(im, hoff, sizeof(struct mach_header_64))) {
		um_seterr(err, errlen, "%s: truncated header", im->path);
		return -1;
	}
	struct mach_header_64 h;
	memcpy(&h, im->mh, sizeof(h));
	if (h.magic != MH_MAGIC_64) {
		um_seterr(err, errlen, "%s: not a 64-bit little-endian Mach-O (magic %#x)", im->path, h.magic);
		return -1;
	}
	im->cputype = h.cputype;
	im->cpusubtype = h.cpusubtype;
	im->filetype = h.filetype;
	im->flags = h.flags;
	im->arm64e = h.cputype == CPU_TYPE_ARM64 && (h.cpusubtype & CPU_SUBTYPE_MASK) == CPU_SUBTYPE_ARM64E;
	if (!fin(im, hoff + sizeof(h), h.sizeofcmds)) {
		um_seterr(err, errlen, "%s: load commands truncated", im->path);
		return -1;
	}
	const uint8_t *lc = im->mh + sizeof(h), *lend = lc + h.sizeofcmds;
	int have_mh = 0;
	for (uint32_t i = 0; i < h.ncmds; i++) {
		struct load_command c;
		if (lc + sizeof(c) > lend) goto bad;
		memcpy(&c, lc, sizeof(c));
		if (c.cmdsize < 8 || lc + c.cmdsize > lend) goto bad;
		switch (c.cmd) {
		case LC_SEGMENT_64: {
			struct segment_command_64 s;
			if (c.cmdsize < sizeof(s)) goto bad;
			memcpy(&s, lc, sizeof(s));
			if (im->nsegs >= UM_MAX_SEGS) {
				um_seterr(err, errlen, "%s: too many segments", im->path);
				return -1;
			}
			if (c.cmdsize < sizeof(s) + (uint64_t)s.nsects * sizeof(struct section_64)) goto bad;
			if ((im->nsegs & 15) == 0) {
				struct um_seg *ns = realloc(im->segs, (im->nsegs + 16) * sizeof(*ns));
				if (!ns) { um_seterr(err, errlen, "%s: out of memory", im->path); return -1; }
				im->segs = ns;
			}
			struct um_seg *g = &im->segs[im->nsegs++];
			memcpy(g->name, s.segname, 16);
			g->name[16] = 0;
			g->vmaddr = s.vmaddr; g->vmsize = s.vmsize;
			g->fileoff = s.fileoff; g->filesize = s.filesize;
			g->initprot = s.initprot; g->maxprot = s.maxprot;
			g->nsects = s.nsects;
			g->cmd = lc;
			if (s.filesize && !fin(im, s.fileoff, s.filesize)) {
				um_seterr(err, errlen, "%s: segment %s outside file", im->path, g->name);
				return -1;
			}
			if (s.filesize > s.vmsize) goto bad;
			/* the mach header lives in the segment that maps the header's file offset */
			if (!have_mh && s.filesize && s.fileoff <= hoff && hoff < s.fileoff + s.filesize) {
				im->mh_vmaddr = s.vmaddr + (hoff - s.fileoff);
				have_mh = 1;
			}
			break;
		}
		case LC_SYMTAB: {
			struct symtab_command s;
			if (c.cmdsize < sizeof(s)) goto bad;
			memcpy(&s, lc, sizeof(s));
			if (!fin(im, s.symoff, (uint64_t)s.nsyms * sizeof(struct nlist_64)) || !fin(im, s.stroff, s.strsize)) {
				um_seterr(err, errlen, "%s: symtab outside file", im->path);
				return -1;
			}
			im->symtab = f + s.symoff; im->nsyms = s.nsyms;
			im->strtab = (const char *)f + s.stroff; im->strsize = s.strsize;
			break;
		}
		case LC_DYSYMTAB:
			if (c.cmdsize < sizeof(struct dysymtab_command)) goto bad;
			im->dysymtab = lc;
			break;
		case LC_DYLD_INFO:
		case LC_DYLD_INFO_ONLY:
			if (c.cmdsize < sizeof(struct dyld_info_command)) goto bad;
			im->dyld_info = lc;
			{
				struct dyld_info_command d;
				memcpy(&d, lc, sizeof(d));
				if (d.export_size && fin(im, d.export_off, d.export_size) && !im->exports_trie) {
					im->exports_trie = f + d.export_off;
					im->exports_trie_size = d.export_size;
				}
			}
			break;
		case LC_DYLD_EXPORTS_TRIE:
		case LC_DYLD_CHAINED_FIXUPS: {
			struct linkedit_data_command d;
			if (c.cmdsize < sizeof(d)) goto bad;
			memcpy(&d, lc, sizeof(d));
			if (!fin(im, d.dataoff, d.datasize)) {
				um_seterr(err, errlen, "%s: linkedit data outside file", im->path);
				return -1;
			}
			if (c.cmd == LC_DYLD_EXPORTS_TRIE) {
				im->exports_trie = f + d.dataoff; im->exports_trie_size = d.datasize;
			} else {
				im->chained = f + d.dataoff; im->chained_size = d.datasize;
			}
			break;
		}
		case LC_ID_DYLIB:
		case LC_LOAD_DYLIB:
		case LC_LOAD_WEAK_DYLIB:
		case LC_REEXPORT_DYLIB:
		case LC_LAZY_LOAD_DYLIB:
		case LC_LOAD_UPWARD_DYLIB: {
			struct dylib_command d;
			if (c.cmdsize < sizeof(d)) goto bad;
			memcpy(&d, lc, sizeof(d));
			if (d.name_offset >= c.cmdsize || !memchr(lc + d.name_offset, 0, c.cmdsize - d.name_offset)) goto bad;
			const char *name = (const char *)lc + d.name_offset;
			if (c.cmd == LC_ID_DYLIB) {
				im->install_name = name;
			} else {
				if (im->ndylibs >= UM_MAX_DYLIBS) goto bad;
				im->dylibs[im->ndylibs++] = name;
			}
			break;
		}
		case LC_UUID:
			if (c.cmdsize >= sizeof(struct uuid_command)) {
				memcpy(im->uuid, lc + 8, 16);
				im->has_uuid = 1;
			}
			break;
		case LC_FILESET_ENTRY: {
			struct fileset_entry_command e;
			if (c.cmdsize < sizeof(e)) goto bad;
			memcpy(&e, lc, sizeof(e));
			if (e.entry_id >= c.cmdsize || !memchr(lc + e.entry_id, 0, c.cmdsize - e.entry_id)) goto bad;
			struct um_fileset_entry *n = realloc(im->fileset, (im->nfileset + 1) * sizeof(*n));
			if (!n) { um_seterr(err, errlen, "oom"); return -1; }
			im->fileset = n;
			n[im->nfileset].id = (const char *)lc + e.entry_id;
			n[im->nfileset].vmaddr = e.vmaddr;
			n[im->nfileset].fileoff = e.fileoff;
			n[im->nfileset].img = NULL;
			im->nfileset++;
			break;
		}
		default:
			break; /* LC_SEGMENT_SPLIT_INFO, LC_FUNCTION_STARTS, LC_UNIXTHREAD, ...: ignored */
		}
		lc += c.cmdsize;
	}
	/* mapped range */
	im->vmlo = UINT64_MAX; im->vmhi = 0;
	for (uint32_t i = 0; i < im->nsegs; i++) {
		struct um_seg *g = &im->segs[i];
		if (!g->vmsize || um_seg_is_pagezero(g))
			continue;
		if (g->vmaddr < im->vmlo) im->vmlo = g->vmaddr;
		if (g->vmaddr + g->vmsize > im->vmhi) im->vmhi = g->vmaddr + g->vmsize;
	}
	if (im->vmlo == UINT64_MAX) {
		um_seterr(err, errlen, "%s: no mapped segments", im->path);
		return -1;
	}
	if (!have_mh)
		im->mh_vmaddr = im->vmlo;
	return 0;
bad:
	um_seterr(err, errlen, "%s: malformed load command", im->path);
	return -1;
}

int um_seg_is_pagezero(const struct um_seg *g)
{
	return g->initprot == 0 && g->maxprot == 0 && g->filesize == 0 && strcmp(g->name, "__PAGEZERO") == 0;
}

static struct um_image *open_common(const uint8_t *buf, size_t len, const char *name, uint32_t arch,
                                    char *err, size_t errlen)
{
	int any = arch == UM_ARCH_ANY;
	if (!arch)
		arch = um_host_cputype();
	const uint8_t *slice = buf;
	size_t slen = len;
	if (len >= 8 && (be32(buf) == FAT_MAGIC || be32(buf) == FAT_MAGIC_64)) {
		int f64 = be32(buf) == FAT_MAGIC_64;
		uint32_t n = be32(buf + 4);
		size_t esz = f64 ? 32 : 20;
		slice = NULL;
		for (uint32_t i = 0; i < n && 8 + (i + 1) * esz <= len; i++) {
			const uint8_t *e = buf + 8 + i * esz;
			uint32_t ct = be32(e);
			uint64_t off = f64 ? be64(e + 8) : be32(e + 8);
			uint64_t sz = f64 ? be64(e + 16) : be32(e + 12);
			if ((any || ct == arch) && off <= len && sz <= len - off) {
				slice = buf + off; slen = sz;
				break;
			}
		}
		if (!slice) {
			um_seterr(err, errlen, "%s: no slice for cputype %#x in fat file", name, arch);
			return NULL;
		}
	}
	struct um_image *im = calloc(1, sizeof(*im));
	if (!im) {
		um_seterr(err, errlen, "oom");
		return NULL;
	}
	im->path = strdup(name ? name : "<mem>");
	im->file = slice;
	im->file_size = slen;
	im->mh = slice;
	if (um_parse_header(im, err, errlen))
		goto fail;
	if (!any && im->cputype != arch) {
		um_seterr(err, errlen, "%s: cputype %#x, expected %#x", name, im->cputype, arch);
		goto fail;
	}
	for (uint32_t i = 0; i < im->nfileset; i++) {
		struct um_fileset_entry *e = &im->fileset[i];
		struct um_image *s = calloc(1, sizeof(*s));
		if (!s || !fin(im, e->fileoff, sizeof(struct mach_header_64))) {
			um_seterr(err, errlen, "%s: bad fileset entry %s", name, e->id);
			free(s);
			goto fail;
		}
		s->path = e->id;
		s->file = slice;
		s->file_size = slen;
		s->mh = slice + e->fileoff;
		s->parent = im;
		if (um_parse_header(s, err, errlen)) {
			free(s);
			goto fail;
		}
		e->img = s;
	}
	return im;
fail:
	free(im);
	return NULL;
}

struct um_image *um_image_open_mem(const void *buf, size_t len, const char *name, uint32_t arch,
                                   char *err, size_t errlen)
{
	return open_common(buf, len, name, arch, err, errlen);
}

struct um_image *um_image_open(const char *path, uint32_t arch, char *err, size_t errlen)
{
	char snap[4096];
	const char *mp = um_image_snapshot(path, snap, sizeof(snap)) ? path : snap;
	int fd = open(mp, O_RDONLY | O_CLOEXEC);
	if (fd < 0) {
		um_seterr(err, errlen, "%s: %s", path, strerror(errno));
		return NULL;
	}
	struct stat st;
	if (fstat(fd, &st) || st.st_size <= 0) {
		um_seterr(err, errlen, "%s: cannot stat or empty", path);
		close(fd);
		return NULL;
	}
	void *p = mmap(NULL, (size_t)st.st_size, PROT_READ, MAP_PRIVATE, fd, 0);
	close(fd);
	if (p == MAP_FAILED) {
		um_seterr(err, errlen, "%s: mmap: %s", path, strerror(errno));
		return NULL;
	}
	struct um_image *im = open_common(p, (size_t)st.st_size, path, arch, err, errlen);
	if (!im) {
		munmap(p, (size_t)st.st_size);
		return NULL;
	}
	im->file_path = strdup(mp);
	for (uint32_t k = 0; k < im->nfileset; k++)
		if (im->fileset[k].img)
			im->fileset[k].img->file_path = im->file_path;
	um_filemap_add(p, (uint64_t)st.st_size, im->file_path);
	return im;
}
