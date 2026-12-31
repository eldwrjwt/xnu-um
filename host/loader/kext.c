/*
 * xnu-um host: kxld-style kext linking (see kext.h for the model).
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#define _GNU_SOURCE
#include "kext.h"
#include "kc.h"
#include "loader_int.h"
#include "macho_defs.h"
#include "plist.h"
#include <dirent.h>
#include <errno.h>
#include <malloc.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

static struct um_kext *g_kexts, *g_load_first, *g_load_last;
static unsigned g_nloaded;
static char *g_builtin[64];
static unsigned g_nbuiltin;
static const struct um_kext_cfg *g_cfg;

static void kerr(char *err, size_t n, const char *fmt, ...)
{
	if (!err || !n)
		return;
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(err, n, fmt, ap);
	va_end(ap);
}

static char *xstrdup(const char *s) { return s ? strdup(s) : NULL; }

static char *read_file(const char *path, size_t *len)
{
	FILE *f = fopen(path, "rb");
	if (!f)
		return NULL;
	if (fseek(f, 0, SEEK_END)) { fclose(f); return NULL; }
	long n = ftell(f);
	rewind(f);
	char *b = n >= 0 ? malloc((size_t)n + 1) : NULL;
	if (!b || fread(b, 1, (size_t)n, f) != (size_t)n) { free(b); fclose(f); return NULL; }
	fclose(f);
	b[n] = 0;
	*len = (size_t)n;
	return b;
}

static int is_dir(const char *p) { struct stat st; return !stat(p, &st) && S_ISDIR(st.st_mode); }
static int is_file(const char *p) { struct stat st; return !stat(p, &st) && S_ISREG(st.st_mode); }

/* ---------------- kernel-provided bundle ids ---------------- */

void um_kext_builtin(const char *id)
{
	if (g_nbuiltin < sizeof(g_builtin) / sizeof(g_builtin[0]))
		g_builtin[g_nbuiltin++] = strdup(id);
}

static int id_is_builtin(const char *id)
{
	if (!strncmp(id, "com.apple.kpi.", 14) || !strcmp(id, "com.apple.kernel") || !strncmp(id, "com.apple.kernel.", 17) ||
	    !strcmp(id, "com.apple.kec.corecrypto") || !strcmp(id, "com.apple.kec.pthread"))
		return 1;
	for (unsigned i = 0; i < g_nbuiltin; i++)
		if (!strcmp(g_builtin[i], id))
			return 1;
	return 0;
}

int um_kext_is_builtin(const char *id) { return id_is_builtin(id); }

/* P-B2 builtin-kexts.json: every "id": "..." member (a full JSON parser is not needed for this file) */
int um_kext_builtin_file(const char *path)
{
	size_t len;
	char *t = read_file(path, &len);
	if (!t)
		return -1;
	int n = 0;
	for (char *p = t; (p = strstr(p, "\"id\"")); ) {
		p += 4;
		while (*p == ' ' || *p == ':' || *p == '\t' || *p == '\n') p++;
		if (*p != '"') continue;
		char *e = strchr(++p, '"');
		if (!e) break;
		*e = 0;
		if (!id_is_builtin(p)) { um_kext_builtin(p); n++; }
		p = e + 1;
	}
	free(t);
	return n;
}

/*
 * P-B2 builtins from the kernel image itself: drivers/UMBuiltinKexts `um_builtin_kexts[]` (struct um_builtin_kext:
 * id, version, compat, flags, bundle_path; 40 bytes) and `um_builtin_kexts_count`. This is the authority: an id
 * listed there is provided by the image, so a KC copy of it is never loaded (it would register a second
 * OSMetaClass set for the same classes). Count, or -1 if the image has no table.
 */
static const uint8_t *kva(const struct um_image *k, uint64_t va, uint64_t len)
{
	uint64_t lo = k->vmlo + k->slide;
	if (!k->base || va < lo || va - lo + len > k->map_size)
		return NULL;
	return k->base + (va - lo);
}

int um_kext_builtins_from_kernel(struct um_image *k)
{
	uint64_t tab = um_image_sym(k, "_um_builtin_kexts"), cnt = um_image_sym(k, "_um_builtin_kexts_count");
	const uint8_t *cp = cnt ? kva(k, cnt, 4) : NULL;
	if (!tab || !cp)
		return -1;
	uint32_t n;
	memcpy(&n, cp, 4);
	int added = 0;
	for (uint32_t i = 0; i < n && i < 1024; i++) {
		const uint8_t *e = kva(k, tab + 40ull * i, 40);
		uint64_t idp;
		if (!e)
			return -1;
		memcpy(&idp, e, 8);
		const char *id = (const char *)kva(k, idp, 1);
		if (!id || !memchr(id, 0, (size_t)(k->map_size - (idp - (k->vmlo + k->slide)))))
			return -1;
		if (!id_is_builtin(id)) { um_kext_builtin(id); added++; }
	}
	return added;
}

/* ---------------- registry ---------------- */

static struct um_kext *find_id(const char *id)
{
	for (struct um_kext *k = g_kexts; k; k = k->next)
		if (k->id && !strcmp(k->id, id))
			return k;
	return NULL;
}

static void add_kext(struct um_kext *k)
{
	k->next = g_kexts;
	g_kexts = k;
}

struct um_kext *um_kext_find(const char *id) { return find_id(id); }

void um_kext_append_loaded(struct um_kext *k)
{
	if (!find_id(k->id))
		add_kext(k);
	k->order = ++g_nloaded;
	if (g_load_last) g_load_last->lnext = k; else g_load_first = k;
	g_load_last = k;
}

void um_kext_note_missing(struct um_kext *k, const char *name, uint64_t stub)
{
	for (struct um_kext_missing *m = k->missing; m; m = m->next)
		if (!strcmp(m->name, name))
			return;
	struct um_kext_missing *m = calloc(1, sizeof(*m));
	m->name = strdup(name);
	m->stub = stub;
	m->next = k->missing;
	k->missing = m;
	k->nmissing++;
}

struct um_region { uint64_t load, src, size; uint32_t prot; };
static struct um_region *g_regions;
static unsigned g_nregions;

int um_kext_add_region(uint64_t load, uint64_t src, uint64_t size, uint32_t prot)
{
	struct um_region *r = realloc(g_regions, (g_nregions + 1) * sizeof(*r));
	if (!r)
		return -1;
	g_regions = r;
	g_regions[g_nregions++] = (struct um_region){ load, src, size, prot };
	um_memacct_add("run-copy", "region", (void *)(uintptr_t)load, size);
	return 0;
}

/* ---------------- host sources (kext.h) ---------------- */

static struct { void *p; uint64_t len; } *g_src;
static unsigned g_nsrc, g_capsrc;
static int g_src_released;

void um_src_add(void *p, uint64_t size)
{
	if (!p || !size)
		return;
	if (g_nsrc == g_capsrc) {
		unsigned nc = g_capsrc ? g_capsrc * 2 : 64;
		void *v = realloc(g_src, nc * sizeof(*g_src));
		if (!v)
			return;   /* not released then: costs memory, never correctness */
		g_src = v;
		g_capsrc = nc;
	}
	g_src[g_nsrc].p = p;
	g_src[g_nsrc++].len = size;
}

void *um_src_alloc(uint64_t size)
{
	size = (size + 4095) & ~4095ull;
	void *p = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
	if (p == MAP_FAILED)
		return NULL;
	um_src_add(p, size);
	return p;
}

uint64_t um_kext_release_sources(void)
{
	if (g_src_released)
		return 0;
	g_src_released = 1;
	uint64_t tot = 0;
	for (unsigned i = 0; i < g_nsrc; i++) {
		/* replace with an inaccessible reservation: a late reader faults at a recognizable address */
		void *p = mmap(g_src[i].p, g_src[i].len, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED, -1, 0);
		if (p != MAP_FAILED)
			tot += g_src[i].len;
	}
	malloc_trim(0);
	return tot;
}

static const struct um_pl *arch_key(const struct um_pl *d, const char *key)
{
	char k2[96];
	snprintf(k2, sizeof(k2), "%s_x86_64", key);
	const struct um_pl *v = um_pl_get(d, k2);
	return v ? v : um_pl_get(d, key);
}

