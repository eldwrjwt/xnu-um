/*
 * umld-inspect: parse a Mach-O (incl. MH_FILESET kernel collections) with the xnu-um loader,
 * list segments / dylibs / fileset entries, decode every chained fixup from the file (no mapping),
 * and optionally load + apply all fixups into anonymous memory (never executes image code).
 *
 *   umld-inspect [-v] [--load] [--sym NAME]... file
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#include "fixups.h"
#include "loader.h"
#include "loader_int.h"
#include "macho_defs.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

struct fctx {
	struct um_image *im;
	uint64_t n_rebase, n_bind, n_auth, n_bad_target, by_fmt[16], by_key[4];
	uint64_t min_t, max_t;
};

static uint8_t *fmem(void *v, uint64_t off, uint64_t len)
{
	struct fctx *c = v;
	struct um_image *im = c->im;
	uint64_t vm = im->mh_vmaddr + off;
	for (uint32_t i = 0; i < im->nsegs; i++) {
		struct um_seg *g = &im->segs[i];
		if (vm >= g->vmaddr && vm + len <= g->vmaddr + g->filesize)
			return (uint8_t *)(im->file + g->fileoff + (vm - g->vmaddr));
	}
	return NULL;
}

static int fcount(void *v, uint64_t off, uint8_t *loc, const struct um_cfix *f)
{
	struct fctx *c = v;
	(void)off; (void)loc;
	c->by_fmt[f->format & 15]++;
	if (f->kind == UM_CFIX_BIND) {
		c->n_bind++;
	} else {
		c->n_rebase++;
		uint64_t vm;
		switch (f->target_kind) {
		case UM_CT_VMADDR: vm = f->target; break;
		case UM_CT_OFFSET:
		case UM_CT_CACHE_LEVEL: vm = c->im->mh_vmaddr + f->target; break;
		case UM_CT_SEGMENT: vm = f->seg_index < c->im->nsegs ? c->im->segs[f->seg_index].vmaddr + f->target : 0; break;
		default: vm = 0;
		}
		if (f->target_kind == UM_CT_CACHE_LEVEL && f->cache_level) {
			/* other-collection target: not checkable here */
		} else if (vm < c->im->vmlo || vm > c->im->vmhi) {
			c->n_bad_target++;
		}
		if (vm < c->min_t) c->min_t = vm;
		if (vm > c->max_t) c->max_t = vm;
	}
	if (f->auth) {
		c->n_auth++;
		c->by_key[f->key & 3]++;
	}
	return 0;
}

