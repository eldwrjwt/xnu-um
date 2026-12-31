/*
 * xnu-um host: Apple kexts from x86_64 kernel collections. See kc.h for the model.
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#define _GNU_SOURCE
#include "kc.h"
#include "fixups.h"
#include "kext.h"
#include "loader_int.h"
#include "macho_defs.h"
#include "plist.h"
#include <errno.h>
#include <fcntl.h>
#include <malloc.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#define KC_MAX 2
#define BASEMENT_LO 0xff80b71000ull  /* VM_MIN_KERNEL_AND_KEXT_ADDRESS (P-M5) */
#define BASEMENT_HI 0x10000000000ull /* UM_KIMAGE_BASE */
#define STUB_CAP    (512u << 10)     /* panic stubs + names, per collection */
#define PG          0x1000ull

/* sorted symbol index of one fileset entry: (vm, strx) for N_SECT symbols */
struct sym { uint64_t vm; uint32_t strx; uint8_t ext; };

struct ent {
	struct kc *kc;
	const char *id;
	struct um_image *sub;            /* fileset sub-image */
	uint64_t lo, hi;                 /* Apple vm range of its segments except __LINKEDIT */
	struct sym *syms; uint32_t nsyms;
	const struct um_pl *dict;        /* its __PRELINK_INFO dict */
	int builtin, is_kernel;
	int want, loaded, failed;
	uint8_t *buf;                    /* host bytes for [lo, hi) */
	struct um_kext *k;
	unsigned order;
};

struct range { uint64_t lo, hi; struct ent *e; uint32_t prot; };

struct kc {
	int level, open;
	const char *path;
	struct um_image *im;
	uint64_t base;                   /* lowest segment vmaddr (boot KC: __HIB): cacheLevel targets count from it */
	uint64_t mh_base;                /* mach header vmaddr: chain segment_offset values count from it (__HIB's is negative) */
	char *xml; struct um_pl *pl;
	struct ent *ents; unsigned nents;
	struct range *rg; unsigned nrg;  /* every entry segment, sorted (address -> entry) */
	uint64_t slide;
	int placed;
	/* panic stubs for unresolved functions (one region per collection) */
	uint8_t *stub_buf; uint64_t stub_run, stub_used;
	struct stubname { char *name; uint64_t run; } *stubs; unsigned nstubs, capstubs;
	int fd;                          /* the collection file while entries are mapped from it (fd_open) */
	int fd_open;
};

static struct kc g_kc[KC_MAX];
static int seg_has_code(const struct um_seg *g);
static const struct um_kc_cfg *g_cfg;

static void kcerr(char *err, size_t n, const char *fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(err, n, fmt, ap);
	va_end(ap);
}

/* bytes the kernel copies at boot (entry sources, region sources): host sources (kext.h), outside guest RAM, dropped
   once the kernel has copied them */
static uint8_t *host_alloc(uint64_t size, uint64_t *pa)
{
	*pa = 0;
	return um_src_alloc(size);
}

static int sym_cmp(const void *a, const void *b)
{
	const struct sym *x = a, *y = b;
	if (x->vm != y->vm) return x->vm < y->vm ? -1 : 1;
	return (int)y->ext - (int)x->ext;   /* external names first */
}

static int rg_cmp(const void *a, const void *b)
{
	const struct range *x = a, *y = b;
	return x->lo < y->lo ? -1 : x->lo > y->lo;
}

static void index_syms(struct ent *e)
{
	struct um_image *s = e->sub;
	if (e->syms || !s->symtab)
		return;
	e->syms = malloc(sizeof(*e->syms) * (s->nsyms ? s->nsyms : 1));
	for (uint32_t i = 0; i < s->nsyms; i++) {
		struct nlist_64 n;
		memcpy(&n, s->symtab + (uint64_t)i * sizeof(n), sizeof(n));
		if ((n.n_type & N_STAB) || (n.n_type & N_TYPE) != N_SECT || n.n_strx >= s->strsize)
			continue;
		e->syms[e->nsyms++] = (struct sym){ n.n_value, n.n_strx, (uint8_t)(n.n_type & N_EXT) };
	}
	qsort(e->syms, e->nsyms, sizeof(*e->syms), sym_cmp);
}

/* first symbol index with vm >= a */
static uint32_t sym_lb(const struct ent *e, uint64_t a)
{
	uint32_t lo = 0, hi = e->nsyms;
	while (lo < hi) {
		uint32_t m = lo + (hi - lo) / 2;
		if (e->syms[m].vm < a) lo = m + 1; else hi = m;
	}
	return lo;
}

static const char *sname(const struct ent *e, uint32_t i) { return e->sub->strtab + e->syms[i].strx; }

static struct ent *ent_of(struct kc *c, uint64_t vm, uint32_t *prot)
{
	uint32_t lo = 0, hi = c->nrg;
	while (lo < hi) {
		uint32_t m = lo + (hi - lo) / 2;
		if (c->rg[m].hi <= vm) lo = m + 1; else hi = m;
	}
	if (lo < c->nrg && vm >= c->rg[lo].lo && vm < c->rg[lo].hi) {
		if (prot) *prot = c->rg[lo].prot;
		return c->rg[lo].e;
	}
	return NULL;
}

static struct ent *find_ent(const char *id, struct kc **kcp)
{
	for (int l = 0; l < KC_MAX; l++)
		for (unsigned i = 0; g_kc[l].open && i < g_kc[l].nents; i++)
			if (!strcmp(g_kc[l].ents[i].id, id)) {
				if (kcp) *kcp = &g_kc[l];
				return &g_kc[l].ents[i];
			}
	return NULL;
}

int um_kc_has(const char *id) { return find_ent(id, NULL) != NULL; }

/*
 * Segments not handed over: the KC-wide __LINKEDIT and __LINKINFO (kxld link info that overlaps it, e.g.
 * IOPCIFamily 0xffffff8003461000). Both lie far from the entry's own segments.
 */
static int seg_dropped(const char *name)
{
	return !strncmp(name, "__LINKEDIT", 16) || !strncmp(name, "__LINKINFO", 16);
}

/* ---------------- open ---------------- */

static const struct um_seg *seg_named(const struct um_image *im, const char *n)
{
	for (uint32_t i = 0; i < im->nsegs; i++)
		if (!strcmp(im->segs[i].name, n))
			return &im->segs[i];
	return NULL;
}