/* .../System/Library/Extensions/X.kext -> "/System/Library/Extensions/X.kext" (else the path itself) */
static char *prelink_path_of(const char *bundle)
{
	const char *s = strstr(bundle, "/System/Library/");
	if (!s) s = strstr(bundle, "/Library/Extensions/");
	if (s)
		return strdup(s);
	/* a loose bundle elsewhere (build tree): OSKext gets it as /Library/Extensions/X.kext */
	size_t l = strlen(bundle);
	while (l > 1 && bundle[l - 1] == '/') l--;
	const char *b = bundle + l;
	while (b > bundle && b[-1] != '/') b--;
	if (l - (size_t)(b - bundle) < 6 || strncmp(bundle + l - 5, ".kext", 5))
		return strdup(bundle);
	char p[1024];
	snprintf(p, sizeof(p), "/Library/Extensions/%.*s", (int)(l - (size_t)(b - bundle)), b);
	return strdup(p);
}

/* parse a bundle directory (Contents/Info.plist or flat Info.plist) */
static struct um_kext *bundle_open(const char *dir, char *err, size_t errlen)
{
	char p[4096];
	size_t len = 0;
	char *txt = NULL;
	int flat = 0;
	snprintf(p, sizeof(p), "%s/Contents/Info.plist", dir);
	if (!(txt = read_file(p, &len))) {
		snprintf(p, sizeof(p), "%s/Info.plist", dir);
		if (!(txt = read_file(p, &len))) { kerr(err, errlen, "%s: no Info.plist", dir); return NULL; }
		flat = 1;
	}
	char perr[256];
	struct um_pl *pl = um_pl_parse(txt, len, perr, sizeof(perr));
	if (!pl || pl->type != UM_PL_DICT) {
		kerr(err, errlen, "%s: %s", p, pl ? "root is not a dict" : perr);
		um_pl_free(pl);
		free(txt);
		return NULL;
	}
	const char *id = um_pl_str(pl, "CFBundleIdentifier");
	if (!id) { kerr(err, errlen, "%s: no CFBundleIdentifier", p); um_pl_free(pl); free(txt); return NULL; }
	struct um_kext *k = calloc(1, sizeof(*k));
	k->id = strdup(id);
	k->version = xstrdup(um_pl_str(pl, "CFBundleVersion"));
	k->bundle_path = strdup(dir);
	k->prelink_path = prelink_path_of(dir);
	k->plist = pl;
	k->plist_text = txt;
	k->plist_len = len;
	const struct um_pl *ex = arch_key(pl, "CFBundleExecutable");
	if (ex && ex->type == UM_PL_STRING && ex->str[0]) {
		snprintf(p, sizeof(p), flat ? "%s/%s" : "%s/Contents/MacOS/%s", dir, ex->str);
		k->exe_path = strdup(p);
	}
	const struct um_pl *libs = arch_key(pl, "OSBundleLibraries");
	if (libs && libs->type == UM_PL_DICT) {
		unsigned n = 0;
		for (const struct um_pl *c = libs->child; c; c = c->next) n++;
		k->deps = calloc(n ? n : 1, sizeof(char *));
		for (const struct um_pl *c = libs->child; c; c = c->next)
			if (c->key) k->deps[k->ndeps++] = strdup(c->key);
	}
	k->builtin = id_is_builtin(k->id);
	return k;
}

static void index_dir(const char *dir, int depth)
{
	if (depth > 4)
		return;
	DIR *d = opendir(dir);
	if (!d)
		return;
	struct dirent *e;
	while ((e = readdir(d))) {
		size_t l = strlen(e->d_name);
		if (e->d_name[0] == '.' || l < 6 || strcmp(e->d_name + l - 5, ".kext"))
			continue;
		char p[4096], err[256];
		snprintf(p, sizeof(p), "%s/%s", dir, e->d_name);
		if (!is_dir(p))
			continue;
		struct um_kext *k = bundle_open(p, err, sizeof(err));
		if (k && !find_id(k->id))
			add_kext(k);
		else if (!k && g_cfg && g_cfg->verbose)
			fprintf(stderr, "xnu-um kext: skipping %s\n", err);
		char pl[4200];
		snprintf(pl, sizeof(pl), "%s/Contents/PlugIns", p);
		index_dir(pl, depth + 1);
	}
	closedir(d);
}

int um_kext_add_dir(const char *dir, char *err, size_t errlen)
{
	if (!is_dir(dir)) { kerr(err, errlen, "%s: not a directory", dir); return -1; }
	index_dir(dir, 0);
	return 0;
}

struct um_kext *um_kext_request(const char *what, char *err, size_t errlen)
{
	struct um_kext *k = NULL;
	char tmp[4096];
	if (is_dir(what)) {
		size_t l = strlen(what);
		while (l > 1 && what[l - 1] == '/') l--;
		snprintf(tmp, sizeof(tmp), "%.*s", (int)l, what);
		for (struct um_kext *x = g_kexts; x; x = x->next)
			if (x->bundle_path && !strcmp(x->bundle_path, tmp)) { k = x; break; }
		if (!k) {
			if (!(k = bundle_open(tmp, err, errlen))) return NULL;
			struct um_kext *dup = find_id(k->id);
			if (dup) k = dup; else add_kext(k);
		}
	} else if (is_file(what)) {
		/* X.kext/Contents/MacOS/X -> its bundle, else a bare binary without Info.plist */
		snprintf(tmp, sizeof(tmp), "%s", what);
		char *m = strstr(tmp, ".kext/Contents/MacOS/");
		if (m) {
			m[5] = 0;
			return um_kext_request(tmp, err, errlen);
		}
		k = calloc(1, sizeof(*k));
		const char *b = strrchr(what, '/');
		snprintf(tmp, sizeof(tmp), "local.%s", b ? b + 1 : what);
		k->id = strdup(tmp);
		k->exe_path = strdup(what);
		k->bundle_path = strdup(what);
		k->prelink_path = strdup(what);
		add_kext(k);
	} else {
		k = find_id(what);
		if (!k) { kerr(err, errlen, "%s: no such file and no indexed kext with that bundle id (use --kext-dir)", what); return NULL; }
	}
	if (k->builtin) {
		kerr(err, errlen, "%s is provided by the kernel image (not loaded)", k->id);
		return NULL;
	}
	k->requested = 1;
	return k;
}

struct um_kext *um_kext_first(void) { return g_load_first; }

/* OSBundleLibraries of requested bundles (through bundle dependencies) that only an open KC provides */
static unsigned want_kc(struct um_kext *k, int depth)
{
	unsigned n = 0;
	if (depth > 32 || k->kc)
		return 0;
	for (unsigned i = 0; i < k->ndeps; i++) {
		const char *id = k->deps[i];
		struct um_kext *d = find_id(id);
		if (id_is_builtin(id) || (d && d->builtin))
			continue;
		if (d && !d->kc)
			n += want_kc(d, depth + 1);   /* a bundle from --kext-dir / --kext: its own deps */
		else if (!d && um_kc_has(id) && !um_kc_request(id))
			n++;
	}
	return n;
}

int um_kext_request_kc_deps(void)
{
	unsigned n = 0;
	for (struct um_kext *k = g_kexts; k; k = k->next)
		if (k->requested)
			n += want_kc(k, 0);
	return (int)n;
}

uint64_t um_kext_run_base_for(struct um_image *kernel)
{
	/* xnu/machine/um/um_kext.cpp (P-M7) refuses kexts whose __TEXT is not a run address in the basement */
	return um_image_sym(kernel, "_um_kext_prelink_section") ? UM_KC_RUN_TOP : 0;
}

/* ---------------- symbol sets (kernel-provided ids with a binary in an indexed directory) ---------------- */

static int cmpstr(const void *a, const void *b) { return strcmp(*(char *const *)a, *(char *const *)b); }

static void load_symset(struct um_kext *k)
{
	if (k->state == 2 || !k->exe_path || !is_file(k->exe_path)) { k->state = 2; return; }
	char err[256];
	struct um_image *im = um_image_open(k->exe_path, g_cfg->kernel->cputype, err, sizeof(err));
	k->state = 2;
	if (!im || !im->symtab)
		return;
	k->setsyms = calloc(im->nsyms ? im->nsyms : 1, sizeof(char *));
	k->aliases = calloc(im->nsyms * 2 + 2, sizeof(char *));
	for (uint32_t i = 0; i < im->nsyms; i++) {
		struct nlist_64 n;
		memcpy(&n, im->symtab + (uint64_t)i * sizeof(n), sizeof(n));
		if ((n.n_type & N_STAB) || n.n_strx >= im->strsize)
			continue;
		const char *nm = im->strtab + n.n_strx;
		if (!nm[0])
			continue;
		k->setsyms[k->nsetsyms++] = strdup(nm);
		if ((n.n_type & N_TYPE) == N_INDR && n.n_value < im->strsize && strcmp(nm, im->strtab + n.n_value)) {
			k->aliases[2 * k->naliases] = strdup(nm);
			k->aliases[2 * k->naliases + 1] = strdup(im->strtab + n.n_value);
			k->naliases++;
		}
	}
	qsort(k->setsyms, k->nsetsyms, sizeof(char *), cmpstr);
}

