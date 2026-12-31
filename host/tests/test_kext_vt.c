/*
 * Unit test for kext vtable patching (P-G9): a subclass in a bundle kext reaches a parent method that is not exported
 * (a KC-local symbol in IOAcceleratorFamily2). The inherited vtable slot and the override's super-call bind to the
 * address in the parent's vtable slot. Crafted x86_64 images, linked with the real loader; kext.c is included so the
 * test can drive its static vtable code directly.
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#define _GNU_SOURCE
#include "../loader/kext.c"
#include <stdio.h>

static int fails, checks;
#define CHECK(c) do { checks++; if (!(c)) { fails++; fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)
#define CHECKEQ(a, b) do { checks++; unsigned long long _a = (unsigned long long)(a), _b = (unsigned long long)(b); \
	if (_a != _b) { fails++; fprintf(stderr, "FAIL %s:%d: %s = %#llx, want %#llx\n", __FILE__, __LINE__, #a, _a, _b); } } while (0)

static void w64(uint8_t *p, uint64_t v) { memcpy(p, &v, 8); }
static uint64_t r64(const void *p) { uint64_t v; memcpy(&v, p, 8); return v; }
static uint32_t r32(const void *p) { uint32_t v; memcpy(&v, p, 4); return v; }

/* crafted MH_KEXT_BUNDLE: __TEXT 0-0x4000, __DATA 0x4000-0x8000, __LINKEDIT 0x8000 (relocs 0x8400, symtab 0x8800,
   strings 0x8c00) */
struct mk { uint8_t f[0x9000]; size_t lc; uint32_t ncmds; char str[0x400]; uint32_t strsize; };

static void mk_cmd(struct mk *m, const void *c, size_t n)
{
	memcpy(m->f + m->lc, c, n);
	m->lc += n;
	m->ncmds++;
}

static void mk_seg(struct mk *m, const char *name, uint64_t vm, uint32_t prot)
{
	struct segment_command_64 s = { LC_SEGMENT_64, sizeof(s), {0}, vm, 0x4000, vm, vm == 0x8000 ? 0x1000 : 0x4000, 7, prot,
	                                0, 0 };
	memcpy(s.segname, name, strlen(name));
	mk_cmd(m, &s, sizeof(s));
}

static void mk_begin(struct mk *m)
{
	memset(m, 0, sizeof(*m));
	struct mach_header_64 h = { MH_MAGIC_64, CPU_TYPE_X86_64, 3, MH_KEXT_BUNDLE, 0, 0, 0, 0 };
	memcpy(m->f, &h, sizeof(h));
	m->lc = sizeof(h);
	m->strsize = 1;   /* string 0 is "" */
	mk_seg(m, "__TEXT", 0, 5);
	mk_seg(m, "__DATA", 0x4000, 3);
	mk_seg(m, "__LINKEDIT", 0x8000, 1);
}

static uint32_t mk_str(struct mk *m, const char *s)
{
	uint32_t o = m->strsize;
	memcpy(m->str + o, s, strlen(s) + 1);
	m->strsize += (uint32_t)strlen(s) + 1;
	return o;
}

/* symbols, then relocations (extern ones first), then the header */
static void mk_end(struct mk *m, const struct nlist_64 *sy, uint32_t ns, const struct relocation_info *rel, uint32_t next,
                   uint32_t nloc)
{
	memcpy(m->f + 0x8800, sy, ns * sizeof(*sy));
	memcpy(m->f + 0x8c00, m->str, m->strsize);
	struct symtab_command st = { LC_SYMTAB, sizeof(st), 0x8800, ns, 0x8c00, m->strsize };
	mk_cmd(m, &st, sizeof(st));
	memcpy(m->f + 0x8400, rel, (next + nloc) * sizeof(*rel));
	struct dysymtab_command ds;
	memset(&ds, 0, sizeof(ds));
	ds.cmd = LC_DYSYMTAB; ds.cmdsize = sizeof(ds);
	ds.extreloff = 0x8400; ds.nextrel = next; ds.locreloff = 0x8400 + next * 8; ds.nlocrel = nloc;
	mk_cmd(m, &ds, sizeof(ds));
	struct mach_header_64 h;
	memcpy(&h, m->f, sizeof(h));
	h.ncmds = m->ncmds;
	h.sizeofcmds = (uint32_t)(m->lc - sizeof(h));
	memcpy(m->f, &h, sizeof(h));
}

static struct relocation_info rel(uint32_t at, uint32_t sym, int ext, int pcrel, int len, int type)
{
	struct relocation_info r;
	r.r_address = (int32_t)at;
	r.r_info = sym | ((uint32_t)pcrel << 24) | ((uint32_t)len << 25) | ((uint32_t)ext << 27) | ((uint32_t)type << 28);
	return r;
}