int um_kc_open(int level, const char *path, char *err, size_t errlen)
{
	if (level < 0 || level >= KC_MAX)
		return -1;
	struct kc *c = &g_kc[level];
	char e2[512];
	c->im = um_image_open(path, CPU_TYPE_X86_64, e2, sizeof(e2));
	if (!c->im) { kcerr(err, errlen, "%s", e2); return -1; }
	if (c->im->filetype != MH_FILESET) { kcerr(err, errlen, "%s: not an MH_FILESET kernel collection", path); return -1; }
	c->level = level;
	c->path = strdup(path);
	um_memacct_add("kc-file", path, c->im->file, c->im->file_size);
	c->base = c->im->vmlo;          /* measured: with this base every boot-KC kext->kernel pointer hits a symbol start */
	c->mh_base = c->im->mh_vmaddr;  /* measured: starts_in_segment.segment_offset = segment vmaddr - header vmaddr */
	/* __PRELINK_INFO,__info: the per-kext dicts (Info.plist + _Prelink* keys) */
	const struct um_seg *pi = seg_named(c->im, "__PRELINK_INFO");
	if (!pi || !pi->filesize || pi->fileoff + pi->filesize > c->im->file_size) {
		kcerr(err, errlen, "%s: no __PRELINK_INFO", path);
		return -1;
	}
	size_t xl = (size_t)pi->filesize;
	c->xml = malloc(xl + 1);
	memcpy(c->xml, c->im->file + pi->fileoff, xl);
	c->xml[xl] = 0;
	xl = strlen(c->xml);
	c->pl = um_pl_parse(c->xml, xl, e2, sizeof(e2));
	if (!c->pl) { kcerr(err, errlen, "%s: __PRELINK_INFO: %s", path, e2); return -1; }
	const struct um_pl *arr = um_pl_get(c->pl, "_PrelinkInfoDictionary");
	c->ents = calloc(c->im->nfileset ? c->im->nfileset : 1, sizeof(*c->ents));
	unsigned nr = 0;
	for (uint32_t i = 0; i < c->im->nfileset; i++)
		if (c->im->fileset[i].img) nr += c->im->fileset[i].img->nsegs;
	c->rg = calloc(nr ? nr : 1, sizeof(*c->rg));
	for (uint32_t i = 0; i < c->im->nfileset; i++) {
		struct um_fileset_entry *fe = &c->im->fileset[i];
		if (!fe->img)
			continue;
		struct ent *e = &c->ents[c->nents++];
		e->kc = c;
		e->id = fe->id;
		e->sub = fe->img;
		e->is_kernel = !strcmp(fe->id, "com.apple.kernel");
		e->builtin = !e->is_kernel && um_kext_is_builtin(fe->id);
		e->lo = UINT64_MAX;
		for (uint32_t s = 0; s < e->sub->nsegs; s++) {
			const struct um_seg *g = &e->sub->segs[s];
			if (seg_dropped(g->name) || !g->vmsize)
				continue;
			if (g->vmaddr < e->lo) e->lo = g->vmaddr;
			if (g->vmaddr + g->vmsize > e->hi) e->hi = g->vmaddr + g->vmsize;
			c->rg[c->nrg++] = (struct range){ g->vmaddr, g->vmaddr + g->vmsize, e,
			                                  g->initprot | (seg_has_code(g) ? VM_PROT_EXECUTE : 0) };
		}
		for (const struct um_pl *d = arr ? arr->child : NULL; d; d = d->next) {
			const char *id = um_pl_str(d, "CFBundleIdentifier");
			if (id && !strcmp(id, fe->id)) { e->dict = d; break; }
		}
	}
	qsort(c->rg, c->nrg, sizeof(*c->rg), rg_cmp);
	c->open = 1;
	if (g_cfg && g_cfg->verbose)
		fprintf(stderr, "xnu-um kc: %s: level %d, %u entries, base %#llx\n", path, level, c->nents,
		        (unsigned long long)c->base);
	return 0;
}

/* ---------------- closure ---------------- */

/*
 * Codeless kexts (a __PRELINK_INFO dict, no fileset entry, e.g. com.apple.driver.usb.AppleUSBHostPlatformProperties
 * that IOUSBHostFamily lists): handed over as dicts with _PrelinkExecutableLoadAddr 0x7FFFFFFFFFFFFFFF.
 */
static int want(struct ent *e, int depth);
static struct codeless { const struct um_pl *dict; int level; } g_codeless[256];
static unsigned g_ncodeless;

static int want_codeless(const char *id, int depth)
{
	for (unsigned i = 0; i < g_ncodeless; i++)
		if (!strcmp(um_pl_str(g_codeless[i].dict, "CFBundleIdentifier"), id))
			return 0;
	for (int l = 0; l < KC_MAX; l++) {
		const struct um_pl *arr = g_kc[l].open ? um_pl_get(g_kc[l].pl, "_PrelinkInfoDictionary") : NULL;
		for (const struct um_pl *d = arr ? arr->child : NULL; d; d = d->next) {
			const char *did = um_pl_str(d, "CFBundleIdentifier");
			if (!did || strcmp(did, id))
				continue;
			if (g_ncodeless == sizeof(g_codeless) / sizeof(g_codeless[0]) || depth > 32)
				return -1;
			g_codeless[g_ncodeless++] = (struct codeless){ d, l };
			const struct um_pl *libs = um_pl_get(d, "OSBundleLibraries");
			for (const struct um_pl *q = libs ? libs->child : NULL; q; q = q->next) {
				if (!q->key || um_kext_is_builtin(q->key))
					continue;
				struct ent *qe = find_ent(q->key, NULL);
				if (qe && !qe->is_kernel)
					(void)want(qe, depth + 1);
				else if (!qe && want_codeless(q->key, depth + 1))
					fprintf(stderr, "xnu-um kc: %s: dependency %s is in no open collection\n", id, q->key);
			}
			return 0;
		}
	}
	return -1;
}

static int want(struct ent *e, int depth)
{
	if (e->want)
		return 0;
	if (depth > 32)
		return -1;
	e->want = 1;
	const struct um_pl *libs = e->dict ? um_pl_get(e->dict, "OSBundleLibraries") : NULL;
	for (const struct um_pl *l = libs ? libs->child : NULL; l; l = l->next) {
		if (!l->key || um_kext_is_builtin(l->key))
			continue;   /* P-B2 builtins and kpi.* are provided by our kernel image */
		struct ent *d = find_ent(l->key, NULL);
		if (!d) {
			if (want_codeless(l->key, depth + 1))
				fprintf(stderr, "xnu-um kc: %s: dependency %s is in no open collection\n", e->id, l->key);
			continue;
		}
		if (d->is_kernel)
			continue;
		want(d, depth + 1);
	}
	static unsigned order;
	e->order = ++order;   /* post-order: dependencies first */
	return 0;
}