static void dump(struct um_image *im, int verbose, const char *ind)
{
	printf("%s%s: %s cputype %#x sub %#x%s ncmds-segs %u, vm [%#llx, %#llx) mh@%#llx\n", ind, im->path,
	       um_filetype_name(im->filetype), im->cputype, im->cpusubtype, im->arm64e ? " (arm64e)" : "", im->nsegs,
	       (unsigned long long)im->vmlo, (unsigned long long)im->vmhi, (unsigned long long)im->mh_vmaddr);
	if (verbose) {
		for (uint32_t i = 0; i < im->nsegs; i++) {
			struct um_seg *g = &im->segs[i];
			printf("%s  seg %-16s vm %#14llx size %#10llx file %#10llx+%#llx prot %u/%u\n", ind, g->name,
			       (unsigned long long)g->vmaddr, (unsigned long long)g->vmsize,
			       (unsigned long long)g->fileoff, (unsigned long long)g->filesize, g->initprot, g->maxprot);
		}
		for (uint32_t i = 0; i < im->ndylibs; i++)
			printf("%s  dylib[%u] %s\n", ind, i + 1, im->dylibs[i]);
	}
	printf("%s  symtab %u syms, exports-trie %u bytes, chained %u bytes, dyld_info %s, dysymtab %s%s%s\n", ind,
	       im->nsyms, im->exports_trie_size, im->chained_size, im->dyld_info ? "yes" : "no",
	       im->dysymtab ? "yes" : "no", im->install_name ? ", id " : "", im->install_name ? im->install_name : "");
	if (im->chained) {
		struct dyld_chained_fixups_header h;
		memcpy(&h, im->chained, sizeof(h));
		struct fctx c = { .im = im, .min_t = UINT64_MAX };
		uint64_t n = 0;
		int r = um_cfix_walk(im->chained + h.starts_offset, im->chained_size - h.starts_offset, fmem, fcount, &c, &n);
		printf("%s  chained fixups: walk=%d total=%llu rebase=%llu bind=%llu auth=%llu (IA %llu IB %llu DA %llu DB %llu) imports=%u fmt=%u\n",
		       ind, r, (unsigned long long)n, (unsigned long long)c.n_rebase, (unsigned long long)c.n_bind,
		       (unsigned long long)c.n_auth, (unsigned long long)c.by_key[0], (unsigned long long)c.by_key[1],
		       (unsigned long long)c.by_key[2], (unsigned long long)c.by_key[3], h.imports_count, h.imports_format);
		for (int k = 0; k < 16; k++)
			if (c.by_fmt[k])
				printf("%s    format %d (%s): %llu\n", ind, k, um_cfix_format_name((uint16_t)k), (unsigned long long)c.by_fmt[k]);
		if (c.n_rebase)
			printf("%s    rebase targets in [%#llx, %#llx], outside image: %llu\n", ind, (unsigned long long)c.min_t,
			       (unsigned long long)c.max_t, (unsigned long long)c.n_bad_target);
		if (verbose)
			for (uint32_t i = 0; i < h.imports_count && i < 10; i++) {
				struct um_cimport ci;
				if (!um_cfix_import(im->chained, im->chained_size, i, &ci))
					printf("%s    import[%u] ord %d %s%s addend %lld\n", ind, i, ci.lib_ordinal, ci.name,
					       ci.weak ? " (weak)" : "", (long long)ci.addend);
			}
	}
}

int main(int argc, char **argv)
{
	int verbose = 0, load = 0, nsym = 0;
	const char *syms[32], *path = NULL;
	for (int i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "-v")) verbose = 1;
		else if (!strcmp(argv[i], "--load")) load = 1;
		else if (!strcmp(argv[i], "--sym") && i + 1 < argc && nsym < 32) syms[nsym++] = argv[++i];
		else path = argv[i];
	}
	if (!path) {
		fprintf(stderr, "usage: umld-inspect [-v] [--load] [--sym NAME]... file\n");
		return 2;
	}
	char err[512];
	struct um_image *im = um_image_open(path, UM_ARCH_ANY, err, sizeof(err));
	if (!im) {
		fprintf(stderr, "umld-inspect: %s\n", err);
		return 1;
	}
	dump(im, verbose, "");
	if (im->nfileset) {
		printf("fileset: %u entries\n", im->nfileset);
		for (uint32_t i = 0; i < im->nfileset; i++) {
			struct um_fileset_entry *e = &im->fileset[i];
			if (verbose || i < 8 || i + 3 >= im->nfileset)
				printf("  [%3u] %-60s vm %#llx file %#llx %s segs %u syms %u%s\n", i, e->id,
				       (unsigned long long)e->vmaddr, (unsigned long long)e->fileoff,
				       um_filetype_name(e->img->filetype), e->img->nsegs, e->img->nsyms,
				       e->img->chained ? " (own chained fixups)" : "");
			else if (i == 8)
				printf("  ... (-v for all)\n");
			if (e->img->chained)
				dump(e->img, 0, "      ");
		}
	}
	if (load) {
		struct um_load_opts o = { .allow_undefined = 1, .no_protect = 1, .pac = UM_PAC_RAW, .verbose = 1 };
		if (um_image_load(im, &o, err, sizeof(err))) {
			fprintf(stderr, "umld-inspect: load failed: %s\n", err);
			return 1;
		}
		printf("loaded at %p slide %#llx, %llu fixups applied\n", (void *)im->base, (unsigned long long)im->slide,
		       (unsigned long long)im->nfixups);
	}
	for (int i = 0; i < nsym; i++) {
		uint64_t v = um_image_sym(im, syms[i]);
		printf("sym %s = %#llx%s\n", syms[i], (unsigned long long)v, load ? " (runtime)" : " (unslid)");
	}
	return 0;
}
