/*
 * Unit tests for the xnu-um Mach-O loader with crafted inputs (runs on x86_64 and aarch64 hosts).
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#define _GNU_SOURCE
#include "fixups.h"
#include "loader.h"
#include "macho_defs.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

static int fails, checks;
#define CHECK(c) do { checks++; if (!(c)) { fails++; fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)
#define CHECKEQ(a, b) do { checks++; unsigned long long _a = (unsigned long long)(a), _b = (unsigned long long)(b); \
	if (_a != _b) { fails++; fprintf(stderr, "FAIL %s:%d: %s = %#llx, want %#llx\n", __FILE__, __LINE__, #a, _a, _b); } } while (0)

static void w16(uint8_t *p, uint16_t v) { memcpy(p, &v, 2); }
static void w32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }
static void w64(uint8_t *p, uint64_t v) { memcpy(p, &v, 8); }
static uint64_t r64(const void *p) { uint64_t v; memcpy(&v, p, 8); return v; }
static uint32_t r32(const void *p) { uint32_t v; memcpy(&v, p, 4); return v; }

static void test_leb(void)
{
	static const uint8_t u[] = { 0xe5, 0x8e, 0x26 }, s[] = { 0xc0, 0xbb, 0x78 }, bad[] = { 0x80, 0x80 };
	const uint8_t *p = u;
	uint64_t v;
	int64_t sv;
	CHECK(um_uleb(&p, u + 3, &v) == 0 && v == 624485 && p == u + 3);
	p = s;
	CHECK(um_sleb(&p, s + 3, &sv) == 0 && sv == -123456);
	p = bad;
	CHECK(um_uleb(&p, bad + 2, &v) == -1);
}

static uint64_t arm64e(int auth, int bind, uint64_t next, uint64_t lo)
{
	return ((uint64_t)auth << 63) | ((uint64_t)bind << 62) | (next << 51) | lo;
}

static void test_decode(void)
{
	struct um_cfix f;
	/* ARM64E auth rebase: target 0x1234, div 0xbeef, addrdiv, key DA, next 3 */
	uint64_t raw = arm64e(1, 0, 3, (2ull << 49) | (1ull << 48) | (0xbeefull << 32) | 0x1234);
	CHECK(um_cfix_decode(DYLD_CHAINED_PTR_ARM64E, raw, &f) == 0);
	CHECK(f.kind == UM_CFIX_REBASE && f.auth && f.key == 2 && f.addr_div && f.diversity == 0xbeef);
	CHECKEQ(f.target, 0x1234); CHECK(f.target_kind == UM_CT_OFFSET); CHECKEQ(f.next_bytes, 24);
	/* same bits in ARM64E_KERNEL: stride 4 */
	CHECK(um_cfix_decode(DYLD_CHAINED_PTR_ARM64E_KERNEL, raw, &f) == 0 && f.next_bytes == 12);
	/* ARM64E plain rebase: vmaddr target with high8 */
	raw = arm64e(0, 0, 1, (0x5aull << 43) | 0x100004000ull);
	CHECK(um_cfix_decode(DYLD_CHAINED_PTR_ARM64E, raw, &f) == 0);
	CHECK(f.target_kind == UM_CT_VMADDR && f.target == 0x100004000ull && f.high8 == 0x5a && f.next_bytes == 8);
	CHECK(um_cfix_decode(DYLD_CHAINED_PTR_ARM64E_USERLAND, raw, &f) == 0 && f.target_kind == UM_CT_OFFSET);
	/* ARM64E bind with negative addend -8, ordinal 0x1234 */
	raw = arm64e(0, 1, 0, ((uint64_t)((-8) & 0x7ffff) << 32) | 0x1234);
	CHECK(um_cfix_decode(DYLD_CHAINED_PTR_ARM64E, raw, &f) == 0);
	CHECK(f.kind == UM_CFIX_BIND && f.ordinal == 0x1234 && f.addend == -8 && !f.auth);
	/* USERLAND24 auth bind ordinal 0xabcdef, key IB, div 7 */
	raw = arm64e(1, 1, 2, (1ull << 49) | (7ull << 32) | 0xabcdef);
	CHECK(um_cfix_decode(DYLD_CHAINED_PTR_ARM64E_USERLAND24, raw, &f) == 0);
	CHECK(f.kind == UM_CFIX_BIND && f.ordinal == 0xabcdef && f.auth && f.key == 1 && f.diversity == 7 && !f.addr_div && f.next_bytes == 16);
	/* plain ARM64E auth bind keeps 16-bit ordinal */
	CHECK(um_cfix_decode(DYLD_CHAINED_PTR_ARM64E, raw, &f) == 0 && f.ordinal == 0xcdef);
	/* 64 / 64_OFFSET */
	raw = (5ull << 51) | (0x7full << 36) | 0x123456789ull;
	CHECK(um_cfix_decode(DYLD_CHAINED_PTR_64, raw, &f) == 0);
	CHECK(f.kind == UM_CFIX_REBASE && f.target == 0x123456789ull && f.high8 == 0x7f && f.next_bytes == 20 && f.target_kind == UM_CT_VMADDR);
	CHECK(um_cfix_decode(DYLD_CHAINED_PTR_64_OFFSET, raw, &f) == 0 && f.target_kind == UM_CT_OFFSET);
	raw = (1ull << 63) | (0x22ull << 24) | 0x000102;
	CHECK(um_cfix_decode(DYLD_CHAINED_PTR_64_OFFSET, raw, &f) == 0);
	CHECK(f.kind == UM_CFIX_BIND && f.ordinal == 0x102 && f.addend == 0x22 && f.next_bytes == 0);
	/* kernel cache: level 1, auth IA addrdiv div 0x55 next 7 */
	raw = (1ull << 63) | (7ull << 51) | (1ull << 48) | (0x55ull << 32) | (1ull << 30) | 0x2345678;
	CHECK(um_cfix_decode(DYLD_CHAINED_PTR_64_KERNEL_CACHE, raw, &f) == 0);
	CHECK(f.target_kind == UM_CT_CACHE_LEVEL && f.cache_level == 1 && f.target == 0x2345678 && f.auth && f.key == 0 &&
	      f.addr_div && f.diversity == 0x55 && f.next_bytes == 28);
	CHECK(um_cfix_decode(DYLD_CHAINED_PTR_X86_64_KERNEL_CACHE, raw, &f) == 0 && f.next_bytes == 7);
	/* segmented */
	raw = (3ull << 51) | (5ull << 28) | 0x0abcdef;
	CHECK(um_cfix_decode(DYLD_CHAINED_PTR_ARM64E_SEGMENTED, raw, &f) == 0);
	CHECK(f.target_kind == UM_CT_SEGMENT && f.seg_index == 5 && f.target == 0x0abcdef && f.next_bytes == 12);
	/* shared cache auth data */
	raw = (1ull << 63) | (2ull << 52) | (1ull << 51) | (1ull << 50) | (0x99ull << 34) | 0x3ffffffffull;
	CHECK(um_cfix_decode(DYLD_CHAINED_PTR_ARM64E_SHARED_CACHE, raw, &f) == 0);
	CHECK(f.auth && f.key == 2 && f.addr_div && f.diversity == 0x99 && f.target == 0x3ffffffffull && f.next_bytes == 16);
	CHECK(um_cfix_decode(DYLD_CHAINED_PTR_32, 0, &f) == -1);
	CHECKEQ(um_ptrauth_blend(0x00007fff12345678ull, 0xbeef), 0xbeef7fff12345678ull);
}

