/*
 * xnu-um loader: mapping, protections, image registry, symbol lookup and bind resolution.
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#define _GNU_SOURCE
#include "fixups.h"
#include "loader.h"
#include "loader_int.h"
#include "macho_defs.h"
#include <errno.h>
#include <fcntl.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#define MACHO_PAGE 0x4000ull  /* arm64 Mach-O segment alignment; x86_64 images use 4 KiB but 16 KiB is safe */

static struct um_image *g_images, *g_images_tail;
static const struct um_hostsym *g_host[16];
static size_t g_host_n[16];
static unsigned g_nhost;

/* executable ranges, read lock-free from signal handlers */
#define MAX_XRANGES 1024
static struct { uint64_t lo, hi; } g_xr[MAX_XRANGES];
static _Atomic unsigned g_nxr;

struct um_image *um_images(void) { return g_images; }

void um_loader_add_hostsyms(const struct um_hostsym *tab, size_t n)
{
	if (g_nhost < 16) {
		g_host[g_nhost] = tab;
		g_host_n[g_nhost] = n;
		g_nhost++;
	}
}

int um_addr_in_image_text(uint64_t a)
{
	unsigned n = atomic_load_explicit(&g_nxr, memory_order_acquire);
	for (unsigned i = 0; i < n; i++)
		if (a >= g_xr[i].lo && a < g_xr[i].hi)
			return 1;
	return 0;
}

static void add_xrange(uint64_t lo, uint64_t hi)
{
	unsigned n = atomic_load(&g_nxr);
	if (n >= MAX_XRANGES)
		return;
	g_xr[n].lo = lo;
	g_xr[n].hi = hi;
	atomic_store_explicit(&g_nxr, n + 1, memory_order_release);
}

/* ---------------- symbols ---------------- */

static uint32_t fnv(const char *s)
{
	uint32_t h = 2166136261u;
	while (*s)
		h = (h ^ (uint8_t)*s++) * 16777619u;
	return h;
}

static int sym_defined(const struct nlist_64 *n)
{
	if (n->n_type & N_STAB)
		return 0;
	if (!(n->n_type & N_EXT) || (n->n_type & N_PEXT))
		return 0;
	uint8_t t = n->n_type & N_TYPE;
	return t == N_SECT || t == N_ABS || t == N_INDR;
}

static void build_hash(struct um_image *im)
{
	uint32_t cnt = 0;
	for (uint32_t i = 0; i < im->nsyms; i++) {
		struct nlist_64 n;
		memcpy(&n, im->symtab + (uint64_t)i * sizeof(n), sizeof(n));
		cnt += sym_defined(&n);
	}
	uint32_t sz = 16;
	while (sz < cnt * 2)
		sz <<= 1;
	im->hash = calloc(sz, sizeof(uint32_t));
	if (!im->hash)
		return;
	im->hash_size = sz;
	for (uint32_t i = 0; i < im->nsyms; i++) {
		struct nlist_64 n;
		memcpy(&n, im->symtab + (uint64_t)i * sizeof(n), sizeof(n));
		if (!sym_defined(&n) || n.n_strx >= im->strsize)
			continue;
		uint32_t h = fnv(im->strtab + n.n_strx) & (sz - 1);
		while (im->hash[h])
			h = (h + 1) & (sz - 1);
		im->hash[h] = i + 1;
	}
}

static uint64_t symtab_lookup(struct um_image *im, const char *name, int *found)
{
	*found = 0;
	if (!im->nsyms)
		return 0;
	if (!im->hash)
		build_hash(im);
	if (!im->hash)
		return 0;
	uint32_t h = fnv(name) & (im->hash_size - 1);
	while (im->hash[h]) {
		struct nlist_64 n;
		memcpy(&n, im->symtab + (uint64_t)(im->hash[h] - 1) * sizeof(n), sizeof(n));
		if (strcmp(im->strtab + n.n_strx, name) == 0) {
			*found = 1;
			switch (n.n_type & N_TYPE) {
			case N_ABS: return n.n_value;
			case N_INDR:
				if (n.n_value < im->strsize)
					return um_sym_lookup(im->strtab + n.n_value);
				*found = 0;
				return 0;
			default: return n.n_value + im->slide;
			}
		}
		h = (h + 1) & (im->hash_size - 1);
	}
	return 0;
}