static int set_has(const struct um_kext *k, const char *name)
{
	return k->nsetsyms && bsearch(&name, k->setsyms, k->nsetsyms, sizeof(char *), cmpstr) != NULL;
}

/* ---------------- resolution ---------------- */

struct lctx {
	struct um_kext *k;
	struct um_kext **sets; unsigned nsets;    /* kernel-provided ids in the closure */
};

/*
 * P-G9: parent vtable slots by name. A family kext's virtual methods can be KC-local symbols (n_type N_SECT without
 * N_EXT, for example IOGraphicsAccelerator2::getWorkLoop() const). A subclass still reaches them by name: an
 * inherited slot is an external relocation to the parent's method, and an override's super-call is a branch to it.
 * kxld binds these through the parent's vtable, so the name gets the address in the parent's slot. That is the
 * function the parent class itself dispatches to. It is a last resort, only for names no closure member or the
 * kernel exports. A name seen with two different addresses is ambiguous and stays unresolved.
 */
static void slotbind_add(struct um_kext *k, const char *name, uint64_t addr)
{
	if (!name || !addr || strncmp(name, "__Z", 3))
		return;
	if (k->nsb == k->sbcap) {
		k->sbcap = k->sbcap ? k->sbcap * 2 : 256;
		k->sb = realloc(k->sb, k->sbcap * sizeof(*k->sb));
	}
	k->sb[k->nsb].name = (char *)name;   /* borrowed until slotbind_finish */
	k->sb[k->nsb].addr = addr;
	k->sb[k->nsb++].used = 0;
}

static int sb_cmp(const void *a, const void *b)
{
	const struct um_kext_slotbind *x = a, *y = b;
	int c = strcmp(x->name, y->name);
	return c ? c : (x->addr < y->addr ? -1 : x->addr > y->addr);
}

/* sort by name, drop repeats, mark names with two addresses ambiguous (addr 0), own the surviving names */
static void slotbind_finish(struct um_kext *k)
{
	if (!k->nsb)
		return;
	qsort(k->sb, k->nsb, sizeof(*k->sb), sb_cmp);
	unsigned o = 0;
	for (unsigned i = 0; i < k->nsb; i++) {
		if (o && !strcmp(k->sb[o - 1].name, k->sb[i].name)) {
			if (k->sb[o - 1].addr != k->sb[i].addr)
				k->sb[o - 1].addr = 0;
			continue;
		}
		k->sb[o++] = k->sb[i];
	}
	k->nsb = o;
	for (unsigned i = 0; i < o; i++)
		k->sb[i].name = strdup(k->sb[i].name);
}

static void slotbind_free(struct um_kext *k)
{
	for (unsigned i = 0; i < k->nsb; i++)
		free(k->sb[i].name);
	free(k->sb);
	k->sb = NULL;
	k->nsb = k->sbcap = 0;
}

static int slotbind_find(struct um_kext *k, const char *name, uint64_t *out)
{
	unsigned lo = 0, hi = k->nsb;
	while (lo < hi) {
		unsigned mid = lo + (hi - lo) / 2;
		int c = strcmp(k->sb[mid].name, name);
		if (!c) {
			struct um_kext_slotbind *b = &k->sb[mid];
			if (!b->addr)
				return 0;
			if (!b->used) {
				b->used = 1;
				k->nslotbound++;
				if (g_cfg && g_cfg->verbose)
					fprintf(stderr, "xnu-um kext: %s: %s bound by parent slot address %#llx\n", k->id, name,
					        (unsigned long long)b->addr);
			}
			*out = b->addr;
			return 1;
		}
		if (c < 0) lo = mid + 1; else hi = mid;
	}
	return 0;
}

static int resolve_name(struct lctx *c, const char *name, uint64_t *out)
{
	for (unsigned i = 0; i < c->k->nclosure; i++) {
		struct um_kext *d = c->k->closure[i];
		uint64_t v = 0;
		if (d->img)
			v = um_image_sym(d->img, name);
		else if (d->kc && d->state == 2 && !um_kc_sym(d->id, name, &v))
			v = 0;
		if (v) { *out = v; return 1; }
	}
	const char *kn = name;
	for (unsigned s = 0; s < c->nsets; s++)
		for (unsigned a = 0; a < c->sets[s]->naliases; a++)
			if (!strcmp(c->sets[s]->aliases[2 * a], name)) { kn = c->sets[s]->aliases[2 * a + 1]; s = c->nsets; break; }
	uint64_t v = um_image_sym(g_cfg->kernel, kn);
	if (v) { *out = v; return 1; }
	return slotbind_find(c->k, name, out);
}

static int cb_resolve(void *ctx, const char *name, uint64_t *out) { return resolve_name(ctx, name, out); }

static int ov_cmp(const void *a, const void *b)
{
	const struct um_kext_override *x = a, *y = b;
	return x->vm < y->vm ? -1 : x->vm > y->vm;
}

static const char *cb_override(void *ctx, uint64_t vm)
{
	struct lctx *c = ctx;
	struct um_kext_override key = { vm, NULL };
	struct um_kext_override *o = c->k->nov ? bsearch(&key, c->k->ov, c->k->nov, sizeof(key), ov_cmp) : NULL;
	return o ? o->name : NULL;
}

static int is_cxx_function(const char *n)
{
	size_t l = strlen(n);
	return !strncmp(n, "__Z", 3) && strncmp(n, "__ZTV", 5) && strncmp(n, "__ZTI", 5) && strncmp(n, "__ZTS", 5) && l && n[l - 1] != 'E';
}

static uint64_t make_stub(struct um_image *im, const char *name)
{
	size_t nl = strlen(name) + 1;
	uint8_t *p = um_island_alloc(im, 24 + nl);
	if (!p)
		return 0;
	uint64_t fn = (uint64_t)(uintptr_t)um_kext_unresolved_call;
	if (im->cputype == CPU_TYPE_X86_64) {
		static const uint8_t code[16] = { 0x48, 0x8d, 0x3d, 17, 0, 0, 0,   /* lea 24(%rip), %rdi: name */
		                                  0xff, 0x25, 3, 0, 0, 0,          /* jmp *16(%rip) */
		                                  0x0f, 0x0b, 0x90 };              /* ud2; nop */
		memcpy(p, code, 16);
	} else {
		static const uint32_t code[4] = { 0x100000C0u /* adr x0, #24 */, 0x58000070u /* ldr x16, #12 */,
		                                  0xd61f0200u /* br x16 */, 0xd503201fu /* nop */ };
		memcpy(p, code, 16);
	}
	memcpy(p + 16, &fn, 8);
	memcpy(p + 24, name, nl);
	return um_image_run_of(im, p);
}

static uint64_t cb_missing(void *ctx, struct um_image *im, const char *name, int is_branch)
{
	struct lctx *c = ctx;
	struct um_kext_missing *m;
	for (m = c->k->missing; m; m = m->next)
		if (!strcmp(m->name, name))
			break;
	if (!m) {
		m = calloc(1, sizeof(*m));
		m->name = strdup(name);
		for (unsigned s = 0; s < c->nsets && !m->owner; s++)
			if (set_has(c->sets[s], name))
				m->owner = c->sets[s]->id;
		m->next = c->k->missing;
		c->k->missing = m;
		c->k->nmissing++;
	}
	if (!is_branch && !is_cxx_function(name))
		return 0;
	if (!m->stub)
		m->stub = make_stub(im, name);
	return m->stub;
}

void um_kext_unresolved_call(const char *name)
{
	char b[512];
	int n = snprintf(b, sizeof(b), "\nxnu-um: kext code called an unresolved import: %s\n", name ? name : "?");
	if (n > 0 && write(2, b, (size_t)n) < 0) {
	}
	__builtin_trap();
}

/* ---------------- C++ vtable patching (kxld_vtable_patch semantics) ---------------- */

struct rel { uint64_t vm; const char *ext; };     /* ext = undefined symbol name for external relocations */
struct vt { char *name; uint64_t vm; unsigned n; char **child; int *child_ext; char **patched; int done; };