/* walk test: image buffer, chains in page 0 (single start) and page 1 (multi start) */
static uint8_t g_img[0x8000];
static uint64_t g_lim = sizeof(g_img);
static uint8_t *memf(void *c, uint64_t off, uint64_t len) { (void)c; return off + len <= g_lim ? g_img + off : NULL; }
static uint64_t g_seen[16]; static unsigned g_nseen;
static int seecb(void *c, uint64_t off, uint8_t *loc, const struct um_cfix *f)
{
	(void)c; (void)loc; (void)f;
	if (g_nseen < 16) g_seen[g_nseen++] = off;
	return 0;
}

static void test_walk(void)
{
	memset(g_img, 0, sizeof(g_img));
	uint8_t st[128];
	memset(st, 0, sizeof(st));
	w32(st, 2);            /* seg_count */
	w32(st + 4, 0);        /* seg 0: none */
	w32(st + 8, 12);       /* seg 1 at 12 */
	uint8_t *s = st + 12;
	w32(s, 32); w16(s + 4, 0x4000); w16(s + 6, DYLD_CHAINED_PTR_64_OFFSET); w64(s + 8, 0x0);
	w32(s + 16, 0); w16(s + 20, 2);
	w16(s + 22, 0x10);                       /* page 0: chain at 0x10 */
	w16(s + 24, 0x8000 | 2);                 /* page 1: multi, list at page_start[2] */
	w16(s + 26, 0x20); w16(s + 28, 0x8000 | 0x100);
	/* page 0 chain: 0x10 -> 0x18 -> 0x30 (64_OFFSET rebase, next in 4-byte units) */
	w64(g_img + 0x10, (2ull << 51) | 0x1);
	w64(g_img + 0x18, (6ull << 51) | 0x2);
	w64(g_img + 0x30, 0x3);
	w64(g_img + 0x4020, 0x4);
	w64(g_img + 0x4100, (2ull << 51) | 0x5);
	w64(g_img + 0x4108, 0x6);
	uint64_t n = 0;
	g_nseen = 0;
	CHECK(um_cfix_walk(st, sizeof(st), memf, seecb, NULL, &n) == 0);
	CHECKEQ(n, 6);
	static const uint64_t want[] = { 0x10, 0x18, 0x30, 0x4020, 0x4100, 0x4108 };
	for (unsigned i = 0; i < 6 && i < g_nseen; i++)
		CHECKEQ(g_seen[i], want[i]);
	/* out-of-image chain is an error */
	w64(g_img + 0x30, (0x3ffull << 51) | 0x3);
	g_lim = 0x1000;
	CHECK(um_cfix_walk(st, sizeof(st), memf, seecb, NULL, NULL) == -3);
	g_lim = sizeof(g_img);
	/* truncated starts */
	CHECK(um_cfix_walk(st, 20, memf, seecb, NULL, NULL) == -1);
}

