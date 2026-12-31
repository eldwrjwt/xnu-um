/*
 * xnu-um loader: apply fixups to a mapped image (chained fixups, dyld info opcodes incl. arm64e
 * threaded binds, LC_DYSYMTAB local/external relocations for kext bundles and static kernels).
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

uint64_t um_image_mh_rt(const struct um_image *im) { return im->mh_vmaddr + im->slide; }

void *um_image_ptr(struct um_image *im, uint64_t vmaddr, uint64_t len)
{
	if (vmaddr < im->vmlo || vmaddr > im->vmhi || len > im->vmhi - vmaddr)
		return NULL;
	return im->base + (vmaddr - im->vmlo);
}

/* run address of host bytes inside the image's mapping (segments or island) */
uint64_t um_image_run_of(const struct um_image *im, const void *p)
{
	return (uint64_t)(uintptr_t)p + (uint64_t)im->run_delta;
}
#define run_of um_image_run_of

uint8_t *um_island_alloc(struct um_image *im, uint64_t size)
{
	size = (size + 15) & ~15ull;
	if (!im->island || im->island_used + size > im->island_size)
		return NULL;
	uint8_t *p = im->island + im->island_used;
	im->island_used += size;
	return p;
}

static uint64_t rd64(const void *p) { uint64_t v; memcpy(&v, p, 8); return v; }
static void wr64(void *p, uint64_t v) { memcpy(p, &v, 8); }
static uint32_t rd32(const void *p) { uint32_t v; memcpy(&v, p, 4); return v; }
static void wr32(void *p, uint32_t v) { memcpy(p, &v, 4); }

struct missing { char *err; size_t errlen; unsigned n; int allow; };

static int note_missing(struct um_image *im, struct missing *m, const char *name)
{
	if (m->n++ == 0)
		um_seterr(m->err, m->errlen, "%s: undefined symbol %s", im->path, name);
	if (m->n <= 20)
		fprintf(stderr, "xnu-um loader: %s: undefined symbol %s%s\n", im->path, name,
		        m->allow ? " (bound to 0)" : "");
	return 0;
}

/* ---------------- chained ---------------- */

struct cctx {
	struct um_image *im;
	const struct um_load_opts *o;
	uint64_t *imports; uint32_t nimports;
	uint64_t level_base[4];
	char *err; size_t errlen;
	uint64_t mh_rt;
};

static uint8_t *cmem(void *vctx, uint64_t off, uint64_t len)
{
	struct cctx *c = vctx;
	uint64_t rt = c->mh_rt + off - (uint64_t)c->im->run_delta;   /* host address */
	uint64_t lo = (uint64_t)(uintptr_t)c->im->base, hi = lo + (c->im->vmhi - c->im->vmlo);
	if (rt < lo || rt > hi || len > hi - rt)
		return NULL;
	return (uint8_t *)(uintptr_t)rt;
}

static int capply(void *vctx, uint64_t off, uint8_t *loc, const struct um_cfix *f)
{
	struct cctx *c = vctx;
	struct um_image *im = c->im;
	uint64_t v;
	(void)off;
	if (f->kind == UM_CFIX_BIND) {
		if (f->ordinal >= c->nimports) {
			um_seterr(c->err, c->errlen, "%s: chained bind ordinal %u out of range", im->path, f->ordinal);
			return -10;
		}
		v = c->imports[f->ordinal] + (uint64_t)f->addend;
	} else {
		switch (f->target_kind) {
		case UM_CT_VMADDR: v = f->target + im->slide; break;
		case UM_CT_OFFSET: v = c->mh_rt + f->target; break;
		case UM_CT_CACHE_LEVEL:
			if (!c->level_base[f->cache_level]) {
				um_seterr(c->err, c->errlen, "%s: kernel-cache level %u fixup without base", im->path, f->cache_level);
				return -10;
			}
			v = c->level_base[f->cache_level] + f->target;
			break;
		case UM_CT_SEGMENT:
			if (f->seg_index >= im->nsegs) {
				um_seterr(c->err, c->errlen, "%s: segmented fixup seg %u out of range", im->path, f->seg_index);
				return -10;
			}
			v = im->segs[f->seg_index].vmaddr + im->slide + f->target;
			break;
		default:
			return -10;
		}
		if (!f->auth)
			v |= (uint64_t)f->high8 << 56;
	}
	if (f->auth)
		v = um_pac_sign(v, (uint64_t)(uintptr_t)loc + (uint64_t)im->run_delta, f->key, f->addr_div, f->diversity,
		                c->o->pac);
	wr64(loc, v);
	return 0;
}