int um_kc_request(const char *id)
{
	struct ent *e = find_ent(id, NULL);
	if (!e)
		return -1;
	if (e->is_kernel || um_kext_is_builtin(id)) {
		fprintf(stderr, "xnu-um kc: %s is provided by our kernel image (builtin), not loaded from the KC\n", id);
		return 0;
	}
	return want(e, 0);
}

/* ---------------- name resolution ---------------- */

/* our address for a symbol name: the kernel image, then loaded entries of any collection by Apple name */
static int resolve(const char *name, uint64_t *out)
{
	uint64_t a = um_image_sym(g_cfg->kernel, name);
	if (a) { *out = a; return 1; }
	return 0;
}

/* name an Apple address inside a non-loaded entry and rebind it: 1 resolved (*out), 0 not; *nm = a name */
static int rebind(struct ent *x, uint64_t vm, uint64_t *out, const char **nm, uint64_t *off)
{
	index_syms(x);
	uint32_t i = sym_lb(x, vm);
	*nm = NULL;
	*off = 0;
	for (uint32_t j = i; j < x->nsyms && x->syms[j].vm == vm; j++) {
		const char *n = sname(x, j);
		if (!*nm) *nm = n;
		if (resolve(n, out)) { *nm = n; return 1; }
	}
	if (*nm)
		return 0;
	/* inside a symbol (P-R1 measured none for the boot KC): nearest preceding name + offset */
	if (i == 0)
		return 0;
	uint64_t at = x->syms[i - 1].vm;
	uint32_t j = i - 1;
	while (j > 0 && x->syms[j - 1].vm == at) j--;
	for (; j < x->nsyms && x->syms[j].vm == at; j++) {
		const char *n = sname(x, j);
		if (!*nm) *nm = n;
		if (resolve(n, out)) { *nm = n; *off = vm - at; *out += *off; return 1; }
	}
	*off = vm - at;
	return 0;
}

/* panic stub: lea name(%rip),%rsi; lea fmt(%rip),%rdi; xor %eax,%eax; jmp _panic */
static uint64_t stub_for(struct kc *c, const char *name)
{
	for (unsigned i = 0; i < c->nstubs; i++)
		if (!strcmp(c->stubs[i].name, name))
			return c->stubs[i].run;
	static uint64_t panic_fn;
	if (!panic_fn && !resolve("_panic", &panic_fn))
		return 0;
	size_t nl = strlen(name) + 1;
	static const char fmt[] = "xnu-um: kext called %s, which our kernel does not provide (unresolved KC import)";
	uint64_t need = 24 + nl;
	/* the format string sits at the start of the stub region */
	if (!c->stub_used) {
		memcpy(c->stub_buf, fmt, sizeof(fmt));
		c->stub_used = (sizeof(fmt) + 15) & ~15ull;
	}
	if (c->stub_used + need > STUB_CAP)
		return 0;
	uint8_t *p = c->stub_buf + c->stub_used;
	uint64_t run = c->stub_run + c->stub_used;
	int32_t d;
	p[0] = 0x48; p[1] = 0x8d; p[2] = 0x35; d = (int32_t)(run + 24 - (run + 7)); memcpy(p + 3, &d, 4);
	p[7] = 0x48; p[8] = 0x8d; p[9] = 0x3d; d = (int32_t)(c->stub_run - (run + 14)); memcpy(p + 10, &d, 4);
	p[14] = 0x31; p[15] = 0xc0;
	int64_t jd = (int64_t)panic_fn - (int64_t)(run + 21);
	if (jd != (int32_t)jd)
		return 0;
	p[16] = 0xe9; d = (int32_t)jd; memcpy(p + 17, &d, 4);
	p[21] = p[22] = p[23] = 0xcc;
	memcpy(p + 24, name, nl);
	c->stub_used += (need + 15) & ~15ull;
	if (c->nstubs == c->capstubs) {
		c->capstubs = c->capstubs ? c->capstubs * 2 : 256;
		c->stubs = realloc(c->stubs, c->capstubs * sizeof(*c->stubs));
	}
	c->stubs[c->nstubs++] = (struct stubname){ strdup(name), run };
	return run;
}

/* ---------------- fixups ---------------- */

struct fctx {
	struct kc *c;            /* collection whose chains are walked */
	struct ent *only;        /* per-entry chains: that entry; NULL = top-level chains */
	uint8_t *extra; uint64_t extra_lo, extra_hi; /* a non-entry block placed with this collection (GOTs) */
	unsigned nfix, nbad;
	uint64_t base;           /* segment_offset origin: the KC header (top-level chains) or the entry's header */
	char *err; size_t errlen;
};

static uint8_t *fmem(void *v, uint64_t off, uint64_t len)
{
	struct fctx *f = v;
	struct um_image *im = f->c->im;
	uint64_t vm = f->base + off;
	for (uint32_t i = 0; i < im->nsegs; i++) {
		const struct um_seg *g = &im->segs[i];
		if (vm >= g->vmaddr && vm + len <= g->vmaddr + g->filesize)
			return (uint8_t *)(uintptr_t)(im->file + g->fileoff + (vm - g->vmaddr));
	}
	/* per-entry chains of a system KC entry: its segments are not top-level in every layout */
	if (f->only)
		for (uint32_t i = 0; i < f->only->sub->nsegs; i++) {
			const struct um_seg *g = &f->only->sub->segs[i];
			if (vm >= g->vmaddr && vm + len <= g->vmaddr + g->filesize)
				return (uint8_t *)(uintptr_t)(im->file + g->fileoff + (vm - g->vmaddr));
		}
	return NULL;
}

static void note(struct ent *e, const char *name, uint64_t stub)
{
	if (e && e->k)
		um_kext_note_missing(e->k, name, stub);
}