static struct um_image *find_dylib(const char *install_name)
{
	for (struct um_image *i = g_images; i; i = i->next)
		if (i->install_name && strcmp(i->install_name, install_name) == 0)
			return i;
	return NULL;
}

static uint64_t image_sym(struct um_image *im, const char *name, int *found, unsigned depth)
{
	*found = 0;
	if (depth > 8)
		return 0;
	for (uint32_t k = 0; k < im->nfileset; k++) {
		if (im->fileset[k].img) {
			uint64_t v = image_sym(im->fileset[k].img, name, found, depth + 1);
			if (*found)
				return v;
		}
	}
	if (im->exports_trie) {
		struct um_export e;
		if (um_trie_lookup(im->exports_trie, im->exports_trie_size, name, &e) == 0) {
			if (e.flags & EXPORT_SYMBOL_FLAGS_REEXPORT) {
				if (e.other == 0 || e.other > im->ndylibs)
					return 0;
				struct um_image *t = find_dylib(im->dylibs[e.other - 1]);
				const char *nm = (e.import_name && *e.import_name) ? e.import_name : name;
				if (t)
					return image_sym(t, nm, found, depth + 1);
				return 0;
			}
			*found = 1;
			if ((e.flags & EXPORT_SYMBOL_FLAGS_KIND_MASK) == EXPORT_SYMBOL_FLAGS_KIND_ABSOLUTE)
				return e.address;
			return um_image_mh_rt(im) + e.address;
		}
	}
	return symtab_lookup(im, name, found);
}

uint64_t um_image_local_def(struct um_image *im, const char *name)
{
	for (uint32_t i = 0; im->symtab && i < im->nsyms; i++) {
		struct nlist_64 n;
		memcpy(&n, im->symtab + (uint64_t)i * sizeof(n), sizeof(n));
		if (!(n.n_type & N_STAB) && (n.n_type & N_TYPE) == N_SECT && n.n_strx < im->strsize &&
		    !strcmp(im->strtab + n.n_strx, name))
			return n.n_value;
	}
	return 0;
}

/* per-image address-sorted index of N_SECT symbols (built lazily) for exact address -> name */
struct addr_ent { uint64_t va; uint32_t strx; };
static int addr_cmp(const void *a, const void *b)
{
	const struct addr_ent *x = a, *y = b;
	return x->va < y->va ? -1 : x->va > y->va;
}

const char *um_sym_at(uint64_t a)
{
	struct um_image *im = um_image_for_addr(a);
	if (!im || !im->symtab)
		return NULL;
	if (!im->addr_index) {
		struct addr_ent *v = malloc(sizeof(*v) * (im->nsyms ? im->nsyms : 1));
		uint32_t k = 0;
		if (!v)
			return NULL;
		for (uint32_t i = 0; i < im->nsyms; i++) {
			struct nlist_64 n;
			memcpy(&n, im->symtab + (uint64_t)i * sizeof(n), sizeof(n));
			if ((n.n_type & N_STAB) || (n.n_type & N_TYPE) != N_SECT || n.n_strx >= im->strsize)
				continue;
			v[k].va = n.n_value;
			v[k++].strx = n.n_strx;
		}
		qsort(v, k, sizeof(*v), addr_cmp);
		im->addr_index = v;
		im->naddr_index = k;
	}
	const struct addr_ent *v = im->addr_index;
	uint64_t key = a - im->slide;
	uint32_t lo = 0, hi = im->naddr_index;
	while (lo < hi) {
		uint32_t mid = lo + (hi - lo) / 2;
		if (v[mid].va < key) lo = mid + 1; else hi = mid;
	}
	/* several symbols at one address (identical code folding, pad-slot aliases): prefer a '_' name, and
	   among those one that is not a _RESERVED* pad slot (P-G5: OSMetaClassBase::Dispatch shares its
	   address with _RESERVEDOSMetaClassBase3) */
	const char *best = NULL;
	int bestrank = -1;
	for (uint32_t i = lo; i < im->naddr_index && v[i].va == key; i++) {
		const char *nm = im->strtab + v[i].strx;
		int rank = (nm[0] == '_') * 2 + !strstr(nm, "_RESERVED");
		if (rank > bestrank) { best = nm; bestrank = rank; }
	}
	return best;
}