#define LOCAL_M  "__ZN6Parent9localMethEv"   /* parent virtual, local symbol (not N_EXT): IOAF2-style */
#define EXPORT_M "__ZN6Parent8exportedEv"    /* parent virtual, exported */

static struct mk g_pm, g_cm;

/* parent: __ZTV6Parent { 0, 0, localMeth, exported, 0 } and Parent::gMetaClass */
static struct um_image *parent_image(void)
{
	struct mk *m = &g_pm;
	mk_begin(m);
	struct nlist_64 sy[4] = {
		{ mk_str(m, "__ZTV6Parent"), N_SECT | N_EXT, 2, 0, 0x4000 },
		{ mk_str(m, "__ZN6Parent10gMetaClassE"), N_SECT | N_EXT, 2, 0, 0x4200 },
		{ mk_str(m, LOCAL_M), N_SECT, 1, 0, 0x1800 },
		{ mk_str(m, EXPORT_M), N_SECT | N_EXT, 1, 0, 0x1900 },
	};
	struct relocation_info r[2] = { rel(0x4010, 1, 0, 0, 3, X86_64_RELOC_UNSIGNED), rel(0x4018, 1, 0, 0, 3, X86_64_RELOC_UNSIGNED) };
	mk_end(m, sy, 4, r, 0, 2);
	w64(m->f + 0x4010, 0x1800);
	w64(m->f + 0x4018, 0x1900);
	m->f[0x1800] = 0xc3;
	m->f[0x1900] = 0xc3;
	char err[256];
	struct um_image *im = um_image_open_mem(m->f, sizeof(m->f), "parent-kext", CPU_TYPE_X86_64, err, sizeof(err));
	if (!im) { fprintf(stderr, "%s\n", err); return NULL; }
	struct um_load_opts o = { .pac = UM_PAC_RAW };
	if (um_image_load(im, &o, err, sizeof(err))) { fprintf(stderr, "%s\n", err); return NULL; }
	return im;
}

/* child: class Child : Parent, vtable { 0, 0, localMeth (inherited), exported (inherited), Child::own }, and code at
   0x1000 that calls Parent::localMeth() directly (an override's super-call) */
static struct um_image *child_image(void)
{
	struct mk *m = &g_cm;
	mk_begin(m);
	struct nlist_64 sy[6] = {
		{ mk_str(m, "__ZN5Child10superClassE"), N_SECT | N_EXT, 2, 0, 0x4100 },
		{ mk_str(m, "__ZN6Parent10gMetaClassE"), N_UNDF | N_EXT, 0, 0, 0 },
		{ mk_str(m, "__ZTV5Child"), N_SECT | N_EXT, 2, 0, 0x4000 },
		{ mk_str(m, LOCAL_M), N_UNDF | N_EXT, 0, 0, 0 },
		{ mk_str(m, EXPORT_M), N_UNDF | N_EXT, 0, 0, 0 },
		{ mk_str(m, "__ZN5Child3ownEv"), N_SECT | N_EXT, 1, 0, 0x1800 },
	};
	struct relocation_info r[5] = {
		rel(0x4010, 3, 1, 0, 3, X86_64_RELOC_UNSIGNED),
		rel(0x4018, 4, 1, 0, 3, X86_64_RELOC_UNSIGNED),
		rel(0x4100, 1, 1, 0, 3, X86_64_RELOC_UNSIGNED),
		rel(0x1001, 3, 1, 1, 2, X86_64_RELOC_BRANCH),
		rel(0x4020, 1, 0, 0, 3, X86_64_RELOC_UNSIGNED),
	};
	mk_end(m, sy, 6, r, 4, 1);
	w64(m->f + 0x4020, 0x1800);
	m->f[0x1000] = 0xe8;   /* call rel32 */
	m->f[0x1005] = 0xc3;
	m->f[0x1800] = 0xc3;
	char err[256];
	struct um_image *im = um_image_open_mem(m->f, sizeof(m->f), "child-kext", CPU_TYPE_X86_64, err, sizeof(err));
	if (!im) fprintf(stderr, "%s\n", err);
	return im;
}

static struct um_image g_kernel;   /* empty: no symbols */
static struct um_kext_cfg g_tcfg;