/* value for a pointer at an entry of collection c with cache-level target */
static uint64_t target_value(struct ent *site, unsigned level, uint64_t t, int *ok)
{
	*ok = 1;
	if (level >= KC_MAX || !g_kc[level].open) { *ok = 0; return 0; }
	struct kc *tc = &g_kc[level];
	uint64_t vm = tc->base + t;
	uint32_t prot = 0;
	struct ent *x = ent_of(tc, vm, &prot);
	if (x && x->loaded)
		return vm + tc->slide;
	/* the collection's own non-entry blocks (system KC __BRANCH_STUBS/__BRANCH_GOTS) move with it */
	if (!x && tc->placed) {
		for (uint32_t i = 0; i < tc->im->nsegs; i++) {
			const struct um_seg *g = &tc->im->segs[i];
			if ((!strcmp(g->name, "__BRANCH_STUBS") || !strcmp(g->name, "__BRANCH_GOTS")) && vm >= g->vmaddr &&
			    vm < g->vmaddr + g->vmsize)
				return vm + tc->slide;
		}
	}
	if (!x) {
		char b[64];
		snprintf(b, sizeof(b), "<level %u target %#llx outside entries>", level, (unsigned long long)vm);
		note(site, b, 0);
		*ok = 0;
		return 0;
	}
	uint64_t out = 0, off = 0;
	const char *nm;
	if (rebind(x, vm, &out, &nm, &off)) {
		if (site) site->k->nrebound++;
		return out;
	}
	char b[512];
	if (x->builtin || x->is_kernel) {
		snprintf(b, sizeof(b), "%s%s", nm ? nm : "<unnamed>", off ? "+off" : "");
	} else {
		snprintf(b, sizeof(b), "%s (in %s, not loaded)", nm ? nm : "<unnamed>", x->id);
	}
	uint64_t stub = 0;
	if ((prot & VM_PROT_EXECUTE) && nm && !off)
		stub = stub_for(site ? site->kc : tc, nm);
	note(site, b, stub);
	*ok = 0;
	return stub;
}

static int fapply(void *v, uint64_t off, uint8_t *loc, const struct um_cfix *fx)
{
	struct fctx *f = v;
	(void)loc;
	uint64_t vm = f->base + off;
	struct ent *e = ent_of(f->c, vm, NULL);
	uint8_t *dst = NULL;
	if (e && e->loaded && (!f->only || e == f->only))
		dst = e->buf + (vm - e->lo);
	else if (!e && f->extra && vm >= f->extra_lo && vm + 8 <= f->extra_hi)
		dst = f->extra + (vm - f->extra_lo);
	if (!dst)
		return 0;
	if (fx->kind != UM_CFIX_REBASE || fx->target_kind != UM_CT_CACHE_LEVEL || fx->auth) {
		f->nbad++;
		return 0;
	}
	int ok;
	uint64_t val = target_value(e, fx->cache_level, fx->target, &ok);
	memcpy(dst, &val, 8);
	f->nfix++;
	if (e) e->k->nfix++;
	return 0;
}

static int walk(struct kc *c, const uint8_t *blob, uint32_t size, struct ent *only, uint8_t *extra, uint64_t xlo,
                uint64_t xhi, char *err, size_t errlen)
{
	if (!blob || size < sizeof(struct dyld_chained_fixups_header))
		return 0;
	struct dyld_chained_fixups_header h;
	memcpy(&h, blob, sizeof(h));
	if (h.starts_offset >= size)
		return -1;
	struct fctx f = { c, only, extra, xlo, xhi, 0, 0, only ? only->sub->mh_vmaddr : c->mh_base, err, errlen };
	uint64_t n = 0;
	int r = um_cfix_walk(blob + h.starts_offset, size - h.starts_offset, fmem, fapply, &f, &n);
	if (r < 0) {
		kcerr(err, errlen, "%s%s%s: chained fixups walk failed (%d)", c->path, only ? " " : "", only ? only->id : "", r);
		return -1;
	}
	if (f.nbad)
		fprintf(stderr, "xnu-um kc: %s: %u fixups of an unexpected kind skipped\n", only ? only->id : c->path, f.nbad);
	return 0;
}

/* ---------------- placement and header ---------------- */

static uint64_t rup(uint64_t v, uint64_t a) { return (v + a - 1) & ~(a - 1); }

/* the header handed to OSKext: run addresses, no __LINKEDIT, no linkedit-data commands, empty symtab */
static void rewrite_header(struct ent *e, uint64_t slide)
{
	uint8_t *mh = e->buf + (e->sub->mh_vmaddr - e->lo);
	struct mach_header_64 h;
	memcpy(&h, mh, sizeof(h));
	uint8_t *src = malloc(h.sizeofcmds);
	memcpy(src, mh + sizeof(h), h.sizeofcmds);
	uint8_t *dst = mh + sizeof(h);
	uint32_t ncmds = 0, used = 0;
	const uint8_t *p = src;
	for (uint32_t i = 0; i < h.ncmds && p + 8 <= src + h.sizeofcmds; i++) {
		struct load_command c;
		memcpy(&c, p, sizeof(c));
		if (c.cmdsize < 8 || p + c.cmdsize > src + h.sizeofcmds)
			break;
		int drop = 0;
		uint8_t tmp[8192];
		const uint8_t *out = p;
		if (c.cmd == LC_SEGMENT_64 && c.cmdsize <= sizeof(tmp)) {
			memcpy(tmp, p, c.cmdsize);
			struct segment_command_64 s;
			memcpy(&s, tmp, sizeof(s));
			if (seg_dropped(s.segname)) {
				drop = 1;
			} else {
				s.vmaddr += slide;
				memcpy(tmp, &s, sizeof(s));
				for (uint32_t k = 0; k < s.nsects; k++) {
					struct section_64 sc;
					memcpy(&sc, tmp + sizeof(s) + k * sizeof(sc), sizeof(sc));
					sc.addr += slide;
					sc.reloff = 0; sc.nreloc = 0;
					memcpy(tmp + sizeof(s) + k * sizeof(sc), &sc, sizeof(sc));
				}
				out = tmp;
			}
		} else if (c.cmd == LC_SYMTAB || c.cmd == LC_DYSYMTAB) {
			memcpy(tmp, p, c.cmdsize < sizeof(tmp) ? c.cmdsize : sizeof(tmp));
			memset(tmp + 8, 0, c.cmdsize - 8);
			out = tmp;
		} else if (c.cmd == LC_FUNCTION_STARTS || c.cmd == LC_DATA_IN_CODE || c.cmd == LC_SEGMENT_SPLIT_INFO ||
		           c.cmd == LC_DYLD_CHAINED_FIXUPS || c.cmd == LC_DYLD_EXPORTS_TRIE || c.cmd == LC_CODE_SIGNATURE) {
			drop = 1;
		}
		if (!drop) {
			memcpy(dst + used, out, c.cmdsize);
			used += c.cmdsize;
			ncmds++;
		}
		p += c.cmdsize;
	}
	memset(dst + used, 0, h.sizeofcmds - used);
	h.ncmds = ncmds;
	h.sizeofcmds = used;
	h.flags &= ~0x80000000u;   /* MH_DYLIB_IN_CACHE: OSKext takes the non-fileset prelinked path */
	memcpy(mh, &h, sizeof(h));
	free(src);
}

static int64_t plint(const struct um_pl *d, const char *key)
{
	const struct um_pl *n = um_pl_get(d, key);
	return n && n->str ? strtoll(n->str, NULL, 0) : 0;
}