static void test_imports(void)
{
	uint8_t b[128];
	memset(b, 0, sizeof(b));
	struct dyld_chained_fixups_header h = { 0, 28, 32, 64, 2, DYLD_CHAINED_IMPORT_ADDEND, 0 };
	memcpy(b, &h, sizeof(h));
	w32(b + 32, 0xfe | (1u << 8) | (0u << 9)); w32(b + 36, (uint32_t)-16);
	w32(b + 40, 0x02 | (3u << 9)); w32(b + 44, 0);
	memcpy(b + 64, "_a\0_bcd\0", 8);
	struct um_cimport ci;
	CHECK(um_cfix_import(b, sizeof(b), 0, &ci) == 0 && ci.lib_ordinal == -2 && ci.weak && ci.addend == -16 && !strcmp(ci.name, "_a"));
	CHECK(um_cfix_import(b, sizeof(b), 1, &ci) == 0 && ci.lib_ordinal == 2 && !ci.weak && !strcmp(ci.name, "_bcd"));
	CHECK(um_cfix_import(b, sizeof(b), 2, &ci) == -1);
	h.imports_format = DYLD_CHAINED_IMPORT_ADDEND64;
	h.imports_count = 1;
	memcpy(b, &h, sizeof(h));
	w64(b + 32, 0xfffdull | (1ull << 16) | (3ull << 32)); w64(b + 40, 0x100000000ull);
	CHECK(um_cfix_import(b, sizeof(b), 0, &ci) == 0 && ci.lib_ordinal == -3 && ci.weak && ci.addend == 0x100000000ll && !strcmp(ci.name, "_bcd"));
}

static uint64_t g_rb[16]; static unsigned g_nrb;
static int rbcb(void *c, uint32_t seg, uint64_t off, uint8_t type) { (void)c; (void)type; if (g_nrb < 16) g_rb[g_nrb++] = ((uint64_t)seg << 32) | off; return 0; }
static struct um_bind_rec g_bd[8]; static unsigned g_nbd;
static int bdcb(void *c, const struct um_bind_rec *r) { (void)c; if (g_nbd < 8) g_bd[g_nbd++] = *r; return 0; }