struct vctx {
	struct um_kext *k;
	struct um_image *im;
	struct lctx *lc;
	struct rel *rels; uint32_t nrels;
	struct vt *vts; unsigned nvts;
};

static int rel_cmp(const void *a, const void *b)
{
	const struct rel *x = a, *y = b;
	return x->vm < y->vm ? -1 : x->vm > y->vm;
}

static const struct rel *rel_at(struct vctx *v, uint64_t vm)
{
	struct rel key = { vm, NULL };
	return v->nrels ? bsearch(&key, v->rels, v->nrels, sizeof(key), rel_cmp) : NULL;
}

static int file_u64(struct um_image *im, uint64_t vm, uint64_t *out)
{
	for (uint32_t i = 0; i < im->nsegs; i++) {
		const struct um_seg *g = &im->segs[i];
		if (vm >= g->vmaddr && vm + 8 <= g->vmaddr + g->vmsize) {
			uint64_t off = vm - g->vmaddr;
			if (off + 8 > g->filesize) { *out = 0; return 0; }
			memcpy(out, im->file + g->fileoff + off, 8);
			return 0;
		}
	}
	return -1;
}

static const char *local_name_at(struct um_image *im, uint64_t vm)
{
	const char *best = NULL;
	for (uint32_t i = 0; i < im->nsyms; i++) {
		struct nlist_64 n;
		memcpy(&n, im->symtab + (uint64_t)i * sizeof(n), sizeof(n));
		if (!(n.n_type & N_STAB) && (n.n_type & N_TYPE) == N_SECT && n.n_value == vm && n.n_strx < im->strsize) {
			const char *nm = im->strtab + n.n_strx;
			if (!best || ((n.n_type & N_EXT) && nm[0] == '_'))
				best = nm;
		}
	}
	return best;
}

static void collect_relocs(struct vctx *v)
{
	struct um_image *im = v->im;
	if (!im->dysymtab)
		return;
	struct dysymtab_command d;
	memcpy(&d, im->dysymtab, sizeof(d));
	uint64_t base = im->nsegs ? im->segs[0].vmaddr : 0;
	uint32_t tot = d.nextrel + d.nlocrel;
	v->rels = calloc(tot ? tot : 1, sizeof(*v->rels));
	const struct { uint32_t off, n; } t[2] = { { d.extreloff, d.nextrel }, { d.locreloff, d.nlocrel } };
	for (int j = 0; j < 2; j++) {
		if (!t[j].n || t[j].off > im->file_size || (uint64_t)t[j].n * 8 > im->file_size - t[j].off)
			continue;
		for (uint32_t i = 0; i < t[j].n; i++) {
			struct relocation_info r;
			memcpy(&r, im->file + t[j].off + (uint64_t)i * 8, 8);
			if ((uint32_t)r.r_address & R_SCATTERED)
				continue;
			struct rel *e = &v->rels[v->nrels++];
			e->vm = base + (uint64_t)(int64_t)r.r_address;
			e->ext = NULL;
			if (R_EXTERN(r.r_info) && R_SYMBOLNUM(r.r_info) < im->nsyms) {
				struct nlist_64 n;
				memcpy(&n, im->symtab + (uint64_t)R_SYMBOLNUM(r.r_info) * sizeof(n), sizeof(n));
				if ((n.n_type & N_TYPE) == N_UNDF && n.n_strx < im->strsize)
					e->ext = im->strtab + n.n_strx;
			}
		}
	}
	qsort(v->rels, v->nrels, sizeof(*v->rels), rel_cmp);
}

/* child vtable from the unlinked image: slots after the 2-entry header while nonzero or relocated */
static struct vt *vt_local(struct vctx *v, const char *name)
{
	for (unsigned i = 0; i < v->nvts; i++)
		if (!strcmp(v->vts[i].name, name))
			return &v->vts[i];
	uint64_t vm = um_image_local_def(v->im, name);
	if (!vm)
		return NULL;
	struct vt *t = &v->vts[v->nvts++];
	memset(t, 0, sizeof(*t));
	t->name = strdup(name);
	t->vm = vm;
	unsigned cap = 0;
	for (uint64_t a = vm + 16;; a += 8) {
		uint64_t val = 0;
		const struct rel *r = rel_at(v, a);
		if (file_u64(v->im, a, &val) || (!val && !r))
			break;
		if (t->n == cap) {
			cap = cap ? cap * 2 : 32;
			t->child = realloc(t->child, cap * sizeof(char *));
			t->child_ext = realloc(t->child_ext, cap * sizeof(int));
		}
		if (r && r->ext) { t->child[t->n] = (char *)r->ext; t->child_ext[t->n] = 1; }
		else { t->child[t->n] = (char *)local_name_at(v->im, val); t->child_ext[t->n] = 0; }
		t->n++;
	}
	t->patched = calloc(t->n ? t->n : 1, sizeof(char *));
	return t;
}

/* parent vtable already linked (kernel or a dependency): runtime entries until a zero slot */
static int vt_external(struct vctx *v, const char *name, char ***names, unsigned *n)
{
	uint64_t a;
	if (!resolve_name(v->lc, name, &a))
		return -1;
	unsigned cap = 0;
	*names = NULL;
	*n = 0;
	/* the parent is linked for its run address: read its slots through the host bytes (an image of ours, or a
	   KC entry placed by kc.c) and name them in either */
	for (uint64_t at = a + 16; *n < 4096; at += 8) {
		const void *p = um_run_ptr(at, 8);
		if (!p)
			p = um_kc_run_ptr(at, 8);
		uint64_t e;
		if (!p)
			break;
		memcpy(&e, p, 8);
		if (!(e = um_pac_strip(e)))
			break;
		if (*n == cap) { cap = cap ? cap * 2 : 64; *names = realloc(*names, cap * sizeof(char *)); }
		const char *nm = um_sym_at(e);
		if (!nm)
			nm = um_kc_name_at(e);
		(*names)[(*n)++] = (char *)nm;
		slotbind_add(v->k, nm, e);   /* P-G9 */
	}
	return 0;
}

static void add_override(struct um_kext *k, uint64_t vm, const char *name)
{
	if (k->nov == k->ovcap) {
		k->ovcap = k->ovcap ? k->ovcap * 2 : 16;
		k->ov = realloc(k->ov, k->ovcap * sizeof(*k->ov));
	}
	k->ov[k->nov].vm = vm;
	k->ov[k->nov++].name = strdup(name);
}

static void vlog(struct vctx *v, const char *fmt, ...)
{
	if (!g_cfg->verbose)
		return;
	va_list ap;
	va_start(ap, fmt);
	fprintf(stderr, "xnu-um kext: %s: ", v->k->id);
	vfprintf(stderr, fmt, ap);
	fputc('\n', stderr);
	va_end(ap);
}

/* patch child against parent names; returns 0 ok, -1 error (kxld would fail the link) */
static int vt_patch(struct vctx *v, struct vt *c, char **pn, unsigned np, const char *cls)
{
	int bad = 0;
	if (c->n < np) {
		vlog(v, "vtable %s has %u slots, fewer than its parent's %u (malformed)", c->name, c->n, np);
		return -1;
	}
	char pfx[512];
	snprintf(pfx, sizeof(pfx), "__ZN%s", cls ? cls : "");
	for (unsigned i = 0; i < c->n; i++) {
		c->patched[i] = c->child[i];
		if (i >= np || !c->child[i] || !pn[i] || !c->child_ext[i])
			continue;
		if (!strcmp(c->child[i], "___cxa_pure_virtual") || !strcmp(c->child[i], pn[i]))
			continue;
		if (strstr(pn[i], "_RESERVED")) {
			vlog(v, "vtable %s slot %u: %s overrides the parent's pad slot %s (parent out of date)", c->name, i, c->child[i], pn[i]);
			bad = 1;
			continue;
		}
		uint64_t dummy;
		if (cls && !strncmp(c->child[i], pfx, strlen(pfx)) && !resolve_name(v->lc, c->child[i], &dummy)) {
			vlog(v, "vtable %s slot %u: class declares %s without implementing it", c->name, i, c->child[i]);
			bad = 1;
			continue;
		}
		add_override(v->k, c->vm + 16 + 8ull * i, pn[i]);
		vlog(v, "vtable %s slot %u: patching %s with %s", c->name, i, c->child[i], pn[i]);
		c->patched[i] = pn[i];
		v->k->nvt_patched++;
	}
	return bad ? -1 : 0;
}