/* executable, or holding instruction sections: x86_64 __HIB is rw- but has __HIB,__text (memcpy, bcopy, ...) */
static int seg_has_code(const struct um_seg *g)
{
	if (g->initprot & VM_PROT_EXECUTE)
		return 1;
	const uint8_t *sc = (const uint8_t *)g->cmd + sizeof(struct segment_command_64);
	for (uint32_t k = 0; k < g->nsects; k++) {
		struct section_64 x;
		memcpy(&x, sc + k * sizeof(x), sizeof(x));
		if (x.flags & (S_ATTR_PURE_INSTRUCTIONS | S_ATTR_SOME_INSTRUCTIONS))
			return 1;
	}
	return 0;
}

/* islands over a non-loaded entry's code: E9 rel32 at every Apple symbol start to our function / a stub */
static int build_island(struct kc *c, struct ent *x, char *err, size_t errlen)
{
	index_syms(x);
	unsigned made = 0, unres = 0;
	for (uint32_t s = 0; s < x->sub->nsegs; s++) {
		const struct um_seg *g = &x->sub->segs[s];
		if (!seg_has_code(g) || !g->vmsize)
			continue;
		uint64_t lo = g->vmaddr & ~(PG - 1), hi = rup(g->vmaddr + g->vmsize, PG);
		uint64_t pa;
		uint8_t *b = host_alloc(hi - lo, &pa);
		if (!b) { kcerr(err, errlen, "island for %s %s: out of memory", x->id, g->name); return -1; }
		memset(b, 0xcc, hi - lo);   /* int3: a call to anything but a symbol start traps */
		um_memacct_add("kc-island", x->id, b, hi - lo);
		uint32_t i = sym_lb(x, g->vmaddr);
		for (; i < x->nsyms && x->syms[i].vm < g->vmaddr + g->vmsize; ) {
			uint64_t at = x->syms[i].vm;
			uint32_t j = i;
			while (j < x->nsyms && x->syms[j].vm == at) j++;
			uint64_t next = j < x->nsyms ? x->syms[j].vm : g->vmaddr + g->vmsize;
			uint64_t tgt = 0;
			const char *nm = NULL;
			for (uint32_t q = i; q < j && !tgt; q++) {
				if (!nm) nm = sname(x, q);
				if (resolve(sname(x, q), &tgt)) nm = sname(x, q);
			}
			if (!tgt && nm) { tgt = stub_for(c, nm); unres++; }
			if (tgt && next - at >= 5) {
				uint64_t run = at + c->slide;
				int64_t d = (int64_t)tgt - (int64_t)(run + 5);
				if (d != (int32_t)d) {
					kcerr(err, errlen, "island %s: %s at %#llx cannot reach %#llx with rel32", x->id, nm,
					      (unsigned long long)run, (unsigned long long)tgt);
					return -1;
				}
				uint8_t *t = b + (at - lo);
				int32_t d32 = (int32_t)d;
				t[0] = 0xe9;
				memcpy(t + 1, &d32, 4);
				made++;
			}
			i = j;
		}
		if (um_kext_add_region(lo + c->slide, (uint64_t)(uintptr_t)b, hi - lo, VM_PROT_READ | VM_PROT_EXECUTE)) {
			kcerr(err, errlen, "region table full");
			return -1;
		}
		if (g_cfg->verbose)
			fprintf(stderr, "xnu-um kc: island over %s %s: run %#llx + %#llx\n", x->id, g->name,
			        (unsigned long long)(lo + c->slide), (unsigned long long)(hi - lo));
	}
	if (g_cfg->verbose || unres)
		fprintf(stderr, "xnu-um kc: island %s: %u thunks, %u to unresolved-function stubs\n", x->id, made, unres);
	return 0;
}

static int ent_cmp(const void *a, const void *b)
{
	const struct ent *x = *(struct ent *const *)a, *y = *(struct ent *const *)b;
	return x->order < y->order ? -1 : x->order > y->order;
}

/* choose the slide so the collection's block [lo, hi) ends at 'top' (2 MiB aligned) */
static int place(struct kc *c, uint64_t top, uint64_t *block_lo, char *err, size_t errlen)
{
	uint64_t lo = UINT64_MAX, hi = 0;
	for (unsigned i = 0; i < c->nents; i++) {
		struct ent *e = &c->ents[i];
		int shadow = c->level == 0 && (e->is_kernel || e->builtin);
		if (!e->want && !shadow)
			continue;
		if (e->lo < lo) lo = e->lo;
		if (e->hi > hi) hi = e->hi;
	}
	const struct um_seg *bs = seg_named(c->im, "__BRANCH_STUBS"), *bg = seg_named(c->im, "__BRANCH_GOTS");
	if (bs && bs->vmaddr < lo) lo = bs->vmaddr;
	if (bg && bg->vmaddr < lo) lo = bg->vmaddr;
	if (bs && bs->vmaddr + bs->vmsize > hi) hi = bs->vmaddr + bs->vmsize;
	if (bg && bg->vmaddr + bg->vmsize > hi) hi = bg->vmaddr + bg->vmsize;
	if (lo >= hi) { kcerr(err, errlen, "%s: nothing to place", c->path); return -1; }
	uint64_t stub_hi = rup(hi, PG) + STUB_CAP;
	c->slide = (top & ~0x1fffffull) - rup(stub_hi, 0x200000);   /* run = link + slide (mod 2^64) */
	uint64_t run_lo = lo + c->slide;
	if (run_lo < BASEMENT_LO || stub_hi + c->slide > BASEMENT_HI) {
		kcerr(err, errlen, "%s: block of %#llx bytes does not fit the kext basement below %#llx", c->path,
		      (unsigned long long)(stub_hi - lo), (unsigned long long)top);
		return -1;
	}
	c->stub_run = rup(hi, PG) + c->slide;
	uint64_t pa;
	c->stub_buf = host_alloc(STUB_CAP, &pa);
	if (!c->stub_buf) { kcerr(err, errlen, "stub region: out of memory"); return -1; }
	memset(c->stub_buf, 0xcc, STUB_CAP);
	um_memacct_add("kc-stubs", c->path, c->stub_buf, STUB_CAP);
	c->placed = 1;
	*block_lo = run_lo;
	if (g_cfg->verbose)
		fprintf(stderr, "xnu-um kc: level %d block [%#llx, %#llx) runs at [%#llx, %#llx), slide %#llx\n", c->level,
		        (unsigned long long)lo, (unsigned long long)stub_hi, (unsigned long long)run_lo,
		        (unsigned long long)(stub_hi + c->slide), (unsigned long long)c->slide);
	return 0;
}