/* the whole link step of kext.c (patch_vtables, then relocation with its callbacks) for a child of one dependency */
static void test_slot_bind_link(void)
{
	struct um_image *pim = parent_image();
	CHECK(pim != NULL);
	struct um_image *cim = child_image();
	CHECK(cim != NULL);
	if (!pim || !cim)
		return;
	uint64_t pbase = (uint64_t)(uintptr_t)pim->base;
	/* the local name is not reachable by name: that was the unresolved import before P-G9 */
	CHECKEQ(um_image_sym(pim, LOCAL_M), 0);
	CHECKEQ(um_image_sym(pim, EXPORT_M), pbase + 0x1900);

	static struct um_kext dep, k;
	dep.id = "test.parent"; dep.img = pim; dep.state = 2;
	struct um_kext *cl[1] = { &dep };
	k.id = "test.child"; k.closure = cl; k.nclosure = 1;
	struct lctx lc = { &k, NULL, 0 };
	patch_vtables(&k, cim, &lc);
	CHECKEQ(k.nvtables, 1);
	CHECKEQ(k.nvt_errors, 0);
	CHECKEQ(k.nvt_patched, 0);
	CHECK(k.nsb >= 2);   /* both parent slots recorded */

	struct um_load_opts o = { .pac = UM_PAC_RAW };
	o.allow_undefined = 1;
	o.kext_resolve = cb_resolve;
	o.reloc_override = cb_override;
	o.missing = cb_missing;
	o.kext_ctx = &lc;
	char err[256];
	int r = um_image_load(cim, &o, err, sizeof(err));
	CHECK(r == 0);
	if (r) { fprintf(stderr, "%s\n", err); return; }
	uint64_t cbase = (uint64_t)(uintptr_t)cim->base;
	CHECKEQ(k.nmissing, 0);
	CHECKEQ(k.nslotbound, 1);                           /* only the local one; the exported one went by name */
	CHECKEQ(r64(cim->base + 0x4010), pbase + 0x1800);   /* inherited slot: the parent slot's address */
	CHECKEQ(r64(cim->base + 0x4018), pbase + 0x1900);
	CHECKEQ(r64(cim->base + 0x4020), cbase + 0x1800);
	CHECKEQ(r64(cim->base + 0x4100), pbase + 0x4200);
	/* super-call: direct, or through an island stub (jmp *0(%rip); .quad target) when out of rel32 range */
	uint8_t *t = cim->base + 0x1005 + (int32_t)r32(cim->base + 0x1001);
	if ((uint64_t)(uintptr_t)t == pbase + 0x1800)
		CHECK(1);
	else {
		CHECK(t >= cim->island && t < cim->island + cim->island_size);
		CHECK(t[0] == 0xff && t[1] == 0x25 && r32(t + 2) == 0);
		CHECKEQ(r64(t + 6), pbase + 0x1800);
	}
	/* a name no slot carries stays unresolved */
	uint64_t a = 0;
	CHECK(!resolve_name(&lc, "__ZN6Parent7missingEv", &a));
	slotbind_free(&k);
	CHECK(!resolve_name(&lc, LOCAL_M, &a));
}

/* the table itself: repeats fold, two addresses for one name are ambiguous, only C++ names are kept */
static void test_slot_table(void)
{
	static struct um_kext k;
	k.id = "test.table";
	struct lctx lc = { &k, NULL, 0 };
	char n1[] = "__ZN1A1fEv", n1b[] = "__ZN1A1fEv", n2[] = "__ZN1B1gEv", n2b[] = "__ZN1B1gEv", n3[] = "_plain_c";
	slotbind_add(&k, n1, 0x1000);
	slotbind_add(&k, n2, 0x2000);
	slotbind_add(&k, n1b, 0x1000);
	slotbind_add(&k, n2b, 0x2008);
	slotbind_add(&k, n3, 0x3000);
	slotbind_add(&k, NULL, 0x4000);
	slotbind_add(&k, n1, 0);
	CHECKEQ(k.nsb, 4);
	slotbind_finish(&k);
	CHECKEQ(k.nsb, 2);
	uint64_t a = 0;
	CHECK(resolve_name(&lc, "__ZN1A1fEv", &a) && a == 0x1000);
	CHECK(resolve_name(&lc, "__ZN1A1fEv", &a) && a == 0x1000);
	CHECK(!resolve_name(&lc, "__ZN1B1gEv", &a));
	CHECK(!resolve_name(&lc, "_plain_c", &a));
	CHECKEQ(k.nslotbound, 1);   /* counted once per name */
	slotbind_free(&k);
	CHECKEQ(k.nsb, 0);
}

int main(void)
{
	g_tcfg.kernel = &g_kernel;
	g_cfg = &g_tcfg;
	test_slot_table();
	test_slot_bind_link();
	printf("test-kext-vt: %d checks, %d failures\n", checks, fails);
	return fails != 0;
}