uint64_t um_image_sym(struct um_image *im, const char *name)
{
	int f;
	return image_sym(im, name, &f, 0);
}

static uint64_t host_lookup(const char *name, int *found)
{
	*found = 0;
	for (unsigned t = 0; t < g_nhost; t++)
		for (size_t i = 0; i < g_host_n[t]; i++)
			if (strcmp(g_host[t][i].name, name) == 0) {
				*found = 1;
				return g_host[t][i].addr;
			}
	return 0;
}

static uint64_t flat_lookup(const char *name, int *found)
{
	for (struct um_image *i = g_images; i; i = i->next) {
		if (i->parent)
			continue; /* searched through their fileset parent */
		uint64_t v = image_sym(i, name, found, 0);
		if (*found)
			return v;
	}
	return host_lookup(name, found);
}

uint64_t um_sym_lookup(const char *name)
{
	int f;
	return flat_lookup(name, &f);
}

/* Classic (non-chained) images that use lazy binding import dyld_stub_binder for the
 * __stub_helper path.  The loader performs every lazy bind eagerly, so the binder can never be
 * reached; it resolves to a trap that reports the bug instead of failing the load. */
static void lazy_binder_unreachable(void)
{
	static const char msg[] = "xnu-um loader: dyld_stub_binder reached (lazy bind not applied)\n";
	if (write(2, msg, sizeof(msg) - 1) < 0) {
	}
	abort();
}

int um_resolve(struct um_image *im, int32_t ord, const char *name, int weak, uint64_t *out)
{
	int found = 0;
	uint64_t v = 0;
	(void)weak;
	if (ord == BIND_SPECIAL_DYLIB_SELF) {
		v = image_sym(im, name, &found, 0);
		if (!found)
			v = flat_lookup(name, &found);
	} else if (ord == BIND_SPECIAL_DYLIB_MAIN_EXECUTABLE) {
		if (g_images)
			v = image_sym(g_images, name, &found, 0);
		if (!found)
			v = flat_lookup(name, &found);
	} else if (ord < 0) {
		v = flat_lookup(name, &found);
	} else if ((uint32_t)ord <= im->ndylibs) {
		struct um_image *t = find_dylib(im->dylibs[ord - 1]);
		if (t)
			v = image_sym(t, name, &found, 0);
		if (!found) /* dylib not loaded as an image: the host (or any image) provides it */
			v = host_lookup(name, &found);
		if (!found)
			v = flat_lookup(name, &found);
	} else {
		return -1;
	}
	if (!found && !strcmp(name, "dyld_stub_binder")) {
		v = (uint64_t)(uintptr_t)lazy_binder_unreachable;
		found = 1;
	}
	*out = found ? v : 0;
	return found ? 0 : -1;
}

struct um_image *um_image_for_addr(uint64_t a)
{
	struct um_image *best = NULL;
	for (struct um_image *i = g_images; i; i = i->next) {
		uint64_t lo = i->vmlo + i->slide;   /* run address of base (= base unless run_delta) */
		if (i->base && a >= lo && a < lo + (i->vmhi - i->vmlo))
			best = i; /* fileset sub-images come after their parent: most specific wins */
	}
	return best;
}

void *um_run_ptr(uint64_t run, uint64_t len)
{
	for (struct um_image *i = g_images; i; i = i->next) {
		uint64_t lo = i->vmlo + i->slide;
		if (i->base && run >= lo && run - lo <= i->map_size && len <= i->map_size - (run - lo))
			return i->base + (run - lo);
	}
	return NULL;
}

const char *um_image_addr_to_sym(struct um_image *im, uint64_t a, uint64_t *off)
{
	const char *best = NULL;
	uint64_t bv = 0;
	for (uint32_t i = 0; i < im->nsyms; i++) {
		struct nlist_64 n;
		memcpy(&n, im->symtab + (uint64_t)i * sizeof(n), sizeof(n));
		if ((n.n_type & N_STAB) || (n.n_type & N_TYPE) != N_SECT || n.n_strx >= im->strsize)
			continue;
		uint64_t v = n.n_value + im->slide;
		if (v <= a && (!best || v > bv)) {
			best = im->strtab + n.n_strx;
			bv = v;
		}
	}
	if (best && off)
		*off = a - bv;
	return best;
}