static int ends_with(const char *s, const char *suf)
{
	size_t a = strlen(s), b = strlen(suf);
	return a > b && !strcmp(s + a - b, suf);
}

static void patch_vtables(struct um_kext *k, struct um_image *im, struct lctx *lc)
{
	struct vctx v = { k, im, lc, NULL, 0, NULL, 0 };
	if (!im->symtab)
		return;
	collect_relocs(&v);
	/* super-metaclass pointers */
	unsigned nsmcp = 0;
	for (uint32_t i = 0; i < im->nsyms; i++) {
		struct nlist_64 n;
		memcpy(&n, im->symtab + (uint64_t)i * sizeof(n), sizeof(n));
		if (!(n.n_type & N_STAB) && (n.n_type & N_TYPE) == N_SECT && n.n_strx < im->strsize &&
		    !strncmp(im->strtab + n.n_strx, "__ZN", 4) && ends_with(im->strtab + n.n_strx, "10superClassE"))
			nsmcp++;
	}
	if (!nsmcp) { free(v.rels); return; }
	v.vts = calloc(nsmcp * 2 + 2, sizeof(*v.vts));
	struct todo { char cls[256], sup[256]; uint64_t smcp; int done; } *td = calloc(nsmcp, sizeof(*td));
	unsigned nt = 0;
	for (uint32_t i = 0; i < im->nsyms; i++) {
		struct nlist_64 n;
		memcpy(&n, im->symtab + (uint64_t)i * sizeof(n), sizeof(n));
		if ((n.n_type & N_STAB) || (n.n_type & N_TYPE) != N_SECT || n.n_strx >= im->strsize)
			continue;
		const char *nm = im->strtab + n.n_strx;
		if (strncmp(nm, "__ZN", 4) || !ends_with(nm, "10superClassE"))
			continue;
		struct todo *t = &td[nt];
		snprintf(t->cls, sizeof(t->cls), "%.*s", (int)(strlen(nm) - 4 - 13), nm + 4);
		const struct rel *r = rel_at(&v, n.n_value);
		const char *meta = NULL;
		if (r && r->ext) meta = r->ext;
		else { uint64_t val = 0; if (!file_u64(im, n.n_value, &val) && val) meta = local_name_at(im, val); }
		if (!meta || strncmp(meta, "__ZN", 4) || !ends_with(meta, "10gMetaClassE")) {
			vlog(&v, "class %s: cannot find its super metaclass (%s)", t->cls, meta ? meta : "no relocation");
			k->nvt_errors++;
			continue;
		}
		snprintf(t->sup, sizeof(t->sup), "%.*s", (int)(strlen(meta) - 4 - 13), meta + 4);
		t->smcp = n.n_value;
		nt++;
	}
	k->nvtables = nt;
	char vn[600], sn[600];
	for (int progress = 1; progress;) {
		progress = 0;
		for (unsigned i = 0; i < nt; i++) {
			struct todo *t = &td[i];
			if (t->done)
				continue;
			snprintf(vn, sizeof(vn), "__ZTV%s", t->cls);
			struct vt *c = vt_local(&v, vn);
			if (!c) { vlog(&v, "class %s: no vtable %s", t->cls, vn); t->done = 1; k->nvt_errors++; continue; }
			snprintf(sn, sizeof(sn), "__ZTV%s", t->sup);
			char **pn = NULL;
			unsigned np = 0;
			int ext_parent = 0;
			if (um_image_local_def(im, sn)) {
				struct vt *p = vt_local(&v, sn);
				if (!p || !p->done) continue;     /* parent in this kext not patched yet */
				pn = p->patched;
				np = p->n;
			} else if (!vt_external(&v, sn, &pn, &np)) {
				ext_parent = 1;
			} else {
				vlog(&v, "class %s: parent vtable %s not found", t->cls, sn);
				t->done = 1;
				k->nvt_errors++;
				continue;
			}
			char fin[600];
			uint64_t dummy;
			snprintf(fin, sizeof(fin), "__ZN%s14__OSFinalClassEv", t->sup);
			if (um_image_local_def(im, fin) || resolve_name(v.lc, fin, &dummy)) {
				vlog(&v, "class %s is a subclass of final class %s", t->cls, t->sup);
				k->nvt_errors++;
			}
			if (vt_patch(&v, c, pn, np, t->cls)) k->nvt_errors++;
			c->done = 1;
			if (ext_parent) free(pn);
			/* the metaclass vtable inherits from OSMetaClass */
			snprintf(vn, sizeof(vn), "__ZTVN%s9MetaClassE", t->cls);
			struct vt *mc = vt_local(&v, vn);
			if (mc && !vt_external(&v, "__ZTV11OSMetaClass", &pn, &np)) {
				if (vt_patch(&v, mc, pn, np, NULL)) k->nvt_errors++;
				mc->done = 1;
				free(pn);
			}
			t->done = 1;
			progress = 1;
		}
	}
	for (unsigned i = 0; i < nt; i++)
		if (!td[i].done) { vlog(&v, "class %s: parent %s never became patchable", td[i].cls, td[i].sup); k->nvt_errors++; }
	qsort(k->ov, k->nov, sizeof(*k->ov), ov_cmp);
	slotbind_finish(k);
	for (unsigned i = 0; i < v.nvts; i++) { free(v.vts[i].name); free(v.vts[i].child); free(v.vts[i].child_ext); free(v.vts[i].patched); }
	free(v.vts);
	free(td);
	free(v.rels);
}

/* ---------------- linking ---------------- */

static void closure_add(struct um_kext *k, struct um_kext *d)
{
	for (unsigned i = 0; i < k->nclosure; i++)
		if (k->closure[i] == d)
			return;
	k->closure = realloc(k->closure, (k->nclosure + 1) * sizeof(*k->closure));
	k->closure[k->nclosure++] = d;
}

/* a KC entry and, transitively, the KC entries it lists (kxld: symbols come from the whole closure) */
static void closure_add_kc(struct um_kext *k, struct um_kext *d, int depth)
{
	for (unsigned i = 0; i < k->nclosure; i++)
		if (k->closure[i] == d)
			return;
	closure_add(k, d);
	for (unsigned i = 0; depth < 32 && i < d->ndeps; i++) {
		struct um_kext *x = find_id(d->deps[i]);
		if (x && x->kc && !x->builtin)
			closure_add_kc(k, x, depth + 1);
	}
}

static int closure_cmp(const void *a, const void *b)
{
	const struct um_kext *x = *(struct um_kext *const *)a, *y = *(struct um_kext *const *)b;
	return x->order < y->order ? -1 : x->order > y->order;
}

static uint8_t *g_hint;
static uint64_t g_run;        /* next run address in the kext basement (cfg->run_base), 0 = run where loaded */
#define RUN_HI 0x10000000000ull /* UM_KIMAGE_BASE: top of the kext basement */

/*
 * A bundle linked for the kext basement (g_run), handed over like a KC entry (xnu/machine/um/um_kext.cpp, P-M8):
 * Load = the run address, Source = these host bytes, Size = the segments (up to the end of __LINKEDIT). The kernel
 * kext_alloc()s the run range and OSKext copies the bytes there, then edits the copy (slidePrelinkedExecutable
 * rewrites the header, jettisonLinkeditSegment frees __LINKEDIT), so the copy must be writable while OSKext sets it
 * up. Per-segment protections of the copy are the kernel's: stock OSKext does not protect prelinked kexts
 * (setVMAttributes(protect = !isPrelinked())); see PROPOSALS.md P-K3. The island (branch stubs, GOT slots,
 * unresolved-import stubs) lies past the last segment and goes over as its own r-x region.
 */
static int basement_handover(struct um_kext *k, struct um_image *im)
{
	uint64_t span = im->map_size - im->island_size;   /* segments; the island follows at run + span */
	if (g_run + im->map_size > RUN_HI) {
		snprintf(k->err, sizeof(k->err), "no room left in the kext basement at %#llx for %#llx bytes",
		         (unsigned long long)g_run, (unsigned long long)im->map_size);
		return -1;
	}
	if (im->island_used &&
	    um_kext_add_region(im->vmlo + im->slide + span, (uint64_t)(uintptr_t)im->island, im->island_size,
	                       VM_PROT_READ | VM_PROT_EXECUTE)) {
		snprintf(k->err, sizeof(k->err), "region table: out of memory");
		return -1;
	}
	k->run_mh = im->mh_vmaddr + im->slide;
	k->src = (uint64_t)(uintptr_t)im->base + (im->mh_vmaddr - im->vmlo);
	k->size = span - (im->mh_vmaddr - im->vmlo);
	um_memacct_add("run-copy", k->id, (void *)(uintptr_t)k->run_mh, k->size);
	g_run = (g_run + im->map_size + 0x1fffff) & ~0x1fffffull;
	return 0;
}