/*
 * An entry's bytes as a private file mapping of the collection: clean pages stay shared with the host page cache
 * (and with other VMs booting the same KC), and only pages that fixups or header edits write become private copies.
 * Possible when every kept segment sits at one page-aligned file offset delta from the entry's vm range; the gaps
 * between segments (and bss) are zeroed (whole pages with fresh anonymous pages). Returns NULL to fall back to a copy.
 */
static uint8_t *map_entry(struct ent *e, uint64_t sz)
{
	struct kc *c = e->kc;
	const struct um_image *im = c->im;
	int64_t delta = 0;
	int have = 0;
	if (e->lo & (PG - 1))
		return NULL;
	for (uint32_t s = 0; s < e->sub->nsegs; s++) {
		const struct um_seg *g = &e->sub->segs[s];
		if (seg_dropped(g->name) || !g->filesize)
			continue;
		int64_t d = (int64_t)g->fileoff - (int64_t)(g->vmaddr - e->lo);
		if ((have && d != delta) || d < 0 || (d & (int64_t)(PG - 1)) || g->fileoff + g->filesize > im->file_size)
			return NULL;
		delta = d;
		have = 1;
	}
	if (!have || (uint64_t)delta + sz > ((im->file_size + PG - 1) & ~(PG - 1)))
		return NULL;   /* no file bytes, or the range runs past the end of the file (SIGBUS) */
	if (!c->fd_open) {
		c->fd = c->im->file_path ? open(c->im->file_path, O_RDONLY | O_CLOEXEC) : -1;
		c->fd_open = 1;
	}
	if (c->fd < 0)
		return NULL;
	uint8_t *b = mmap(NULL, sz, PROT_READ | PROT_WRITE, MAP_PRIVATE, c->fd, (off_t)delta);
	if (b == MAP_FAILED)
		return NULL;
	/* zero what no kept segment's file bytes cover: walk [0, sz) in vm order */
	uint64_t at = 0;
	for (;;) {
		uint64_t nlo = sz, nhi = sz;   /* next covered interval at or after `at` */
		for (uint32_t s = 0; s < e->sub->nsegs; s++) {
			const struct um_seg *g = &e->sub->segs[s];
			if (seg_dropped(g->name) || !g->filesize)
				continue;
			uint64_t lo = g->vmaddr - e->lo, hi = lo + g->filesize;
			if (hi > at && lo < nlo) { nlo = lo < at ? at : lo; nhi = hi; }
		}
		if (nlo > at) {   /* gap [at, nlo) */
			uint64_t plo = (at + PG - 1) & ~(PG - 1), phi = nlo & ~(PG - 1);
			if (phi > plo) {
				memset(b + at, 0, plo - at);
				memset(b + phi, 0, nlo - phi);
				if (mmap(b + plo, phi - plo, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) == MAP_FAILED)
					memset(b + plo, 0, phi - plo);
			} else {
				memset(b + at, 0, nlo - at);
			}
		}
		if (nlo >= sz)
			break;
		at = nhi;
	}
	um_src_add(b, (sz + PG - 1) & ~(PG - 1));
	um_filemap_add(b, sz, c->im->file_path);
	return b;
}

static int copy_entry(struct ent *e, char *err, size_t errlen)
{
	uint64_t sz = e->hi - e->lo, pa;
	if ((e->buf = map_entry(e, sz))) {
		um_memacct_add("kc-src", e->id, e->buf, sz);
		um_memacct_add("run-copy", e->id, (void *)(uintptr_t)(e->lo + e->kc->slide), sz);
		return 0;
	}
	e->buf = host_alloc(sz, &pa);
	if (!e->buf) { kcerr(err, errlen, "%s: out of memory", e->id); return -1; }
	um_memacct_add("kc-src", e->id, e->buf, sz);
	um_memacct_add("run-copy", e->id, (void *)(uintptr_t)(e->lo + e->kc->slide), sz);
	const struct um_image *im = e->kc->im;
	for (uint32_t s = 0; s < e->sub->nsegs; s++) {
		const struct um_seg *g = &e->sub->segs[s];
		if (seg_dropped(g->name) || !g->filesize)
			continue;
		if (g->fileoff + g->filesize > im->file_size || g->vmaddr - e->lo + g->filesize > sz) {
			kcerr(err, errlen, "%s: segment %s outside the collection", e->id, g->name);
			return -1;
		}
		memcpy(e->buf + (g->vmaddr - e->lo), im->file + g->fileoff, g->filesize);
	}
	return 0;
}