static void test_opcodes(void)
{
	struct um_seginfo segs[3] = { { 0, 0x4000 }, { 0x4000, 0x4000 }, { 0x8000, 0x4000 } };
	/* type ptr; seg1+0x10; rebase x2; add 8; rebase+add uleb 0x10; rebase 2 times skipping 8; done */
	static const uint8_t rb[] = { 0x11, 0x21, 0x10, 0x52, 0x30, 0x08, 0x70, 0x10, 0x80, 0x02, 0x08, 0x00 };
	g_nrb = 0;
	CHECK(um_rebase_run(rb, sizeof(rb), segs, 3, 8, rbcb, NULL) == 0);
	static const uint64_t want[] = { 0x100000010ull, 0x100000018ull, 0x100000028ull, 0x100000040ull, 0x100000050ull };
	CHECKEQ(g_nrb, 5);
	for (unsigned i = 0; i < 5; i++) CHECKEQ(g_rb[i], want[i]);
	/* out of segment */
	static const uint8_t rbad[] = { 0x11, 0x21, 0xfc, 0x7f, 0x51, 0x00 };
	CHECK(um_rebase_run(rbad, sizeof(rbad), segs, 3, 8, rbcb, NULL) == -1);
	/* bind: ordinal 2, flags weak "_x", addend -4, seg2+0x20, do bind, special flat, "_y", do_bind_add_imm_scaled 1 */
	static const uint8_t bd[] = { 0x12, 0x41, '_', 'x', 0, 0x51, 0x60, 0x7c, 0x72, 0x20, 0x90,
	                              0x3e, 0x40, '_', 'y', 0, 0xb1, 0x90, 0x00 };
	g_nbd = 0;
	CHECK(um_bind_run(bd, sizeof(bd), segs, 3, 8, 0, bdcb, NULL) == 0);
	CHECKEQ(g_nbd, 3);
	CHECK(g_bd[0].lib_ordinal == 2 && g_bd[0].flags == 1 && g_bd[0].addend == -4 && g_bd[0].seg == 2 && g_bd[0].seg_off == 0x20 && !strcmp(g_bd[0].name, "_x"));
	CHECK(g_bd[1].lib_ordinal == -2 && g_bd[1].seg_off == 0x28 && !strcmp(g_bd[1].name, "_y"));
	CHECK(g_bd[2].seg_off == 0x38);
	/* threaded: table size 2, two binds into table, apply at seg1+0 */
	static const uint8_t th[] = { 0xd0, 0x02, 0x11, 0x40, '_', 'p', 0, 0x90, 0x40, '_', 'q', 0, 0x90, 0x71, 0x00, 0xd1, 0x00 };
	g_nbd = 0;
	CHECK(um_bind_run(th, sizeof(th), segs, 3, 8, 0, bdcb, NULL) == 0);
	CHECKEQ(g_nbd, 3);
	CHECK(g_bd[0].threaded_table_add && g_bd[1].threaded_table_add && g_bd[2].threaded_apply && g_bd[2].seg == 1);
}

static void test_trie(void)
{
	/* root -> "_foo" (A: addr 0x10), "_ba" (B) -> "r" (C: reexport ord 1 "_real"), "z" (D: abs 0x1234) */
	uint8_t t[128];
	size_t o = 0;
	t[o++] = 0; t[o++] = 2;
	memcpy(t + o, "_foo", 5); o += 5; size_t pa = o++;
	memcpy(t + o, "_ba", 4); o += 4; size_t pb = o++;
	t[pa] = (uint8_t)o; t[o++] = 2; t[o++] = 0; t[o++] = 0x10; t[o++] = 0;              /* A */
	t[pb] = (uint8_t)o; t[o++] = 0; t[o++] = 2;                                           /* B */
	t[o++] = 'r'; t[o++] = 0; size_t pc = o++;
	t[o++] = 'z'; t[o++] = 0; size_t pd = o++;
	t[pc] = (uint8_t)o; t[o++] = 8; t[o++] = 0x08; t[o++] = 1; memcpy(t + o, "_real", 6); o += 6; t[o++] = 0;
	t[pd] = (uint8_t)o; t[o++] = 3; t[o++] = 0x02; t[o++] = 0xb4; t[o++] = 0x24; t[o++] = 0;
	struct um_export e;
	CHECK(um_trie_lookup(t, o, "_foo", &e) == 0 && e.address == 0x10 && e.flags == 0);
	CHECK(um_trie_lookup(t, o, "_bar", &e) == 0 && (e.flags & 8) && e.other == 1 && !strcmp(e.import_name, "_real"));
	CHECK(um_trie_lookup(t, o, "_baz", &e) == 0 && e.flags == 2 && e.address == 0x1234);
	CHECK(um_trie_lookup(t, o, "_ba", &e) == -1);
	CHECK(um_trie_lookup(t, o, "_fo", &e) == -1);
	CHECK(um_trie_lookup(t, o, "_food", &e) == -1);
}