/* ---------------- mapping ---------------- */

static void *anon_alloc(void *ctx, uint64_t size, uint64_t align, void *hint, uint64_t *pa)
{
	(void)ctx;
	*pa = 0;
	uint64_t total = size + align;
	int fl = MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE;
	void *p = MAP_FAILED;
	if (hint) {
		p = mmap(hint, size, PROT_READ | PROT_WRITE, fl | MAP_FIXED_NOREPLACE, -1, 0);
		if (p != MAP_FAILED && ((uintptr_t)p & (align - 1))) {
			munmap(p, size);
			p = MAP_FAILED;
		}
		if (p != MAP_FAILED)
			return p;
	}
	p = mmap(hint, total, PROT_READ | PROT_WRITE, fl, -1, 0);
	if (p == MAP_FAILED)
		return NULL;
	uintptr_t a = ((uintptr_t)p + align - 1) & ~(uintptr_t)(align - 1);
	if (a > (uintptr_t)p)
		munmap(p, a - (uintptr_t)p);
	uintptr_t e = (uintptr_t)p + total, ae = a + size;
	if (e > ae)
		munmap((void *)ae, e - ae);
	return (void *)a;
}

static int prot_of(uint32_t vmprot)
{
	int p = 0;
	if (vmprot & VM_PROT_READ) p |= PROT_READ;
	if (vmprot & VM_PROT_WRITE) p |= PROT_WRITE;
	if (vmprot & VM_PROT_EXECUTE) p |= PROT_EXEC;
	return p;
}

/* A segment whose sections hold instructions is mapped executable even if its initprot lacks X.
 * The XNU x86_64 link gives __HIB (hibernation/low-level text: ___bzero, ___memcpy, ...) rw- and a
 * booter maps the kernel RWX anyway; the kernel tightens protections itself later (kmem_protect
 * works on image ranges). */
static int seg_has_code(const struct um_seg *g)
{
	const struct section_64 *sc = (const struct section_64 *)((const struct segment_command_64 *)g->cmd + 1);
	for (uint32_t i = 0; g->cmd && i < g->nsects; i++) {
		struct section_64 x;
		memcpy(&x, &sc[i], sizeof(x));
		if (x.size && (x.flags & (S_ATTR_PURE_INSTRUCTIONS | S_ATTR_SOME_INSTRUCTIONS)))
			return 1;
	}
	return 0;
}

static int set_protections(struct um_image *im, int rwx, char *err, size_t errlen)
{
	uint64_t hp = (uint64_t)sysconf(_SC_PAGESIZE);
	uint64_t npages = (im->vmhi - im->vmlo + hp - 1) / hp;
	uint8_t *pp = calloc(npages, 1);
	if (!pp)
		return -1;
	for (uint32_t i = 0; i < im->nsegs; i++) {
		struct um_seg *g = &im->segs[i];
		if (!g->vmsize || um_seg_is_pagezero(g))
			continue;
		uint64_t a = (g->vmaddr - im->vmlo) / hp, b = (g->vmaddr + g->vmsize - im->vmlo + hp - 1) / hp;
		for (uint64_t k = a; k < b && k < npages; k++)
			pp[k] |= (uint8_t)(prot_of(g->initprot) | (seg_has_code(g) ? PROT_READ | PROT_EXEC : 0) |
			                   (rwx && strcmp(g->name, "__LINKEDIT") ? PROT_READ | PROT_WRITE | PROT_EXEC : 0));
	}
	for (uint64_t k = 0; k < npages;) {
		uint64_t j = k;
		while (j < npages && pp[j] == pp[k])
			j++;
		if (mprotect(im->base + k * hp, (j - k) * hp, pp[k])) {
			um_seterr(err, errlen, "%s: mprotect: %s", im->path, strerror(errno));
			free(pp);
			return -1;
		}
		if (pp[k] & PROT_EXEC)
			add_xrange((uint64_t)(uintptr_t)(im->base + k * hp), (uint64_t)(uintptr_t)(im->base + j * hp));
		k = j;
	}
	free(pp);
	if (im->island_size) {
		if (mprotect(im->island, im->island_size, PROT_READ | PROT_EXEC)) {
			um_seterr(err, errlen, "%s: mprotect island: %s", im->path, strerror(errno));
			return -1;
		}
		add_xrange((uint64_t)(uintptr_t)im->island, (uint64_t)(uintptr_t)(im->island + im->island_size));
	}
	return 0;
}