static int link_one(struct um_kext *k, int depth, char *err, size_t errlen)
{
	if (k->state == 2 || k->state == 3)
		return 0;
	if (k->state == -1)
		return -1;
	if (k->state == 1) { kerr(err, errlen, "%s: dependency cycle", k->id); return -1; }
	if (depth > 32) { kerr(err, errlen, "%s: dependency chain too deep", k->id); return -1; }
	if (k->builtin) { load_symset(k); return 0; }
	k->state = 1;
	struct lctx lc = { k, NULL, 0 };
	lc.sets = calloc(64, sizeof(*lc.sets));
	for (unsigned i = 0; i < k->ndeps; i++) {
		struct um_kext *d = find_id(k->deps[i]);
		if (!d && id_is_builtin(k->deps[i])) {
			d = calloc(1, sizeof(*d));
			d->id = strdup(k->deps[i]);
			d->builtin = 1;
			add_kext(d);
		}
		if (!d) {
			snprintf(k->err, sizeof(k->err), "missing dependency %s", k->deps[i]);
			fprintf(stderr, "xnu-um kext: %s: dependency %s not found in any --kext-dir or open kernel collection; its symbols "
			        "will be unresolved\n", k->id, k->deps[i]);
			continue;
		}
		if (link_one(d, depth + 1, err, errlen)) {
			snprintf(k->err, sizeof(k->err), "dependency %s failed", d->id);
			continue;
		}
		if (d->builtin) {
			if (lc.nsets < 64) lc.sets[lc.nsets++] = d;
			continue;
		}
		if (d->kc) { closure_add_kc(k, d, 0); continue; }
		closure_add(k, d);
		for (unsigned j = 0; j < d->nclosure; j++) closure_add(k, d->closure[j]);
	}
	/* builtin sets reached through dependencies */
	for (unsigned j = 0; j < k->nclosure; j++)
		for (unsigned i = 0; i < k->closure[j]->ndeps; i++) {
			struct um_kext *s = find_id(k->closure[j]->deps[i]);
			int have = 0;
			for (unsigned q = 0; s && s->builtin && q < lc.nsets; q++) have |= lc.sets[q] == s;
			if (s && s->builtin && !have && lc.nsets < 64) lc.sets[lc.nsets++] = s;
		}
	qsort(k->closure, k->nclosure, sizeof(*k->closure), closure_cmp);
	if (!k->exe_path) {
		k->state = 3;
		goto done;
	}
	char e2[512];
	struct um_image *im = um_image_open(k->exe_path, g_cfg->kernel->cputype, e2, sizeof(e2));
	if (!im) { snprintf(k->err, sizeof(k->err), "%s", e2); goto fail; }
	if (im->filetype != MH_KEXT_BUNDLE) {
		snprintf(k->err, sizeof(k->err), "%s: %s, not MH_KEXT_BUNDLE (prelinked/KC images are not relinked)", k->exe_path,
		         um_filetype_name(im->filetype));
		goto fail;
	}
	patch_vtables(k, im, &lc);
	struct um_load_opts o = g_cfg->base;
	o.hint = g_hint;
	o.alloc_ctx = NULL;
	o.booter_rwx = 0;
	o.slide_load_commands = 1;      /* kxld semantics: the linked header carries the final addresses */
	/* OSKext runs C++ constructors itself (OSRuntimeInitializeCPP); --run-init is for test kexts only */
	o.run_initializers = g_cfg->base.run_initializers;
	o.allow_undefined = 1;
	o.kext_resolve = cb_resolve;
	o.reloc_override = cb_override;
	o.missing = cb_missing;
	o.kext_ctx = &lc;
	o.run_base = g_run;             /* real kernel: linked for the basement, bytes stay here (P-M7/P-M8) */
	if (g_run) {                    /* only a source the kernel copies: anonymous host pages, not guest RAM */
		o.alloc = NULL;
		o.hint = NULL;
	}
	int lr = um_image_load(im, &o, e2, sizeof(e2));
	slotbind_free(k);   /* P-G9: only needed while the relocations resolve */
	if (lr) { snprintf(k->err, sizeof(k->err), "%s", e2); goto fail; }
	k->img = im;
	um_memacct_add("bundle-src", k->id, im->base, im->map_size);
	if (g_run)
		um_src_add(im->base, im->map_size);
	else
		g_hint = im->base + ((im->map_size + 0x1fffff) & ~0xfffffull);
	if (g_run && basement_handover(k, im))
		goto fail;
	uint64_t ki = um_image_local_def(im, "_kmod_info");
	if (ki) {
		k->kmod_info = ki + im->slide;
		/* kmod_info_t is #pragma pack(4) (osfmk/mach/kmod.h): start at +180, stop at +188, 196 bytes */
		const uint8_t *kp = um_image_ptr(im, ki, 196);
		if (kp) {
			memcpy(&k->start, kp + 180, 8);
			memcpy(&k->stop, kp + 188, 8);
		}
		/* arm64e (chained fixups): the fields hold signed pointers; the table carries raw addresses */
		k->start = um_pac_strip(k->start);
		k->stop = um_pac_strip(k->stop);
	}
	/* x86_64: kexts reach kernel text with rel32 (kxld_reloc.c); the window keeps them within +-2 GiB */
	if (im->cputype == CPU_TYPE_X86_64) {
		uint64_t klo = (uint64_t)(uintptr_t)g_cfg->kernel->base, khi = klo + g_cfg->kernel->map_size;
		uint64_t lo = im->vmlo + im->slide, hi = lo + im->map_size;
		uint64_t span = (hi > khi ? hi : khi) - (lo < klo ? lo : klo);
		if (span > (2ull << 30))
			fprintf(stderr, "xnu-um kext: warning: %s is %#llx bytes away from the kernel (more than 2 GiB)\n", k->id,
			        (unsigned long long)span);
	}
	k->state = 2;
done:
	k->order = ++g_nloaded;
	if (g_load_last) g_load_last->lnext = k; else g_load_first = k;
	g_load_last = k;
	if (g_cfg->verbose)
		fprintf(stderr, "xnu-um kext: %s %s at %p (run %#llx), %u deps, %u vtables (%u slots patched, %u errors), %u unresolved, "
		        "%u bound by parent slot\n",
		        k->id, k->state == 3 ? "(codeless)" : "linked", k->img ? (void *)k->img->base : NULL,
		        k->img ? (unsigned long long)(k->img->vmlo + k->img->slide) : 0ull, k->nclosure, k->nvtables,
		        k->nvt_patched, k->nvt_errors, k->nmissing, k->nslotbound);
	free(lc.sets);
	return 0;
fail:
	free(lc.sets);
	k->state = -1;
	k->order = ++g_nloaded;
	if (g_load_last) g_load_last->lnext = k; else g_load_first = k;
	g_load_last = k;
	kerr(err, errlen, "%s: %s", k->id, k->err);
	fprintf(stderr, "xnu-um kext: %s: link failed: %s\n", k->id, k->err);
	return -1;
}

int um_kext_link_all(const struct um_kext_cfg *cfg, char *err, size_t errlen)
{
	g_cfg = cfg;
	g_hint = cfg->hint;
	if (!g_run)
		g_run = cfg->run_base;
	/* request order = reverse registry order of requests: collect then walk oldest first */
	unsigned n = 0, fails = 0;
	for (struct um_kext *k = g_kexts; k; k = k->next) n += k->requested;
	struct um_kext **req = calloc(n ? n : 1, sizeof(*req));
	unsigned i = n;
	for (struct um_kext *k = g_kexts; k; k = k->next)
		if (k->requested) req[--i] = k;
	for (i = 0; i < n; i++) {
		char e[512];
		if (link_one(req[i], 0, e, sizeof(e))) {
			if (!fails++) kerr(err, errlen, "%s", e);
		}
	}
	free(req);
	return (int)fails;
}

/* ---------------- report ---------------- */