static void test_math(void)
{
	int32_t d;
	CHECK(um_x86_pcrel32(0, 0x1000, 0x2000, &d) == 0 && d == 0x2000 - 0x1004);
	CHECK(um_x86_pcrel32(-1, 0x1000, 0x1004, &d) == 0 && d == -1);
	CHECK(um_x86_pcrel32(0, 0x1000, 0x100001000ull, &d) == -1);
	uint32_t i;
	CHECK(um_arm64_branch26(0x94000000u, 0x1000, 0x2000, &i) == 0 && i == (0x94000000u | 0x400));
	CHECK(um_arm64_branch26(0x14000000u, 0x2000, 0x1000, &i) == 0 && i == (0x14000000u | 0x3fffc00));
	CHECK(um_arm64_branch26(0x94000000u, 0, 1ull << 28, &i) == -1);
}

/* ---------------- crafted whole images ---------------- */

struct mk { uint8_t f[0x9000]; size_t lc; uint32_t ncmds; };

static void mk_begin(struct mk *m, uint32_t cpu, uint32_t sub, uint32_t ft)
{
	memset(m, 0, sizeof(*m));
	struct mach_header_64 h = { MH_MAGIC_64, cpu, sub, ft, 0, 0, 0, 0 };
	memcpy(m->f, &h, sizeof(h));
	m->lc = sizeof(h);
}

static void mk_cmd(struct mk *m, const void *c, size_t n)
{
	memcpy(m->f + m->lc, c, n);
	m->lc += n;
	m->ncmds++;
}

static void mk_seg(struct mk *m, const char *name, uint64_t vm, uint64_t fo, uint64_t fs, uint32_t prot)
{
	struct segment_command_64 s = { LC_SEGMENT_64, sizeof(s), {0}, vm, 0x4000, fo, fs, 7, prot, 0, 0 };
	memcpy(s.segname, name, strlen(name));
	mk_cmd(m, &s, sizeof(s));
}

static void mk_end(struct mk *m)
{
	struct mach_header_64 h;
	memcpy(&h, m->f, sizeof(h));
	h.ncmds = m->ncmds;
	h.sizeofcmds = (uint32_t)(m->lc - sizeof(h));
	memcpy(m->f, &h, sizeof(h));
}

/* symtab at file 0x8800: nlists; strings at 0x8c00 */
static void mk_symtab(struct mk *m, const struct nlist_64 *syms, uint32_t n, const char *strs, uint32_t strsize)
{
	memcpy(m->f + 0x8800, syms, n * sizeof(*syms));
	memcpy(m->f + 0x8c00, strs, strsize);
	struct symtab_command st = { LC_SYMTAB, sizeof(st), 0x8800, n, 0x8c00, strsize };
	mk_cmd(m, &st, sizeof(st));
}

static uint64_t g_hostsym_target;
static const struct um_hostsym g_hs[] = { { "_um_test_sym", 0x123400 }, { "_um_test_far", 0x7e0000000000ull } };