int um_kc_load(const struct um_kc_cfg *cfg, char *err, size_t errlen)
{
	g_cfg = cfg;
	int fails = 0;
	for (int l = 0; l < KC_MAX; l++)   /* builtin ids may have been added after um_kc_open */
		for (unsigned i = 0; g_kc[l].open && i < g_kc[l].nents; i++)
			g_kc[l].ents[i].builtin = !g_kc[l].ents[i].is_kernel && um_kext_is_builtin(g_kc[l].ents[i].id);
	uint64_t top = cfg->run_top ? cfg->run_top : UM_KC_RUN_TOP;
	/* level 0 first: level-1 fixups name boot-KC addresses, which must already know whether they are loaded */
	for (unsigned i = 0; i < g_ncodeless; i++) {
		const struct um_pl *d = g_codeless[i].dict;
		struct um_kext *x = calloc(1, sizeof(*x));
		x->id = strdup(um_pl_str(d, "CFBundleIdentifier"));
		const char *ver = um_pl_str(d, "CFBundleVersion");
		x->version = ver ? strdup(ver) : NULL;
		x->plist = (struct um_pl *)(uintptr_t)d;
		x->kc = g_codeless[i].level + 1;
		x->state = 3;
		const char *bp = um_pl_str(d, "_PrelinkBundlePath");
		x->bundle_path = bp ? strdup(bp) : NULL;
		um_kext_append_loaded(x);
		if (cfg->verbose)
			fprintf(stderr, "xnu-um kc: %s: codeless\n", x->id);
	}
	for (int l = 0; l < KC_MAX; l++) {
		struct kc *c = &g_kc[l];
		if (!c->open)
			continue;
		unsigned nw = 0;
		for (unsigned i = 0; i < c->nents; i++) nw += c->ents[i].want;
		if (!nw)
			continue;
		uint64_t blo;
		if (place(c, top, &blo, err, errlen))
			return -1;
		top = blo - 0x1000000;   /* the next collection's block goes below, 16 MiB apart */
		struct ent **v = calloc(nw, sizeof(*v));
		unsigned k = 0;
		for (unsigned i = 0; i < c->nents; i++)
			if (c->ents[i].want) v[k++] = &c->ents[i];
		qsort(v, nw, sizeof(*v), ent_cmp);
		for (unsigned i = 0; i < nw; i++) {
			struct ent *e = v[i];
			if (copy_entry(e, err, errlen)) { e->failed = 1; fails++; continue; }
			struct um_kext *x = calloc(1, sizeof(*x));
			x->id = strdup(e->id);
			const char *ver = e->dict ? um_pl_str(e->dict, "CFBundleVersion") : NULL;
			x->version = ver ? strdup(ver) : NULL;
			x->plist = (struct um_pl *)(uintptr_t)e->dict;
			x->kc = l + 1;
			x->run_mh = e->sub->mh_vmaddr + c->slide;
			x->src = (uint64_t)(uintptr_t)(e->buf + (e->sub->mh_vmaddr - e->lo));
			x->size = e->hi - e->sub->mh_vmaddr;
			int64_t ki = e->dict ? plint(e->dict, "_PrelinkKmodInfo") : 0;
			if (ki) x->kmod_info = (uint64_t)ki + c->slide;
			x->state = 2;
			const char *bp = e->dict ? um_pl_str(e->dict, "_PrelinkBundlePath") : NULL;
			x->bundle_path = bp ? strdup(bp) : NULL;
			const struct um_pl *libs = e->dict ? um_pl_get(e->dict, "OSBundleLibraries") : NULL;
			for (const struct um_pl *q = libs ? libs->child : NULL; q; q = q->next) {
				if (!q->key) continue;
				x->deps = realloc(x->deps, (x->ndeps + 1) * sizeof(char *));
				x->deps[x->ndeps++] = strdup(q->key);
			}
			e->k = x;
			e->loaded = 1;
		}
		/* islands over Apple's kernel and the builtin kexts' code (boot KC: direct rel32 calls) */
		if (l == 0)
			for (unsigned i = 0; i < c->nents; i++)
				if ((c->ents[i].is_kernel || c->ents[i].builtin) && build_island(c, &c->ents[i], err, errlen))
					return -1;
		/* system KC: __BRANCH_STUBS (code, KC-relative rel32 to __BRANCH_GOTS) and __BRANCH_GOTS (fixups) */
		uint8_t *gbuf = NULL;
		uint64_t glo = 0, ghi = 0;
		const struct um_seg *bs = seg_named(c->im, "__BRANCH_STUBS"), *bg = seg_named(c->im, "__BRANCH_GOTS");
		if (bs && bg) {
			uint64_t pa;
			glo = bs->vmaddr < bg->vmaddr ? bs->vmaddr : bg->vmaddr;
			ghi = rup((bs->vmaddr + bs->vmsize > bg->vmaddr + bg->vmsize ? bs->vmaddr + bs->vmsize : bg->vmaddr + bg->vmsize), PG);
			glo &= ~(PG - 1);
			gbuf = host_alloc(ghi - glo, &pa);
			if (!gbuf) { kcerr(err, errlen, "branch stubs: out of memory"); return -1; }
			um_memacct_add("kc-branch", c->path, gbuf, ghi - glo);
			memcpy(gbuf + (bs->vmaddr - glo), c->im->file + bs->fileoff, bs->filesize);
			memcpy(gbuf + (bg->vmaddr - glo), c->im->file + bg->fileoff, bg->filesize);
		}
		/* pointer fixups: top-level chains (boot KC: all of them; system KC: the GOTs), then per-entry chains */
		if (walk(c, c->im->chained, c->im->chained_size, NULL, gbuf, glo, ghi, err, errlen))
			return -1;
		for (unsigned i = 0; i < nw; i++)
			if (v[i]->loaded && v[i]->sub->chained &&
			    walk(c, v[i]->sub->chained, v[i]->sub->chained_size, v[i], NULL, 0, 0, err, errlen))
				return -1;
		if (gbuf) {
			/* one r-x region: the stubs only read the GOT slots (rip-relative) */
			um_kext_add_region(glo + c->slide, (uint64_t)(uintptr_t)gbuf, ghi - glo, VM_PROT_READ | VM_PROT_EXECUTE);
		}
		/* headers last: they read the KC layout above */
		for (unsigned i = 0; i < nw; i++) {
			struct ent *e = v[i];
			if (!e->loaded)
				continue;
			rewrite_header(e, c->slide);
			if (e->k->kmod_info) {
				uint64_t ko = e->k->kmod_info - c->slide - e->lo;
				if (ko + 196 <= e->hi - e->lo) {   /* kmod_info_t, pack(4): start +180, stop +188 */
					memcpy(&e->k->start, e->buf + ko + 180, 8);
					memcpy(&e->k->stop, e->buf + ko + 188, 8);
				}
			}
			um_kext_append_loaded(e->k);
			if (cfg->verbose)
				fprintf(stderr, "xnu-um kc: %s: run %#llx size %#llx source %p, %u fixups (%u rebound by name), "
				        "kmod_info %#llx start %#llx, %u unresolved\n", e->id, (unsigned long long)e->k->run_mh,
				        (unsigned long long)e->k->size, (void *)e->buf, e->k->nfix, e->k->nrebound,
				        (unsigned long long)e->k->kmod_info, (unsigned long long)e->k->start, e->k->nmissing);
		}
		if (c->stub_used)
			um_kext_add_region(c->stub_run, (uint64_t)(uintptr_t)c->stub_buf, STUB_CAP, VM_PROT_READ | VM_PROT_EXECUTE);
		free(v);
		if (c->fd_open && c->fd >= 0)
			close(c->fd);   /* the private mappings of entries stay valid */
		c->fd = -1;
	}
	return fails;
}

static int g_released;

void um_kc_release(void)
{
	if (g_released)
		return;
	g_released = 1;
	for (struct um_kext *x = um_kext_first(); x; x = x->lnext)
		if (x->kc)
			x->plist = NULL;   /* pointed into the collection's __PRELINK_INFO tree */
	g_ncodeless = 0;
	for (int l = 0; l < KC_MAX; l++) {
		struct kc *c = &g_kc[l];
		if (!c->open)
			continue;
		for (unsigned i = 0; i < c->nents; i++) {
			struct ent *e = &c->ents[i];
			e->dict = NULL;
			if (!e->loaded) {   /* islands are built; um_kc_name_at only names loaded entries (and re-indexes) */
				free(e->syms);
				e->syms = NULL;
				e->nsyms = 0;
			}
		}
		um_pl_free(c->pl);
		c->pl = NULL;
		free(c->xml);
		c->xml = NULL;
		/* the collection file stays mapped for symbol names; drop this process's page-table references (the clean
		   pages stay in the page cache, shared, and fault back in if a crash report needs them) */
		uintptr_t a = (uintptr_t)c->im->file, lo = a & ~(uintptr_t)(PG - 1);
		madvise((void *)lo, (a + c->im->file_size - lo + PG - 1) & ~(uintptr_t)(PG - 1), MADV_DONTNEED);
	}
	malloc_trim(0);
}