int um_apply_chained(struct um_image *im, const struct um_load_opts *o, char *err, size_t errlen)
{
	struct dyld_chained_fixups_header h;
	if (im->chained_size < sizeof(h)) {
		um_seterr(err, errlen, "%s: chained fixups header truncated", im->path);
		return -1;
	}
	memcpy(&h, im->chained, sizeof(h));
	if (h.fixups_version != 0 || h.starts_offset >= im->chained_size) {
		um_seterr(err, errlen, "%s: bad chained fixups header (v%u)", im->path, h.fixups_version);
		return -1;
	}
	struct cctx c = { .im = im, .o = o, .err = err, .errlen = errlen, .mh_rt = um_image_mh_rt(im) };
	c.level_base[0] = c.mh_rt;
	struct missing m = { err, errlen, 0, o->allow_undefined };
	if (h.imports_count) {
		c.imports = calloc(h.imports_count, sizeof(uint64_t));
		if (!c.imports)
			return -1;
		c.nimports = h.imports_count;
		for (uint32_t i = 0; i < h.imports_count; i++) {
			struct um_cimport ci;
			if (um_cfix_import(im->chained, im->chained_size, i, &ci)) {
				um_seterr(err, errlen, "%s: bad chained import %u", im->path, i);
				free(c.imports);
				return -1;
			}
			uint64_t a = 0;
			if (um_resolve(im, ci.lib_ordinal, ci.name, ci.weak, &a) && !ci.weak)
				note_missing(im, &m, ci.name);
			c.imports[i] = a + (uint64_t)ci.addend;
		}
		if (m.n && !o->allow_undefined) {
			free(c.imports);
			return -1;
		}
	}
	int r = um_cfix_walk(im->chained + h.starts_offset, im->chained_size - h.starts_offset, cmem, capply, &c,
	                     &im->nfixups);
	free(c.imports);
	if (r) {
		if (r != -10)
			um_seterr(err, errlen, "%s: chained fixup walk failed (%d: %s)", im->path, r,
			          r == -2 ? "unsupported pointer format" : r == -3 ? "location outside image" : "malformed");
		return -1;
	}
	return 0;
}

/* ---------------- dyld info ---------------- */

struct dctx {
	struct um_image *im;
	const struct um_load_opts *o;
	struct um_seginfo segs[64];   /* dyld-info images: at most 64 segments */
	struct missing m;
	uint64_t *table; uint32_t ntable, captable; /* threaded bind ordinal table */
	char *err; size_t errlen;
};

static int drebase(void *vctx, uint32_t seg, uint64_t off, uint8_t type)
{
	struct dctx *d = vctx;
	struct um_image *im = d->im;
	void *loc = um_image_ptr(im, im->segs[seg].vmaddr + off, 8);
	if (!loc)
		return -1;
	if (type == REBASE_TYPE_POINTER)
		wr64(loc, rd64(loc) + im->slide);
	else if (type == REBASE_TYPE_TEXT_ABSOLUTE32)
		wr32(loc, rd32(loc) + (uint32_t)im->slide);
	else
		return -1;
	im->nfixups++;
	return 0;
}

/* arm64e "threaded" chain (pre-LC_DYLD_CHAINED_FIXUPS): DYLD_CHAINED_PTR_ARM64E with 8-byte stride,
   binds index the threaded ordinal table */