static const char *heuristic_owner(const char *n)
{
	static const struct { const char *pfx; const char *owner; } t[] = {
		{ "_mac_", "bsd/security (MAC framework)" }, { "_mpo_", "bsd/security (MAC framework)" },
		{ "_kauth_", "bsd/kern (kauth)" }, { "_cs_", "bsd/kern (code signing)" }, { "_csblob", "bsd/kern (code signing)" },
		{ "_csproc", "bsd/kern (code signing)" }, { "_vnode_", "bsd/vfs" }, { "_vfs_", "bsd/vfs" }, { "_VNOP_", "bsd/vfs" },
		{ "_buf_", "bsd/vfs (buf)" }, { "_proc_", "bsd/kern (proc)" }, { "_sysctl", "bsd/kern (sysctl)" },
		{ "_mbuf_", "bsd/net (mbuf)" }, { "_ifnet_", "bsd/net" }, { "_sock", "bsd/kern (socket)" },
		{ "_ipc_", "osfmk/ipc" }, { "_mach_", "osfmk (mach)" }, { "_thread_", "osfmk/kern (thread)" },
		{ "_task_", "osfmk/kern (task)" }, { "_vm_", "osfmk/vm" }, { "_kmem_", "osfmk/vm (kmem)" }, { "_pmap_", "osfmk (pmap)" },
		{ "_lck_", "osfmk/kern (locks)" }, { "_kalloc", "osfmk/kern (kalloc)" }, { "_zalloc", "osfmk/kern (zalloc)" },
		{ "_zone", "osfmk/kern (zalloc)" }, { "_ml_", "osfmk/machine (ml_*)" }, { "_cpu_", "osfmk/machine (cpu)" },
		{ "_IO", "iokit (C API)" }, { "_OS", "libkern" }, { "_cc", "corecrypto" }, { "_img4", "img4 / AppleImage4" },
		{ "_trust_cache", "trust cache" }, { "_amfi", "AMFI interface" }, { "_dtrace", "dtrace" }, { "_kdebug", "kdebug" },
		{ "_PE_", "pexpert" }, { "_os_log", "libkern (os_log)" }, { "___asan", "kasan" }, { "___ubsan", "ubsan" },
		{ "___stack_chk", "libkern (stack protector)" },
	};
	if (!strncmp(n, "__ZTV", 5) || !strncmp(n, "__ZN", 4) || !strncmp(n, "__ZNK", 5)) {
		static char cls[96];
		const char *p = n + (n[3] == 'N' ? (n[4] == 'K' ? 5 : 4) : 5);
		if (*p == 'N') p++;
		char *e;
		long l = strtol(p, &e, 10);
		if (l > 0 && l < 80 && (long)strlen(e) >= l) {
			snprintf(cls, sizeof(cls), "C++ class %.*s", (int)l, e);
			return cls;
		}
		return "C++ (other)";
	}
	for (unsigned i = 0; i < sizeof(t) / sizeof(t[0]); i++)
		if (!strncmp(n, t[i].pfx, strlen(t[i].pfx)))
			return t[i].owner;
	return "other";
}

struct grp { char owner[128]; unsigned n; };

void um_kext_report(FILE *f, int verbose)
{
	unsigned tot = 0, nk = 0, nf = 0;
	for (struct um_kext *k = g_load_first; k; k = k->lnext) {
		nk++;
		if (k->state == -1) nf++;
		tot += k->nmissing;
		fprintf(f, "kext %s %s: %s", k->id, k->version ? k->version : "-",
		        k->state == -1 ? "FAILED" : k->state == 3 ? "codeless" : "linked");
		if (k->img)
			fprintf(f, " at %p size %#llx, %llu relocs", (void *)k->img->base, (unsigned long long)k->img->map_size,
			        (unsigned long long)k->img->nfixups);
		if (k->img && k->run_mh)
			fprintf(f, ", runs at %#llx (kext basement)", (unsigned long long)k->run_mh);
		if (k->kc)
			fprintf(f, " from the %s KC, run %#llx size %#llx, %u fixups (%u rebound by name)", k->kc == 1 ? "boot" : "system",
			        (unsigned long long)k->run_mh, (unsigned long long)k->size, k->nfix, k->nrebound);
		char sbs[64] = "";
		if (k->nslotbound)   /* P-G9; only when nonzero, so other kexts' reports stay the same */
			snprintf(sbs, sizeof(sbs), ", bound by parent slot %u", k->nslotbound);
		fprintf(f, ", %u deps, kmod_info %#llx, vtables %u (patched slots %u, errors %u), unresolved %u%s%s%s\n",
		        k->nclosure, (unsigned long long)k->kmod_info, k->nvtables, k->nvt_patched, k->nvt_errors, k->nmissing,
		        sbs, k->err[0] ? "; " : "", k->err);
		if (!k->nmissing)
			continue;
		/* group by owner (symbol set id if known, else prefix heuristic) */
		struct grp g[64];
		unsigned ng = 0;
		for (struct um_kext_missing *m = k->missing; m; m = m->next) {
			const char *o = m->owner ? m->owner : heuristic_owner(m->name);
			unsigned i;
			for (i = 0; i < ng && strcmp(g[i].owner, o); i++) {}
			if (i == ng && ng < 64) { snprintf(g[ng].owner, sizeof(g[ng].owner), "%s", o); g[ng++].n = 0; }
			if (i < ng) g[i].n++;
		}
		for (unsigned i = 0; i < ng; i++) {
			fprintf(f, "  %-40s %u", g[i].owner, g[i].n);
			unsigned shown = 0;
			for (struct um_kext_missing *m = k->missing; m; m = m->next) {
				const char *o = m->owner ? m->owner : heuristic_owner(m->name);
				if (strcmp(o, g[i].owner)) continue;
				if (!verbose && shown == 6) { fprintf(f, " ..."); break; }
				fprintf(f, "%s%s", shown++ ? " " : ": ", m->name);
			}
			fputc('\n', f);
		}
	}
	fprintf(f, "kexts: %u (%u failed), unresolved imports: %u\n", nk, nf, tot);
}

/* ---------------- P-K1 info table ---------------- */

static size_t xml_escape(char *o, const char *s)
{
	size_t n = 0;
	for (; *s; s++) {
		const char *r = *s == '<' ? "&lt;" : *s == '>' ? "&gt;" : *s == '&' ? "&amp;" : NULL;
		if (r) { if (o) memcpy(o + n, r, strlen(r)); n += strlen(r); }
		else { if (o) o[n] = *s; n++; }
	}
	return n;
}

/* this kext's <dict> with _Prelink* keys inserted after the opening tag; returns length (o may be NULL) */
static size_t emit(char *o, size_t at, const char *s, size_t n)
{
	if (o) memcpy(o + at, s, n);
	return n;
}

/* KC entry: the KC's own __PRELINK_INFO dict minus Apple's _Prelink* addresses, plus the run/source ones */
static size_t prelink_dict_kc(const struct um_kext *k, char *o)
{
	size_t n = 0;
	char b[1536];
	n += emit(o, n, "<dict>", 6);
	for (const struct um_pl *c = k->plist ? k->plist->child : NULL; c; c = c->next) {
		if (!c->key || !strncmp(c->key, "_Prelink", 8))
			continue;
		size_t kl = xml_escape(NULL, c->key);
		char *kb = malloc(kl + 1);
		xml_escape(kb, c->key);
		n += emit(o, n, "<key>", 5);
		n += emit(o, n, kb, kl);
		n += emit(o, n, "</key>", 6);
		free(kb);
		n += emit(o, n, c->src_lo, (size_t)(c->src_hi - c->src_lo));
	}
	static const char *const pass[] = { "_PrelinkBundlePath", "_PrelinkExecutableRelativePath" };
	for (unsigned i = 0; i < 2; i++) {
		const char *v = k->plist ? um_pl_str(k->plist, pass[i]) : NULL;
		if (!v) continue;
		char vb[1024];
		vb[xml_escape(NULL, v) < sizeof(vb) ? xml_escape(vb, v) : 0] = 0;
		int l = snprintf(b, sizeof(b), "<key>%s</key><string>%s</string>", pass[i], vb);
		n += emit(o, n, b, (size_t)l);
	}
	if (k->run_mh) {
		int l = snprintf(b, sizeof(b),
		                 "<key>_PrelinkExecutableLoadAddr</key><integer size=\"64\">%#llx</integer>"
		                 "<key>_PrelinkExecutableSourceAddr</key><integer size=\"64\">%#llx</integer>"
		                 "<key>_PrelinkExecutableSize</key><integer size=\"64\">%#llx</integer>"
		                 "<key>_PrelinkKmodInfo</key><integer size=\"64\">%#llx</integer>",
		                 (unsigned long long)k->run_mh, (unsigned long long)k->src, (unsigned long long)k->size,
		                 (unsigned long long)k->kmod_info);
		n += emit(o, n, b, (size_t)l);
	} else {
		static const char cl[] = "<key>_PrelinkExecutableLoadAddr</key><integer size=\"64\">0x7fffffffffffffff</integer>";
		n += emit(o, n, cl, sizeof(cl) - 1);
	}
	n += emit(o, n, "</dict>", 7);
	return n;
}