void um_image_file_dontneed(struct um_image *im)
{
	uintptr_t hp = (uintptr_t)sysconf(_SC_PAGESIZE), a = (uintptr_t)im->file, lo = a & ~(hp - 1);
	if (im->file && im->file_size)
		madvise((void *)lo, (a + im->file_size - lo + hp - 1) & ~(hp - 1), MADV_DONTNEED);
}

/*
 * Share read-only segments with the host page cache (um_load_opts.share_file): every whole page of a segment without
 * VM_PROT_WRITE whose loaded bytes equal the file's is replaced by a private mapping of the file at the same
 * address (pages that fixups or header sliding changed stay in the allocation). The protections are set afterwards
 * as usual; a later write to a shared page copies it (MAP_PRIVATE). Only thin files (the image is the whole file).
 */
static void share_file_pages(struct um_image *im)
{
	uint64_t hp = (uint64_t)sysconf(_SC_PAGESIZE);
	int fd = im->file_path ? open(im->file_path, O_RDONLY | O_CLOEXEC) : -1;
	struct stat st;
	if (fd < 0)
		return;
	if (fstat(fd, &st) || (uint64_t)st.st_size != im->file_size) {
		close(fd);
		return;
	}
	for (uint32_t i = 0; i < im->nsegs; i++) {
		const struct um_seg *g = &im->segs[i];
		if (!g->filesize || (g->initprot & VM_PROT_WRITE) || um_seg_is_pagezero(g) ||
		    ((g->vmaddr - g->fileoff) & (hp - 1)) || g->fileoff + g->filesize > im->file_size)
			continue;
		uint64_t lo = (g->vmaddr + hp - 1) & ~(hp - 1), hi = (g->vmaddr + g->filesize) & ~(hp - 1);
		for (uint64_t va = lo; va < hi;) {
			uint8_t *h = um_image_ptr(im, va, hp);
			const uint8_t *f = im->file + g->fileoff + (va - g->vmaddr);
			if (!h || memcmp(h, f, hp)) {
				va += hp;
				continue;
			}
			uint64_t end = va + hp;
			while (end < hi && !memcmp(um_image_ptr(im, end, hp), im->file + g->fileoff + (end - g->vmaddr), hp))
				end += hp;
			uint64_t off = g->fileoff + (va - g->vmaddr);
			if (mmap(h, end - va, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_FIXED, fd, (off_t)off) != MAP_FAILED) {
				struct um_file_run *r = realloc(im->frun, (im->nfrun + 1) * sizeof(*r));
				if (r) {
					im->frun = r;
					im->frun[im->nfrun++] = (struct um_file_run){ h, end - va, off };
				}
				um_filemap_add(h, end - va, im->file_path);
			}
			va = end;
		}
	}
	close(fd);   /* the mappings keep the file */
}

/* kxld semantics: a linked kext's in-memory symtab carries final addresses (OSKext and
 * backtraces read it).  Only the mapped __LINKEDIT copy changes; im->symtab (file) stays unslid. */
static void slide_symtab(struct um_image *im)
{
	const struct um_seg *le = NULL;
	for (uint32_t i = 0; i < im->nsegs; i++)
		if (!strcmp(im->segs[i].name, "__LINKEDIT"))
			le = &im->segs[i];
	if (!le)
		return;
	uint64_t off = (uint64_t)(im->symtab - im->file);
	if (off < le->fileoff || off + (uint64_t)im->nsyms * sizeof(struct nlist_64) > le->fileoff + le->filesize)
		return;
	uint8_t *p = um_image_ptr(im, le->vmaddr + (off - le->fileoff), (uint64_t)im->nsyms * sizeof(struct nlist_64));
	if (!p)
		return;
	for (uint32_t i = 0; i < im->nsyms; i++) {
		struct nlist_64 n;
		memcpy(&n, p + (uint64_t)i * sizeof(n), sizeof(n));
		if ((n.n_type & N_STAB) || (n.n_type & N_TYPE) != N_SECT)
			continue;
		n.n_value += im->slide;
		memcpy(p + (uint64_t)i * sizeof(n), &n, sizeof(n));
	}
}