static int threaded_apply(struct dctx *d, uint64_t vmaddr)
{
	struct um_image *im = d->im;
	for (;;) {
		uint8_t *loc = um_image_ptr(im, vmaddr, 8);
		if (!loc)
			return -1;
		struct um_cfix f;
		um_cfix_decode(DYLD_CHAINED_PTR_ARM64E, rd64(loc), &f);
		uint64_t v;
		if (f.kind == UM_CFIX_BIND) {
			if (f.ordinal >= d->ntable)
				return -1;
			v = d->table[f.ordinal] + (uint64_t)f.addend;
		} else if (f.auth) {
			v = um_image_mh_rt(im) + f.target;
		} else {
			v = (f.target | (uint64_t)f.high8 << 56) + im->slide;
		}
		if (f.auth)
			v = um_pac_sign(v, (uint64_t)(uintptr_t)loc + (uint64_t)im->run_delta, f.key, f.addr_div, f.diversity,
			                d->o->pac);
		wr64(loc, v);
		im->nfixups++;
		if (!f.next_bytes)
			return 0;
		vmaddr += f.next_bytes;
	}
}

static int dbind(void *vctx, const struct um_bind_rec *r)
{
	struct dctx *d = vctx;
	struct um_image *im = d->im;
	if (r->threaded_apply)
		return threaded_apply(d, im->segs[r->seg].vmaddr + r->seg_off);
	uint64_t a = 0;
	int weak = (r->flags & BIND_SYMBOL_FLAGS_WEAK_IMPORT) != 0;
	if (um_resolve(im, r->lib_ordinal, r->name, weak, &a) && !weak)
		note_missing(im, &d->m, r->name);
	if (r->threaded_table_add) {
		if (d->ntable == d->captable) {
			uint32_t nc = d->captable ? d->captable * 2 : 64;
			uint64_t *t = realloc(d->table, nc * sizeof(*t));
			if (!t)
				return -1;
			d->table = t; d->captable = nc;
		}
		d->table[d->ntable++] = a + (uint64_t)r->addend;
		return 0;
	}
	void *loc = um_image_ptr(im, im->segs[r->seg].vmaddr + r->seg_off, 8);
	if (!loc || r->type != BIND_TYPE_POINTER)
		return -1;
	wr64(loc, a + (uint64_t)r->addend);
	im->nfixups++;
	return 0;
}

int um_apply_dyldinfo(struct um_image *im, const struct um_load_opts *o, char *err, size_t errlen)
{
	struct dyld_info_command di;
	memcpy(&di, im->dyld_info, sizeof(di));
	struct dctx d = { .im = im, .o = o, .err = err, .errlen = errlen };
	d.m = (struct missing){ err, errlen, 0, o->allow_undefined };
	if (im->nsegs > 64) {
		um_seterr(err, errlen, "%s: %u segments with LC_DYLD_INFO (at most 64)", im->path, im->nsegs);
		return -1;
	}
	for (uint32_t i = 0; i < im->nsegs; i++)
		d.segs[i] = (struct um_seginfo){ im->segs[i].vmaddr, im->segs[i].vmsize };
	const uint8_t *f = im->file;
	int r = 0;
	if (di.rebase_size && (r = um_rebase_run(f + di.rebase_off, di.rebase_size, d.segs, im->nsegs, 8, drebase, &d))) {
		um_seterr(err, errlen, "%s: rebase opcodes failed (%d)", im->path, r);
		return -1;
	}
	if (di.bind_size && (r = um_bind_run(f + di.bind_off, di.bind_size, d.segs, im->nsegs, 8, 0, dbind, &d)))
		goto bindfail;
	if (di.lazy_bind_size && (r = um_bind_run(f + di.lazy_bind_off, di.lazy_bind_size, d.segs, im->nsegs, 8, 1, dbind, &d)))
		goto bindfail;
	/* weak_bind (C++ weak-def coalescing across images) is not performed: each image keeps its own copy */
	free(d.table);
	if (d.m.n && !o->allow_undefined)
		return -1;
	return 0;
bindfail:
	free(d.table);
	if (!d.m.n)
		um_seterr(err, errlen, "%s: bind opcodes failed (%d)", im->path, r);
	return -1;
}