/* ---------------- lookups for bundle kexts linked against loaded entries ---------------- */

int um_kc_sym(const char *id, const char *name, uint64_t *run)
{
	struct kc *c = NULL;
	struct ent *e = find_ent(id, &c);
	if (!e || !e->loaded)
		return 0;
	uint64_t v = um_image_sym(e->sub, name);   /* exported (N_EXT, not N_PEXT) symtab entry: Apple vmaddr */
	if (!v || v < e->lo || v >= e->hi)
		return 0;
	*run = v + c->slide;
	return 1;
}

static struct ent *loaded_at(uint64_t run, struct kc **cp, uint64_t *vm)
{
	for (int l = 0; l < KC_MAX; l++) {
		struct kc *c = &g_kc[l];
		if (!c->open || !c->placed)
			continue;
		uint64_t v = run - c->slide;
		struct ent *e = ent_of(c, v, NULL);
		if (e && e->loaded && e->buf) {
			*cp = c;
			*vm = v;
			return e;
		}
	}
	return NULL;
}

void *um_kc_run_ptr(uint64_t run, uint64_t len)
{
	struct kc *c;
	uint64_t vm;
	struct ent *e = g_released ? NULL : loaded_at(run, &c, &vm);
	if (!e || vm + len > e->hi)
		return NULL;
	return e->buf + (vm - e->lo);
}

const char *um_kc_name_at(uint64_t run)
{
	struct kc *c;
	uint64_t vm;
	struct ent *e = loaded_at(run, &c, &vm);
	if (e) {
		index_syms(e);
		uint32_t i = sym_lb(e, vm);
		const char *best = NULL;
		for (; i < e->nsyms && e->syms[i].vm == vm; i++) {   /* external names sort first */
			const char *n = sname(e, i);
			if (!best || (n[0] == '_' && best[0] != '_'))
				best = n;
		}
		return best;
	}
	for (int l = 0; l < KC_MAX; l++)
		for (unsigned i = 0; g_kc[l].open && i < g_kc[l].nstubs; i++)
			if (g_kc[l].stubs[i].run == run)
				return g_kc[l].stubs[i].name;
	return NULL;
}

/* ---------------- C++ ABI check: Apple's kernel vtables vs ours, slot by slot by name ---------------- */

static int same_fn(struct ent *x, uint64_t avm, const char *ours)
{
	index_syms(x);
	for (uint32_t j = sym_lb(x, avm); j < x->nsyms && x->syms[j].vm == avm; j++)
		if (!strcmp(sname(x, j), ours))
			return 1;
	return 0;
}

int um_kc_vtable_diff(FILE *f, struct um_image *kernel, const char *filter, int verbose)
{
	struct kc *c = &g_kc[0];
	struct ent *k = find_ent("com.apple.kernel", NULL);
	if (!c->open || !k) { fprintf(f, "vtable diff: no boot KC open\n"); return -1; }
	static struct um_kc_cfg vc;
	if (!g_cfg) { vc.kernel = kernel; g_cfg = &vc; }
	index_syms(k);
	unsigned nvt = 0, nbad = 0, nmissing = 0;
	uint64_t kend = (uint64_t)(uintptr_t)kernel->base + kernel->map_size;
	for (uint32_t i = 0; i < k->nsyms; i++) {
		const char *nm = sname(k, i);
		if (strncmp(nm, "__ZTV", 5) || (filter && !strstr(nm, filter)))
			continue;
		uint64_t ours = um_image_sym(kernel, nm);
		if (!ours) { nmissing++; if (verbose) fprintf(f, "%s: not in our kernel\n", nm); continue; }
		nvt++;
		uint64_t next = i + 1 < k->nsyms ? k->syms[i + 1].vm : UINT64_MAX;
		const uint64_t *ov = (const uint64_t *)(uintptr_t)(ours + 16);
		unsigned slot = 0, first_bad = UINT32_MAX, nb = 0, alen = 0, olen = 0;
		for (uint64_t a = k->syms[i].vm + 16; a + 8 <= next; a += 8, slot++) {
			const uint8_t *p = fmem(&(struct fctx){ .c = c }, a - c->mh_base, 8);
			uint64_t raw;
			if (!p) break;
			memcpy(&raw, p, 8);
			if (!raw) break;
			uint64_t tvm;
			if ((raw >> 40) == 0xffffffull) {
				tvm = raw;   /* not a chain slot: an absolute (unslid) pointer */
			} else {
				struct um_cfix fx;
				if (um_cfix_decode(DYLD_CHAINED_PTR_X86_64_KERNEL_CACHE, raw, &fx) || fx.cache_level) break;
				tvm = c->base + fx.target;
			}
			uint32_t prot = 0;
			struct ent *x = ent_of(c, tvm, &prot);
			if (!x || !(prot & VM_PROT_EXECUTE)) break;
			alen++;
			uint64_t o = olen == slot && (uint64_t)(uintptr_t)&ov[slot + 1] <= kend && ov[slot] ? um_pac_strip(ov[slot]) : 0;
			if (o) olen++;
			const char *on = o ? um_sym_at(o) : NULL;
			if (!on || !same_fn(x, tvm, on)) {
				if (first_bad == UINT32_MAX) first_bad = slot;
				nb++;
				if (verbose && nb <= 4) {
					uint64_t dummy; const char *an = NULL; uint64_t off;
					rebind(x, tvm, &dummy, &an, &off);
					fprintf(f, "  %s slot %u: Apple %s, ours %s\n", nm, slot, an ? an : "?", on ? on : "(end)");
				}
			}
		}
		while (olen == alen && (uint64_t)(uintptr_t)&ov[olen + 1] <= kend && ov[olen] && olen < 4096) olen++;
		if (nb || alen != olen) {
			nbad++;
			fprintf(f, "vtable %s: %u Apple slots, %u ours, %u differ (first at slot %u)\n", nm, alen, olen, nb,
			        first_bad == UINT32_MAX ? alen : first_bad);
		}
	}
	fprintf(f, "vtable diff: %u vtables compared, %u differ, %u Apple vtables not in our kernel\n", nvt, nbad, nmissing);
	return (int)nbad;
}