static void slide_header(struct um_image *im)
{
	uint8_t *mh = um_image_ptr(im, im->mh_vmaddr, sizeof(struct mach_header_64));
	if (!mh)
		return;
	struct mach_header_64 h;
	memcpy(&h, mh, sizeof(h));
	uint8_t *lc = mh + sizeof(h);
	for (uint32_t i = 0; i < h.ncmds; i++) {
		struct load_command c;
		memcpy(&c, lc, sizeof(c));
		if (c.cmd == LC_SEGMENT_64) {
			struct segment_command_64 s;
			memcpy(&s, lc, sizeof(s));
			int pagezero = strncmp(s.segname, "__PAGEZERO", 16) == 0 && s.initprot == 0 && s.filesize == 0;
			if (!pagezero) {
				s.vmaddr += im->slide;
				memcpy(lc, &s, sizeof(s));
				for (uint32_t k = 0; k < s.nsects; k++) {
					struct section_64 sc;
					uint8_t *sp = lc + sizeof(s) + k * sizeof(sc);
					memcpy(&sc, sp, sizeof(sc));
					sc.addr += im->slide;
					memcpy(sp, &sc, sizeof(sc));
				}
			}
		} else if (c.cmd == LC_FILESET_ENTRY) {
			struct fileset_entry_command e;
			memcpy(&e, lc, sizeof(e));
			e.vmaddr += im->slide;
			memcpy(lc, &e, sizeof(e));
		}
		lc += c.cmdsize;
	}
	if (im->filetype == MH_KEXT_BUNDLE && im->symtab)
		slide_symtab(im);
}

static int run_initializers(struct um_image *im)
{
	typedef void (*initfn)(int, const char **, const char **, const char **, void *);
	for (uint32_t i = 0; i < im->nsegs; i++) {
		const uint8_t *sp = (const uint8_t *)im->segs[i].cmd + sizeof(struct segment_command_64);
		for (uint32_t k = 0; k < im->segs[i].nsects; k++) {
			struct section_64 sc;
			memcpy(&sc, sp + k * sizeof(sc), sizeof(sc));
			uint32_t t = sc.flags & SECTION_TYPE;
			if (t == S_MOD_INIT_FUNC_POINTERS) {
				for (uint64_t off = 0; off + 8 <= sc.size; off += 8) {
					uint64_t fp;
					memcpy(&fp, um_image_ptr(im, sc.addr + off, 8), 8);
#if defined(__aarch64__)
					__asm__ volatile(".arch armv8.3-a\n\txpaci %0" : "+r"(fp)); /* signed with IA on arm64e */
#endif
					((initfn)(uintptr_t)fp)(0, NULL, NULL, NULL, NULL);
				}
			} else if (t == S_INIT_FUNC_OFFSETS) {
				for (uint64_t off = 0; off + 4 <= sc.size; off += 4) {
					uint32_t o32;
					memcpy(&o32, um_image_ptr(im, sc.addr + off, 4), 4);
					((initfn)(uintptr_t)(um_image_mh_rt(im) + o32))(0, NULL, NULL, NULL, NULL);
				}
			}
		}
	}
	return 0;
}