/* ---------------- classic relocations ---------------- */

static uint64_t reloc_base(const struct um_image *im)
{
	if (im->cputype == CPU_TYPE_X86_64 && im->filetype != MH_KEXT_BUNDLE) {
		for (uint32_t i = 0; i < im->nsegs; i++)
			if (im->segs[i].initprot & VM_PROT_WRITE)
				return im->segs[i].vmaddr;
	}
	return im->nsegs ? im->segs[0].vmaddr : 0;
}

struct rsym { uint64_t newv, oldv; const char *name; int local; };

static int reloc_sym(struct um_image *im, const struct um_load_opts *o, uint64_t site_vm, uint32_t type, uint32_t info,
                     struct rsym *s, struct missing *m)
{
	memset(s, 0, sizeof(*s));
	if (!R_EXTERN(info)) {
		s->local = 1;
		s->newv = im->slide; /* delta for section-relative (local) relocations */
		return 0;
	}
	uint32_t idx = R_SYMBOLNUM(info);
	if (!im->symtab || idx >= im->nsyms)
		return -1;
	struct nlist_64 n;
	memcpy(&n, im->symtab + (uint64_t)idx * sizeof(n), sizeof(n));
	if (n.n_strx >= im->strsize)
		return -1;
	s->name = im->strtab + n.n_strx;
	if ((n.n_type & N_TYPE) == N_SECT) {
		s->oldv = n.n_value;
		s->newv = n.n_value + im->slide;
		return 0;
	}
	if ((n.n_type & N_TYPE) == N_ABS) {
		s->oldv = s->newv = n.n_value;
		return 0;
	}
	int weak0 = (n.n_desc & N_WEAK_REF) != 0;
	if (im->filetype == MH_KEXT_BUNDLE && o->kext_resolve) {
		const char *nm = s->name;
		const char *ov = o->reloc_override ? o->reloc_override(o->kext_ctx, site_vm) : NULL;
		uint64_t a = 0;
		s->oldv = 0;
		if (ov) {
			nm = ov;
			uint64_t lv = um_image_local_def(im, ov);
			if (lv) { s->newv = lv + im->slide; return 0; }
		}
		if (o->kext_resolve(o->kext_ctx, nm, &a)) { s->newv = a; return 0; }
		if (weak0) { s->newv = 0; return 0; }
		int branch = im->cputype == CPU_TYPE_X86_64 ? type == X86_64_RELOC_BRANCH : type == ARM64_RELOC_BRANCH26;
		if (o->missing) { s->newv = o->missing(o->kext_ctx, im, nm, branch); return 0; }
		note_missing(im, m, nm);
		s->newv = 0;
		return 0;
	}
	int ord = GET_LIBRARY_ORDINAL(n.n_desc);
	int32_t lo = ord == DYNAMIC_LOOKUP_ORDINAL ? BIND_SPECIAL_DYLIB_FLAT_LOOKUP
	           : ord == EXECUTABLE_ORDINAL ? BIND_SPECIAL_DYLIB_MAIN_EXECUTABLE : ord;
	/* kext bundles are flat-namespace against the kernel and other kexts */
	if (im->filetype == MH_KEXT_BUNDLE)
		lo = BIND_SPECIAL_DYLIB_FLAT_LOOKUP;
	int weak = (n.n_desc & N_WEAK_REF) != 0;
	uint64_t a = 0;
	if (um_resolve(im, lo, s->name, weak, &a) && !weak)
		note_missing(im, m, s->name);
	s->newv = a;
	s->oldv = 0;
	return 0;
}