static void test_image_chained(int arm)
{
	static struct mk m;
	mk_begin(&m, arm ? CPU_TYPE_ARM64 : CPU_TYPE_X86_64, arm ? CPU_SUBTYPE_ARM64E : 3, MH_DYLIB);
	mk_seg(&m, "__TEXT", 0, 0, 0x4000, 5);
	mk_seg(&m, "__DATA", 0x4000, 0x4000, 0x4000, 3);
	mk_seg(&m, "__LINKEDIT", 0x8000, 0x8000, 0x1000, 1);
	/* chained fixups blob at file 0x8000 */
	uint8_t *b = m.f + 0x8000;
	uint16_t fmt = arm ? DYLD_CHAINED_PTR_ARM64E_USERLAND24 : DYLD_CHAINED_PTR_64_OFFSET;
	struct dyld_chained_fixups_header h = { 0, 32, 80, 84, 1, DYLD_CHAINED_IMPORT, 0 };
	memcpy(b, &h, sizeof(h));
	w32(b + 32, 3); w32(b + 36, 0); w32(b + 40, 16); w32(b + 44, 0);
	uint8_t *s = b + 48;
	w32(s, 24); w16(s + 4, 0x4000); w16(s + 6, fmt); w64(s + 8, 0x4000); w32(s + 16, 0); w16(s + 20, 1); w16(s + 22, 0);
	w32(b + 80, 0xfe | (0u << 9));
	memcpy(b + 84, "_um_test_sym", 13);
	struct linkedit_data_command lc = { LC_DYLD_CHAINED_FIXUPS, 16, 0x8000, 0x100 };
	mk_cmd(&m, &lc, sizeof(lc));
	struct nlist_64 sy = { 1, N_SECT | N_EXT, 1, 0, 0x200 };
	mk_symtab(&m, &sy, 1, "\0_exported\0", 11);
	mk_end(&m);
	uint8_t *d = m.f + 0x4000;
	if (!arm) {
		w64(d + 0, (2ull << 51) | 0x100);                           /* rebase -> base+0x100 */
		w64(d + 8, (1ull << 63) | (5ull << 24) | 0);                 /* bind import 0 + 5 */
	} else {
		/* auth rebase DA addrdiv div 0x1234 -> base+0x300, next 1 (8 bytes) */
		w64(d + 0, arm64e(1, 0, 1, (2ull << 49) | (1ull << 48) | (0x1234ull << 32) | 0x300));
		/* bind24 import 0, addend -8 */
		w64(d + 8, arm64e(0, 1, 1, ((uint64_t)((-8) & 0x7ffff) << 32) | 0));
		/* plain rebase with high8 0x80 -> (base+0x40) | 0x80<<56 */
		w64(d + 16, arm64e(0, 0, 0, (0x80ull << 43) | 0x40));
	}
	char err[256];
	struct um_image *im = um_image_open_mem(m.f, sizeof(m.f), arm ? "crafted-arm64e" : "crafted-x86_64", UM_ARCH_ANY, err, sizeof(err));
	CHECK(im != NULL);
	if (!im) { fprintf(stderr, "%s\n", err); return; }
	struct um_load_opts o = { .pac = UM_PAC_RAW };
	int r = um_image_load(im, &o, err, sizeof(err));
	CHECK(r == 0);
	if (r) { fprintf(stderr, "%s\n", err); return; }
	uint64_t base = (uint64_t)(uintptr_t)im->base;
	uint8_t *dd = im->base + 0x4000;
	if (!arm) {
		CHECKEQ(r64(dd), base + 0x100);
		CHECKEQ(r64(dd + 8), 0x123405);
	} else {
		CHECKEQ(r64(dd), base + 0x300);
		CHECKEQ(r64(dd + 8), 0x123400 - 8);
		CHECKEQ(r64(dd + 16), (base + 0x40) | (0x80ull << 56));
	}
	CHECKEQ(um_image_sym(im, "_exported"), base + 0x200);
	CHECKEQ(im->nfixups, arm ? 3 : 2);
}