int um_image_load(struct um_image *im, const struct um_load_opts *o, char *err, size_t errlen)
{
	static const struct um_load_opts defo;
	if (!o)
		o = &defo;
	if (im->loaded) {
		um_seterr(err, errlen, "%s: already loaded", im->path);
		return -1;
	}
	if (im->filetype == MH_OBJECT) {
		um_seterr(err, errlen, "%s: MH_OBJECT is not loadable (link it first)", im->path);
		return -1;
	}
	uint64_t span = (im->vmhi - im->vmlo + MACHO_PAGE - 1) & ~(MACHO_PAGE - 1);
	uint64_t island = 0;
	if (im->dysymtab) {
		struct dysymtab_command d;
		memcpy(&d, im->dysymtab, sizeof(d));
		uint64_t need = (uint64_t)d.nextrel * 24;
		if (im->filetype == MH_KEXT_BUNDLE && o->missing && im->symtab) {
			/* room for one trap stub (32 bytes) plus its name per undefined symbol */
			for (uint32_t k = 0; k < d.nundefsym && d.iundefsym + k < im->nsyms; k++) {
				struct nlist_64 n;
				memcpy(&n, im->symtab + (uint64_t)(d.iundefsym + k) * sizeof(n), sizeof(n));
				need += 48 + (n.n_strx < im->strsize ? strnlen(im->strtab + n.n_strx, im->strsize - n.n_strx) : 0);
			}
		}
		if (need)
			island = (need + MACHO_PAGE - 1) & ~(MACHO_PAGE - 1);
	}
	uint64_t pa = 0;
	uint8_t *mem = (o->alloc ? o->alloc : anon_alloc)(o->alloc_ctx, span + island, MACHO_PAGE, o->hint, &pa);
	if (!mem) {
		um_seterr(err, errlen, "%s: cannot allocate %#llx bytes", im->path, (unsigned long long)(span + island));
		return -1;
	}
	if (o->alloc)
		memset(mem, 0, span + island);   /* anon_alloc pages are fresh zeros: leave them untouched (not resident) */
	im->base = mem;
	im->pa = pa;
	im->map_size = span + island;
	im->slide = (o->run_base ? o->run_base : (uint64_t)(uintptr_t)mem) - im->vmlo;
	im->run_delta = (int64_t)(im->slide - ((uint64_t)(uintptr_t)mem - im->vmlo));
	if (island) {
		im->island = mem + span;
		im->island_size = island;
	}
	for (uint32_t i = 0; i < im->nsegs; i++) {
		struct um_seg *g = &im->segs[i];
		if (!g->filesize || um_seg_is_pagezero(g))
			continue;
		memcpy(um_image_ptr(im, g->vmaddr, g->filesize), im->file + g->fileoff, g->filesize);
	}
	/* register early so self-references and flat lookups see this image */
	if (g_images_tail)
		g_images_tail->next = im;
	else
		g_images = im;
	g_images_tail = im;
	im->loaded = 1;
	for (uint32_t k = 0; k < im->nfileset; k++) {
		struct um_image *s = im->fileset[k].img;
		if (!s)
			continue;
		s->slide = im->slide;
		s->base = um_image_ptr(im, s->vmlo, 0);
		s->loaded = 1;
		g_images_tail->next = s;
		g_images_tail = s;
	}
	int r = 0;
	if (im->chained)
		r = um_apply_chained(im, o, err, errlen);
	else if (im->dyld_info)
		r = um_apply_dyldinfo(im, o, err, errlen);
	else if (im->dysymtab)
		r = um_apply_relocs(im, o, err, errlen);
	if (r)
		return -1;
	if (o->slide_load_commands) {
		slide_header(im);
		for (uint32_t k = 0; k < im->nfileset; k++)
			if (im->fileset[k].img)
				slide_header(im->fileset[k].img);
	}
	/* linked to run elsewhere: these bytes are only the source the kernel copies (and edits: um_kext.cpp clears
	   the relocation counts in the header), so they stay RW and are not registered as executable */
	if (o->share_file && !im->run_delta)
		share_file_pages(im);
	if (!o->no_protect && !im->run_delta && set_protections(im, o->booter_rwx, err, errlen))
		return -1;
	if (o->no_protect && !im->run_delta)
		add_xrange((uint64_t)(uintptr_t)mem, (uint64_t)(uintptr_t)(mem + span + island));
	__builtin___clear_cache((char *)mem, (char *)mem + span + island);
	if (o->verbose)
		fprintf(stderr, "xnu-um loader: %s %s at %p (slide %#llx, %llu fixups)%s\n", im->path,
		        um_filetype_name(im->filetype), (void *)mem, (unsigned long long)im->slide,
		        (unsigned long long)im->nfixups, im->run_delta ? ", linked to run elsewhere" : "");
	if (o->run_initializers && !im->run_delta)
		run_initializers(im);
	return 0;
}