static uint8_t *x86_branch_stub(struct um_image *im, uint64_t target)
{
	/* jmp *0(%rip); .quad target */
	uint8_t *p = um_island_alloc(im, 16);
	if (!p)
		return NULL;
	static const uint8_t jmp[6] = { 0xff, 0x25, 0, 0, 0, 0 };
	memcpy(p, jmp, 6);
	memcpy(p + 6, &target, 8);
	return p;
}

static uint8_t *arm64_branch_stub(struct um_image *im, uint64_t target)
{
	/* ldr x16, #8; br x16; .quad target */
	uint8_t *p = um_island_alloc(im, 16);
	if (!p)
		return NULL;
	wr32(p, 0x58000050u);
	wr32(p + 4, 0xd61f0200u);
	wr64(p + 8, target);
	return p;
}

static uint8_t *got_slot(struct um_image *im, uint64_t target)
{
	uint8_t *p = um_island_alloc(im, 8);
	if (p)
		wr64(p, target);
	return p;
}

static int do_relocs(struct um_image *im, const struct um_load_opts *o, const struct relocation_info *rel,
                     uint32_t n, struct missing *m, char *err, size_t errlen)
{
	uint64_t rb = reloc_base(im);
	for (uint32_t i = 0; i < n; i++) {
		struct relocation_info r;
		memcpy(&r, &rel[i], sizeof(r));
		if ((uint32_t)r.r_address & R_SCATTERED) {
			um_seterr(err, errlen, "%s: scattered relocation not supported", im->path);
			return -1;
		}
		uint32_t type = R_TYPE(r.r_info), len = R_LENGTH(r.r_info), pcrel = R_PCREL(r.r_info);
		uint64_t vm = rb + (uint64_t)(int64_t)r.r_address;
		uint8_t *loc = um_image_ptr(im, vm, len == 3 ? 8 : 4);
		if (!loc) {
			um_seterr(err, errlen, "%s: relocation at %#llx outside image", im->path, (unsigned long long)vm);
			return -1;
		}
		uint64_t site = vm + im->slide;   /* run address of the fixup (pc-relative and PAC address diversity) */
		struct rsym s;
		if (reloc_sym(im, o, vm, type, r.r_info, &s, m)) {
			um_seterr(err, errlen, "%s: bad relocation symbol", im->path);
			return -1;
		}
		im->nfixups++;
		if (im->cputype == CPU_TYPE_X86_64) {
			switch (type) {
			case X86_64_RELOC_UNSIGNED:
				if (pcrel) goto unsup;
				if (len == 3) wr64(loc, rd64(loc) + (s.newv - s.oldv));
				else if (len == 2) wr32(loc, rd32(loc) + (uint32_t)(s.newv - s.oldv));
				else goto unsup;
				continue;
			case X86_64_RELOC_SUBTRACTOR: {
				/* pair: SUBTRACTOR(A) then UNSIGNED(B): value = B - A + addend */
				if (i + 1 >= n) goto unsup;
				struct relocation_info r2;
				memcpy(&r2, &rel[++i], sizeof(r2));
				if (R_TYPE(r2.r_info) != X86_64_RELOC_UNSIGNED) goto unsup;
				struct rsym b;
				if (reloc_sym(im, o, vm, R_TYPE(r2.r_info), r2.r_info, &b, m)) goto unsup;
				/* local entries resolve to newv=slide, oldv=0, i.e. "moved by the slide" */
				uint64_t delta = (b.newv - b.oldv) - (s.newv - s.oldv);
				if (len == 3) wr64(loc, rd64(loc) + delta);
				else wr32(loc, rd32(loc) + (uint32_t)delta);
				continue;
			}
			case X86_64_RELOC_BRANCH:
			case X86_64_RELOC_SIGNED:
			case X86_64_RELOC_SIGNED_1:
			case X86_64_RELOC_SIGNED_2:
			case X86_64_RELOC_SIGNED_4:
			case X86_64_RELOC_GOT_LOAD:
			case X86_64_RELOC_GOT: {
				if (!pcrel || len != 2) goto unsup;
				if (s.local)
					continue; /* intra-image pc-relative: both ends moved together */
				uint64_t target = s.newv;
				if (type == X86_64_RELOC_GOT_LOAD || type == X86_64_RELOC_GOT) {
					uint8_t *g = got_slot(im, target);
					if (!g) goto island;
					target = run_of(im, g);
				}
				int32_t d;
				if (um_x86_pcrel32((int32_t)rd32(loc), site, target, &d)) {
					if (type != X86_64_RELOC_BRANCH) {
						um_seterr(err, errlen, "%s: rip-relative reference to %s out of +-2GB range (load the image near its target)",
						          im->path, s.name ? s.name : "?");
						return -1;
					}
					uint8_t *st = x86_branch_stub(im, target);
					if (!st) goto island;
					if (um_x86_pcrel32((int32_t)rd32(loc), site, run_of(im, st), &d)) goto island;
				}
				wr32(loc, (uint32_t)d);
				continue;
			}
			default:
				goto unsup;
			}
		} else if (im->cputype == CPU_TYPE_ARM64) {
			switch (type) {
			case ARM64_RELOC_UNSIGNED:
				if (pcrel) goto unsup;
				if (len == 3) wr64(loc, rd64(loc) + (s.newv - s.oldv));
				else if (len == 2) wr32(loc, rd32(loc) + (uint32_t)(s.newv - s.oldv));
				else goto unsup;
				continue;
			case ARM64_RELOC_AUTHENTICATED_POINTER: {
				/* stored: addend:32 diversity:16 addrDiv:1 key:2 ... auth:1 (object-file encoding) */
				if (len != 3 || s.local) goto unsup;
				uint64_t raw = rd64(loc);
				uint64_t v = s.newv + (uint64_t)(int64_t)(int32_t)(uint32_t)raw;
				v = um_pac_sign(v, site, (unsigned)((raw >> 49) & 3), (int)((raw >> 48) & 1),
				                (uint16_t)(raw >> 32), o->pac);
				wr64(loc, v);
				continue;
			}
			case ARM64_RELOC_BRANCH26: {
				if (!pcrel || len != 2) goto unsup;
				if (s.local) continue;
				uint32_t insn = rd32(loc), out;
				if (um_arm64_branch26(insn, site, s.newv, &out)) {
					uint8_t *st = arm64_branch_stub(im, s.newv);
					if (!st || um_arm64_branch26(insn, site, run_of(im, st), &out)) goto island;
				}
				wr32(loc, out);
				continue;
			}
			default:
				goto unsup;
			}
		}
	unsup:
		um_seterr(err, errlen, "%s: unsupported relocation type %u (len %u pcrel %u extern %u) at %#llx",
		          im->path, type, len, pcrel, R_EXTERN(r.r_info), (unsigned long long)vm);
		return -1;
	island:
		um_seterr(err, errlen, "%s: relocation island exhausted / out of range", im->path);
		return -1;
	}
	return 0;
}

int um_apply_relocs(struct um_image *im, const struct um_load_opts *o, char *err, size_t errlen)
{
	struct dysymtab_command d;
	memcpy(&d, im->dysymtab, sizeof(d));
	struct missing m = { err, errlen, 0, o->allow_undefined };
	const uint8_t *f = im->file;
	if (d.nlocrel) {
		if (d.locreloff > im->file_size || (uint64_t)d.nlocrel * 8 > im->file_size - d.locreloff) goto bad;
		if (do_relocs(im, o, (const struct relocation_info *)(f + d.locreloff), d.nlocrel, &m, err, errlen))
			return -1;
	}
	if (d.nextrel) {
		if (d.extreloff > im->file_size || (uint64_t)d.nextrel * 8 > im->file_size - d.extreloff) goto bad;
		if (do_relocs(im, o, (const struct relocation_info *)(f + d.extreloff), d.nextrel, &m, err, errlen))
			return -1;
	}
	if (m.n && !o->allow_undefined)
		return -1;
	return 0;
bad:
	um_seterr(err, errlen, "%s: relocation table outside file", im->path);
	return -1;
}