static void test_image_kext_relocs(void)
{
	static struct mk m;
	mk_begin(&m, CPU_TYPE_X86_64, 3, MH_KEXT_BUNDLE);
	mk_seg(&m, "__TEXT", 0, 0, 0x4000, 5);
	mk_seg(&m, "__DATA", 0x4000, 0x4000, 0x4000, 3);
	mk_seg(&m, "__LINKEDIT", 0x8000, 0x8000, 0x1000, 1);
	/* symtab: 0 = _um_test_far (undef ext), 1 = _um_test_sym (undef ext), 2 = _local_fn (defined) */
	struct nlist_64 sy[3] = { { 1, N_UNDF | N_EXT, 0, 0, 0 }, { 14, N_UNDF | N_EXT, 0, 0, 0 }, { 27, N_SECT | N_EXT, 1, 0, 0x1800 } };
	mk_symtab(&m, sy, 3, "\0_um_test_far\0_um_test_sym\0_local_fn\0", 37);
	/* relocations at file 0x8400 */
	struct relocation_info rel[4];
	/* ext: BRANCH at 0x1001 -> _um_test_far (out of range: needs island stub) */
	rel[0].r_address = 0x1001; rel[0].r_info = 0 | (1u << 24) | (2u << 25) | (1u << 27) | ((uint32_t)X86_64_RELOC_BRANCH << 28);
	/* ext: UNSIGNED 64 at 0x4010 -> _um_test_sym (+ stored addend 3) */
	rel[1].r_address = 0x4010; rel[1].r_info = 1 | (0u << 24) | (3u << 25) | (1u << 27) | ((uint32_t)X86_64_RELOC_UNSIGNED << 28);
	/* ext: GOT_LOAD at 0x1010 -> _um_test_far (via GOT slot in island) */
	rel[2].r_address = 0x1010; rel[2].r_info = 0 | (1u << 24) | (2u << 25) | (1u << 27) | ((uint32_t)X86_64_RELOC_GOT_LOAD << 28);
	/* local: UNSIGNED 64 at 0x4000 (kext: relative to first segment) */
	rel[3].r_address = 0x4000; rel[3].r_info = 2 | (0u << 24) | (3u << 25) | (0u << 27) | ((uint32_t)X86_64_RELOC_UNSIGNED << 28);
	memcpy(m.f + 0x8400, rel, sizeof(rel));
	struct dysymtab_command ds;
	memset(&ds, 0, sizeof(ds));
	ds.cmd = LC_DYSYMTAB; ds.cmdsize = sizeof(ds);
	ds.extreloff = 0x8400; ds.nextrel = 3; ds.locreloff = 0x8400 + 3 * 8; ds.nlocrel = 1;
	mk_cmd(&m, &ds, sizeof(ds));
	mk_end(&m);
	m.f[0x1000] = 0xe8;                       /* call rel32 (stored 0) */
	m.f[0x100e] = 0x48; m.f[0x100f] = 0x8b;   /* mov rel32(%rip), %rax ... */
	w64(m.f + 0x4000, 0x1800);
	w64(m.f + 0x4010, 3);
	char err[256];
	struct um_image *im = um_image_open_mem(m.f, sizeof(m.f), "crafted-kext", CPU_TYPE_X86_64, err, sizeof(err));
	CHECK(im != NULL);
	if (!im) { fprintf(stderr, "%s\n", err); return; }
	struct um_load_opts o = { .pac = UM_PAC_RAW };
	int r = um_image_load(im, &o, err, sizeof(err));
	CHECK(r == 0);
	if (r) { fprintf(stderr, "%s\n", err); return; }
	uint64_t base = (uint64_t)(uintptr_t)im->base;
	CHECKEQ(r64(im->base + 0x4000), base + 0x1800);
	CHECKEQ(r64(im->base + 0x4010), 0x123403);
	/* call target: next-insn + disp == stub; stub = jmp *0(%rip); .quad far */
	int32_t disp = (int32_t)r32(im->base + 0x1001);
	uint8_t *stub = im->base + 0x1005 + disp;
	CHECK(stub >= im->island && stub < im->island + im->island_size);
	CHECK(stub[0] == 0xff && stub[1] == 0x25 && r32(stub + 2) == 0);
	CHECKEQ(r64(stub + 6), 0x7e0000000000ull);
	int32_t gd = (int32_t)r32(im->base + 0x1010);
	uint8_t *slot = im->base + 0x1014 + gd;
	CHECK(slot >= im->island && slot < im->island + im->island_size);
	CHECKEQ(r64(slot), 0x7e0000000000ull);
	CHECKEQ(um_sym_lookup("_local_fn"), base + 0x1800);
	(void)g_hostsym_target;
}