static size_t prelink_dict(const struct um_kext *k, char *o)
{
	if (k->kc)
		return prelink_dict_kc(k, o);
	char keys[2048];
	size_t n = 0, kl = 0;
	char ep[1024] = "";
	if (k->exe_path && k->bundle_path && !strncmp(k->exe_path, k->bundle_path, strlen(k->bundle_path)))
		snprintf(ep, sizeof(ep), "%s", k->exe_path + strlen(k->bundle_path) + (k->exe_path[strlen(k->bundle_path)] == '/'));
	char pb[1024], eb[1024];
	pb[xml_escape(NULL, k->prelink_path) < sizeof(pb) ? xml_escape(pb, k->prelink_path) : 0] = 0;
	eb[xml_escape(NULL, ep) < sizeof(eb) ? xml_escape(eb, ep) : 0] = 0;
	kl = (size_t)snprintf(keys, sizeof(keys), "<key>_PrelinkBundlePath</key><string>%s</string>", pb);
	if (k->img) {
		uint64_t mh = k->img->mh_vmaddr + k->img->slide;
		uint64_t src = k->run_mh ? k->src : mh, size = k->run_mh ? k->size : k->img->vmhi - k->img->vmlo;
		kl += (size_t)snprintf(keys + kl, sizeof(keys) - kl,
		                       "<key>_PrelinkExecutableRelativePath</key><string>%s</string>"
		                       "<key>_PrelinkExecutableLoadAddr</key><integer size=\"64\">%#llx</integer>"
		                       "<key>_PrelinkExecutableSourceAddr</key><integer size=\"64\">%#llx</integer>"
		                       "<key>_PrelinkExecutableSize</key><integer size=\"64\">%#llx</integer>"
		                       "<key>_PrelinkKmodInfo</key><integer size=\"64\">%#llx</integer>",
		                       eb, (unsigned long long)mh, (unsigned long long)src, (unsigned long long)size,
		                       (unsigned long long)k->kmod_info);
	}
	if (!k->plist) {
		char idb[512], tmp[3072];
		idb[xml_escape(NULL, k->id) < sizeof(idb) ? xml_escape(idb, k->id) : 0] = 0;
		n = (size_t)snprintf(tmp, sizeof(tmp), "<dict><key>CFBundleIdentifier</key><string>%s</string>%.*s</dict>", idb,
		                     (int)kl, keys);
		if (n >= sizeof(tmp)) n = sizeof(tmp) - 1;
		if (o) memcpy(o, tmp, n);
		return n;
	}
	const char *lo = k->plist->src_lo, *hi = k->plist->src_hi;
	const char *gt = memchr(lo, '>', (size_t)(hi - lo));
	if (!gt || gt[-1] == '/') {   /* <dict/> */
		if (o) { memcpy(o, "<dict>", 6); memcpy(o + 6, keys, kl); memcpy(o + 6 + kl, "</dict>", 7); }
		return 13 + kl;
	}
	size_t head = (size_t)(gt + 1 - lo), rest = (size_t)(hi - gt - 1);
	if (o) { memcpy(o, lo, head); memcpy(o + head, keys, kl); memcpy(o + head + kl, gt + 1, rest); }
	return head + kl + rest;
}

static size_t regions_xml(char *o)
{
	size_t n = 0;
	char b[512];
	if (!g_nregions)
		return 0;
	n += emit(o, n, "<key>_UMPrelinkRegions</key><array>", 35);
	for (unsigned i = 0; i < g_nregions; i++) {
		int l = snprintf(b, sizeof(b),
		                 "<dict><key>_UMRegionLoadAddr</key><integer size=\"64\">%#llx</integer>"
		                 "<key>_UMRegionSourceAddr</key><integer size=\"64\">%#llx</integer>"
		                 "<key>_UMRegionSize</key><integer size=\"64\">%#llx</integer>"
		                 "<key>_UMRegionProt</key><integer size=\"32\">%u</integer></dict>",
		                 (unsigned long long)g_regions[i].load, (unsigned long long)g_regions[i].src,
		                 (unsigned long long)g_regions[i].size, g_regions[i].prot);
		n += emit(o, n, b, (size_t)l);
	}
	n += emit(o, n, "</array>", 8);
	return n;
}

uint64_t um_kext_build_info(um_alloc_fn alloc, void *ctx, void *hint)
{
	unsigned n = 0;
	size_t strs = 0, deps = 0, xml = 0;
	static const char xh[] = "<dict><key>_PrelinkInfoDictionary</key><array>", xt[] = "</array>", xe[] = "</dict>";
	for (struct um_kext *k = g_load_first; k; k = k->lnext) {
		n++;
		strs += strlen(k->id) + 1 + (k->version ? strlen(k->version) : 0) + 1;
		deps += k->ndeps;
		size_t pl = prelink_dict(k, NULL);
		strs += pl + 1;
		xml += pl;
	}
	xml += sizeof(xh) + sizeof(xt) + sizeof(xe) + regions_xml(NULL);
	size_t sz = sizeof(struct um_kext_info_hdr) + n * sizeof(struct um_kext_info) + deps * 4 + strs + xml + 64;
	uint64_t pa = 0;
	uint8_t *m = alloc ? alloc(ctx, sz, 4096, hint, &pa) : um_src_alloc(sz);
	if (!m)
		return 0;
	memset(m, 0, sz);
	um_memacct_add("kext-info", "um_kext_info", m, sz);
	struct um_kext_info_hdr *h = (void *)m;
	struct um_kext_info *e = (void *)(h + 1);
	uint32_t *dp = (uint32_t *)(e + n);
	char *sp = (char *)(dp + deps);
	h->magic = UM_KEXT_INFO_MAGIC;
	h->version = 1;
	h->count = n;
	h->entry_size = sizeof(*e);
	unsigned i = 0;
	for (struct um_kext *k = g_load_first; k; k = k->lnext, i++) {
		struct um_kext_info *x = &e[i];
		if (k->img && k->run_mh) {
			x->mh = k->src;            /* linked for the basement: host bytes; the kernel copies them to run_mh */
			x->size = k->size;
		} else if (k->img) {
			x->mh = k->img->mh_vmaddr + k->img->slide;
			x->size = k->img->map_size;
		} else if (k->kc) {
			x->mh = k->src;            /* KC entry: host placement; the kernel copies it to run_mh */
			x->size = k->size;
			x->reserved = 0;
		}
		x->kmod_info = k->kmod_info;
		x->start = k->start;
		x->stop = k->stop;
		x->bundle_id = (uint64_t)(uintptr_t)sp; sp += sprintf(sp, "%s", k->id) + 1;
		x->version = (uint64_t)(uintptr_t)sp; sp += sprintf(sp, "%s", k->version ? k->version : "") + 1;
		x->plist = (uint64_t)(uintptr_t)sp;
		x->plist_len = prelink_dict(k, sp);
		sp += x->plist_len + 1;
		x->deps = (uint64_t)(uintptr_t)dp;
		for (unsigned d = 0; d < k->ndeps; d++) {
			struct um_kext *dk = find_id(k->deps[d]);
			if (!dk || dk->builtin || !dk->order) continue;
			*dp++ = dk->order - 1;
			x->ndeps++;
		}
		x->nunresolved = k->nmissing;
		x->flags = (k->state == -1 ? 1u : 0u) | (k->kc || k->run_mh ? 2u : 0u); /* bit 1: mh = source, run in plist */
	}
	char *xp = sp;
	memcpy(xp, xh, sizeof(xh) - 1);
	size_t xo = sizeof(xh) - 1;
	for (struct um_kext *k = g_load_first; k; k = k->lnext)
		xo += prelink_dict(k, xp + xo);
	memcpy(xp + xo, xt, sizeof(xt) - 1);
	xo += sizeof(xt) - 1;
	xo += regions_xml(xp + xo);
	memcpy(xp + xo, xe, sizeof(xe) - 1);
	xo += sizeof(xe) - 1;
	xp[xo] = 0;
	h->prelink_xml = (uint64_t)(uintptr_t)xp;
	h->prelink_len = xo;
	return (uint64_t)(uintptr_t)m;
}