/* snapshot cache (imgcache.c): one read-only copy per source version, found again by the next caller */
static void test_snapshot(void)
{
	const char *t = getenv("TMPDIR");
	char dir[512], src[600], cache[600], s1[1024], s2[1024], s3[1024];
	snprintf(dir, sizeof(dir), "%s/umld-snap.XXXXXX", t && *t ? t : "/tmp");
	if (!mkdtemp(dir)) { CHECK(0); return; }
	snprintf(src, sizeof(src), "%s/img", dir);
	snprintf(cache, sizeof(cache), "%s/cache", dir);
	FILE *f = fopen(src, "w");
	fputs("version one", f);
	fclose(f);
	CHECK(um_image_snapshot(src, s1, sizeof(s1)) == -1);   /* no cache dir: off */
	CHECK(um_image_set_cache_dir(cache) == 0);
	CHECK(um_image_snapshot(src, s1, sizeof(s1)) == 0);
	struct stat st;
	CHECK(stat(s1, &st) == 0 && st.st_size == 11 && (st.st_mode & 0777) == 0444);
	char b[32] = { 0 };
	f = fopen(s1, "r");
	CHECK(f && fread(b, 1, sizeof(b) - 1, f) == 11 && !strcmp(b, "version one"));
	if (f) fclose(f);
	CHECK(um_image_snapshot(src, s2, sizeof(s2)) == 0 && !strcmp(s1, s2));   /* reused */
	usleep(20000);
	f = fopen(src, "w");                                    /* rewritten in place: a new version, a new snapshot */
	fputs("version two!", f);
	fclose(f);
	CHECK(um_image_snapshot(src, s3, sizeof(s3)) == 0 && strcmp(s1, s3));
	f = fopen(s1, "r");
	memset(b, 0, sizeof(b));
	CHECK(f && fread(b, 1, sizeof(b) - 1, f) == 11 && !strcmp(b, "version one"));   /* old one untouched */
	if (f) fclose(f);
	/* eviction: s1 and s3 are held (shared flock) by this process and must survive any cap/age; unlocked entries go */
	char e1[1024], e2[1024], e3[1024];
	snprintf(e1, sizeof(e1), "%s/stale-old", cache);
	snprintf(e2, sizeof(e2), "%s/fresh-a", cache);
	snprintf(e3, sizeof(e3), "%s/fresh-b", cache);
	const char *es[3] = { e1, e2, e3 };
	for (int i = 0; i < 3; i++) {
		f = fopen(es[i], "w");
		fputs("0123456789", f);
		fclose(f);
	}
	struct timespec ts[2] = { { time(NULL) - 4 * 86400, 0 }, { time(NULL) - 4 * 86400, 0 } };
	CHECK(utimensat(AT_FDCWD, e1, ts, 0) == 0);
	ts[0].tv_sec = ts[1].tv_sec = time(NULL) - 60;          /* fresh-a older than fresh-b */
	CHECK(utimensat(AT_FDCWD, e2, ts, 0) == 0);
	/* big cap: only the >3 day entry goes */
	CHECK(um_image_cache_evict(cache, 1ull << 30, 3 * 86400) == 1);
	CHECK(stat(e1, &st) != 0 && stat(e2, &st) == 0 && stat(e3, &st) == 0);
	/* cap 11+12+10 bytes: over by 10 -> the oldest unlocked one (fresh-a) goes, fresh-b stays */
	CHECK(um_image_cache_evict(cache, 33, 3 * 86400) == 1);
	CHECK(stat(e2, &st) != 0 && stat(e3, &st) == 0);
	/* cap 0: everything unlocked goes, the held snapshots stay */
	CHECK(um_image_cache_evict(cache, 0, 3 * 86400) == 1);
	CHECK(stat(e3, &st) != 0 && stat(s1, &st) == 0 && stat(s3, &st) == 0);
	um_image_set_cache_dir(NULL);
	unlink(s1);
	unlink(s3);
	unlink(src);
	rmdir(cache);
	rmdir(dir);
}

int main(void)
{
	um_loader_add_hostsyms(g_hs, 2);
	test_leb();
	test_decode();
	test_walk();
	test_imports();
	test_opcodes();
	test_trie();
	test_math();
	test_image_chained(0);
	test_image_chained(1);
	test_image_kext_relocs();
	test_snapshot();
	printf("test-loader: %d checks, %d failures\n", checks, fails);
	return fails != 0;
}
