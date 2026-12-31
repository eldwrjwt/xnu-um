/*
 * xnu-um loader: pure decoders for Mach-O fixups (chained fixups, dyld info opcodes, export trie).
 * Semantics follow the public dyld fixup-chains / loader.h format descriptions.
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#include "fixups.h"
#include "macho_defs.h"
#include <stdlib.h>
#include <string.h>

static uint16_t rd16(const uint8_t *p) { uint16_t v; memcpy(&v, p, 2); return v; }
static uint32_t rd32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }
static uint64_t rd64(const uint8_t *p) { uint64_t v; memcpy(&v, p, 8); return v; }

int um_uleb(const uint8_t **pp, const uint8_t *end, uint64_t *out)
{
	const uint8_t *p = *pp;
	uint64_t v = 0;
	unsigned shift = 0;
	for (;;) {
		if (p >= end || shift > 63)
			return -1;
		uint8_t b = *p++;
		v |= (uint64_t)(b & 0x7f) << shift;
		shift += 7;
		if (!(b & 0x80))
			break;
	}
	*pp = p;
	*out = v;
	return 0;
}

int um_sleb(const uint8_t **pp, const uint8_t *end, int64_t *out)
{
	const uint8_t *p = *pp;
	uint64_t v = 0;
	unsigned shift = 0;
	uint8_t b;
	do {
		if (p >= end || shift > 63)
			return -1;
		b = *p++;
		v |= (uint64_t)(b & 0x7f) << shift;
		shift += 7;
	} while (b & 0x80);
	if (shift < 64 && (b & 0x40))
		v |= ~0ull << shift;
	*pp = p;
	*out = (int64_t)v;
	return 0;
}

const char *um_cfix_format_name(uint16_t f)
{
	switch (f) {
	case DYLD_CHAINED_PTR_ARM64E: return "ARM64E";
	case DYLD_CHAINED_PTR_64: return "64";
	case DYLD_CHAINED_PTR_32: return "32";
	case DYLD_CHAINED_PTR_32_CACHE: return "32_CACHE";
	case DYLD_CHAINED_PTR_32_FIRMWARE: return "32_FIRMWARE";
	case DYLD_CHAINED_PTR_64_OFFSET: return "64_OFFSET";
	case DYLD_CHAINED_PTR_ARM64E_KERNEL: return "ARM64E_KERNEL";
	case DYLD_CHAINED_PTR_64_KERNEL_CACHE: return "64_KERNEL_CACHE";
	case DYLD_CHAINED_PTR_ARM64E_USERLAND: return "ARM64E_USERLAND";
	case DYLD_CHAINED_PTR_ARM64E_FIRMWARE: return "ARM64E_FIRMWARE";
	case DYLD_CHAINED_PTR_X86_64_KERNEL_CACHE: return "X86_64_KERNEL_CACHE";
	case DYLD_CHAINED_PTR_ARM64E_USERLAND24: return "ARM64E_USERLAND24";
	case DYLD_CHAINED_PTR_ARM64E_SHARED_CACHE: return "ARM64E_SHARED_CACHE";
	case DYLD_CHAINED_PTR_ARM64E_SEGMENTED: return "ARM64E_SEGMENTED";
	default: return "?";
	}
}

unsigned um_cfix_ptr_size(uint16_t f)
{
	switch (f) {
	case DYLD_CHAINED_PTR_ARM64E: case DYLD_CHAINED_PTR_64: case DYLD_CHAINED_PTR_64_OFFSET:
	case DYLD_CHAINED_PTR_ARM64E_KERNEL: case DYLD_CHAINED_PTR_64_KERNEL_CACHE:
	case DYLD_CHAINED_PTR_ARM64E_USERLAND: case DYLD_CHAINED_PTR_ARM64E_FIRMWARE:
	case DYLD_CHAINED_PTR_X86_64_KERNEL_CACHE: case DYLD_CHAINED_PTR_ARM64E_USERLAND24:
	case DYLD_CHAINED_PTR_ARM64E_SHARED_CACHE: case DYLD_CHAINED_PTR_ARM64E_SEGMENTED:
		return 8;
	default:
		return 0; /* 32-bit formats are not used by any 64-bit image we load */
	}
}

static int64_t sext(uint64_t v, unsigned bits)
{
	uint64_t m = 1ull << (bits - 1);
	v &= (1ull << bits) - 1;
	return (int64_t)((v ^ m) - m);
}

int um_cfix_decode(uint16_t f, uint64_t raw, struct um_cfix *o)
{
	memset(o, 0, sizeof(*o));
	o->format = f;
	switch (f) {
	case DYLD_CHAINED_PTR_ARM64E:
	case DYLD_CHAINED_PTR_ARM64E_KERNEL:
	case DYLD_CHAINED_PTR_ARM64E_USERLAND:
	case DYLD_CHAINED_PTR_ARM64E_FIRMWARE:
	case DYLD_CHAINED_PTR_ARM64E_USERLAND24: {
		unsigned stride = (f == DYLD_CHAINED_PTR_ARM64E_KERNEL || f == DYLD_CHAINED_PTR_ARM64E_FIRMWARE) ? 4 : 8;
		int auth = (int)(raw >> 63), bind = (int)((raw >> 62) & 1);
		int ord24 = (f == DYLD_CHAINED_PTR_ARM64E_USERLAND24);
		o->next_bytes = (uint32_t)((raw >> 51) & 0x7ff) * stride;
		o->auth = (uint8_t)auth;
		if (auth) {
			o->diversity = (uint16_t)(raw >> 32);
			o->addr_div = (uint8_t)((raw >> 48) & 1);
			o->key = (uint8_t)((raw >> 49) & 3);
		}
		if (bind) {
			o->kind = UM_CFIX_BIND;
			o->ordinal = (uint32_t)(raw & (ord24 ? 0xffffff : 0xffff));
			if (!auth)
				o->addend = sext(raw >> 32, 19);
		} else {
			o->kind = UM_CFIX_REBASE;
			if (auth) {
				o->target = raw & 0xffffffffull;
				/* auth rebase targets are runtime offsets for every arm64e flavour */
				o->target_kind = UM_CT_OFFSET;
			} else {
				o->target = raw & 0x7ffffffffffull;
				o->high8 = (uint8_t)(raw >> 43);
				o->target_kind = (f == DYLD_CHAINED_PTR_ARM64E || f == DYLD_CHAINED_PTR_ARM64E_FIRMWARE)
				                 ? UM_CT_VMADDR : UM_CT_OFFSET;
			}
		}
		return 0;
	}
	case DYLD_CHAINED_PTR_64:
	case DYLD_CHAINED_PTR_64_OFFSET:
		o->next_bytes = (uint32_t)((raw >> 51) & 0xfff) * 4;
		if (raw >> 63) {
			o->kind = UM_CFIX_BIND;
			o->ordinal = (uint32_t)(raw & 0xffffff);
			o->addend = (int64_t)((raw >> 24) & 0xff);
		} else {
			o->kind = UM_CFIX_REBASE;
			o->target = raw & 0xfffffffffull;
			o->high8 = (uint8_t)(raw >> 36);
			o->target_kind = f == DYLD_CHAINED_PTR_64 ? UM_CT_VMADDR : UM_CT_OFFSET;
		}
		return 0;
	case DYLD_CHAINED_PTR_64_KERNEL_CACHE:
	case DYLD_CHAINED_PTR_X86_64_KERNEL_CACHE:
		o->kind = UM_CFIX_REBASE;
		o->target_kind = UM_CT_CACHE_LEVEL;
		o->target = raw & 0x3fffffffull;
		o->cache_level = (uint8_t)((raw >> 30) & 3);
		o->auth = (uint8_t)(raw >> 63);
		if (o->auth) {
			o->diversity = (uint16_t)(raw >> 32);
			o->addr_div = (uint8_t)((raw >> 48) & 1);
			o->key = (uint8_t)((raw >> 49) & 3);
		}
		o->next_bytes = (uint32_t)((raw >> 51) & 0xfff) * (f == DYLD_CHAINED_PTR_X86_64_KERNEL_CACHE ? 1 : 4);
		return 0;
	case DYLD_CHAINED_PTR_ARM64E_SHARED_CACHE:
		o->kind = UM_CFIX_REBASE;
		o->target_kind = UM_CT_OFFSET;
		o->target = raw & 0x3ffffffffull;
		o->auth = (uint8_t)(raw >> 63);
		if (o->auth) {
			o->diversity = (uint16_t)(raw >> 34);
			o->addr_div = (uint8_t)((raw >> 50) & 1);
			o->key = ((raw >> 51) & 1) ? 2 : 0; /* keyIsData: DA else IA */
		} else {
			o->high8 = (uint8_t)(raw >> 34);
		}
		o->next_bytes = (uint32_t)((raw >> 52) & 0x7ff) * 8;
		return 0;
	case DYLD_CHAINED_PTR_ARM64E_SEGMENTED:
		o->kind = UM_CFIX_REBASE;
		o->target_kind = UM_CT_SEGMENT;
		o->target = raw & 0x0fffffffull;
		o->seg_index = (uint8_t)((raw >> 28) & 0xf);
		o->auth = (uint8_t)(raw >> 63);
		if (o->auth) {
			o->diversity = (uint16_t)(raw >> 32);
			o->addr_div = (uint8_t)((raw >> 48) & 1);
			o->key = (uint8_t)((raw >> 49) & 3);
		}
		o->next_bytes = (uint32_t)((raw >> 51) & 0xfff) * 4;
		return 0;
	default:
		return -1;
	}
}

static int walk_chain(uint16_t fmt, uint64_t off, um_mem_fn mem, um_cfix_cb cb, void *ctx, uint64_t *nfix)
{
	unsigned psz = um_cfix_ptr_size(fmt);
	for (;;) {
		uint8_t *loc = mem(ctx, off, psz);
		if (!loc)
			return -3;
		struct um_cfix fx;
		if (um_cfix_decode(fmt, rd64(loc), &fx))
			return -2;
		uint32_t next = fx.next_bytes;
		int r = cb(ctx, off, loc, &fx);
		if (nfix)
			(*nfix)++;
		if (r)
			return r;
		if (!next)
			return 0;
		off += next;
	}
}

int um_cfix_walk(const uint8_t *st, size_t len, um_mem_fn mem, um_cfix_cb cb, void *ctx, uint64_t *nfix)
{
	if (len < 4)
		return -1;
	uint32_t nseg = rd32(st);
	if ((uint64_t)nseg * 4 + 4 > len)
		return -1;
	for (uint32_t s = 0; s < nseg; s++) {
		uint32_t so = rd32(st + 4 + 4 * s);
		if (!so)
			continue;
		if ((uint64_t)so + 22 > len)
			return -1;
		const uint8_t *seg = st + so;
		uint16_t page_size = rd16(seg + 4);
		uint16_t fmt = rd16(seg + 6);
		uint64_t seg_off = rd64(seg + 8);
		uint16_t page_count = rd16(seg + 20);
		if (!um_cfix_ptr_size(fmt))
			return -2;
		if ((uint64_t)so + 22 + 2ull * page_count > len)
			return -1;
		for (uint32_t pg = 0; pg < page_count; pg++) {
			uint16_t start = rd16(seg + 22 + 2 * pg);
			if (start == DYLD_CHAINED_PTR_START_NONE)
				continue;
			uint64_t pbase = seg_off + (uint64_t)pg * page_size;
			int r;
			if (start & DYLD_CHAINED_PTR_START_MULTI) {
				uint32_t idx = start & ~DYLD_CHAINED_PTR_START_MULTI;
				for (;;) {
					if ((uint64_t)so + 22 + 2ull * idx + 2 > len)
						return -1;
					uint16_t e = rd16(seg + 22 + 2 * idx);
					r = walk_chain(fmt, pbase + (e & ~DYLD_CHAINED_PTR_START_LAST), mem, cb, ctx, nfix);
					if (r)
						return r;
					if (e & DYLD_CHAINED_PTR_START_LAST)
						break;
					idx++;
				}
			} else {
				r = walk_chain(fmt, pbase + start, mem, cb, ctx, nfix);
				if (r)
					return r;
			}
		}
	}
	return 0;
}

int um_cfix_import(const uint8_t *blob, size_t len, uint32_t i, struct um_cimport *o)
{
	if (len < sizeof(struct dyld_chained_fixups_header))
		return -1;
	struct dyld_chained_fixups_header h;
	memcpy(&h, blob, sizeof(h));
	if (i >= h.imports_count || h.symbols_format != 0)
		return -1;
	uint64_t name_off;
	memset(o, 0, sizeof(*o));
	switch (h.imports_format) {
	case DYLD_CHAINED_IMPORT:
	case DYLD_CHAINED_IMPORT_ADDEND: {
		unsigned esz = h.imports_format == DYLD_CHAINED_IMPORT ? 4 : 8;
		uint64_t at = h.imports_offset + (uint64_t)i * esz;
		if (at + esz > len)
			return -1;
		uint32_t v = rd32(blob + at);
		uint32_t ord = v & 0xff;
		o->lib_ordinal = ord > 0xf0 ? (int32_t)(int8_t)ord : (int32_t)ord;
		o->weak = (v >> 8) & 1;
		name_off = v >> 9;
		if (esz == 8)
			o->addend = (int32_t)rd32(blob + at + 4);
		break;
	}
	case DYLD_CHAINED_IMPORT_ADDEND64: {
		uint64_t at = h.imports_offset + (uint64_t)i * 16;
		if (at + 16 > len)
			return -1;
		uint64_t v = rd64(blob + at);
		uint32_t ord = v & 0xffff;
		o->lib_ordinal = ord > 0xfff0 ? (int32_t)(int16_t)ord : (int32_t)ord;
		o->weak = (v >> 16) & 1;
		name_off = v >> 32;
		o->addend = (int64_t)rd64(blob + at + 8);
		break;
	}
	default:
		return -1;
	}
	uint64_t s = h.symbols_offset + name_off;
	if (s >= len || !memchr(blob + s, 0, len - s))
		return -1;
	o->name = (const char *)blob + s;
	return 0;
}

/* ---------------- dyld info ---------------- */

int um_rebase_run(const uint8_t *p, size_t len, const struct um_seginfo *segs, uint32_t nsegs,
                  uint32_t psz, um_rebase_cb cb, void *ctx)
{
	const uint8_t *end = p + len;
	uint8_t type = REBASE_TYPE_POINTER;
	uint32_t seg = 0;
	uint64_t off = 0, count, skip;
	int have_seg = 0, r;
#define DO_REBASE() do { \
		if (!have_seg || off + psz > segs[seg].vmsize) return -1; \
		if ((r = cb(ctx, seg, off, type))) return r; } while (0)
	while (p < end) {
		uint8_t b = *p++, imm = b & REBASE_IMMEDIATE_MASK;
		switch (b & REBASE_OPCODE_MASK) {
		case REBASE_OPCODE_DONE:
			return 0;
		case REBASE_OPCODE_SET_TYPE_IMM:
			type = imm;
			break;
		case REBASE_OPCODE_SET_SEGMENT_AND_OFFSET_ULEB:
			if (imm >= nsegs || um_uleb(&p, end, &off)) return -1;
			seg = imm; have_seg = 1;
			break;
		case REBASE_OPCODE_ADD_ADDR_ULEB:
			if (um_uleb(&p, end, &skip)) return -1;
			off += skip;
			break;
		case REBASE_OPCODE_ADD_ADDR_IMM_SCALED:
			off += (uint64_t)imm * psz;
			break;
		case REBASE_OPCODE_DO_REBASE_IMM_TIMES:
			for (unsigned i = 0; i < imm; i++) { DO_REBASE(); off += psz; }
			break;
		case REBASE_OPCODE_DO_REBASE_ULEB_TIMES:
			if (um_uleb(&p, end, &count)) return -1;
			for (uint64_t i = 0; i < count; i++) { DO_REBASE(); off += psz; }
			break;
		case REBASE_OPCODE_DO_REBASE_ADD_ADDR_ULEB:
			if (um_uleb(&p, end, &skip)) return -1;
			DO_REBASE();
			off += skip + psz;
			break;
		case REBASE_OPCODE_DO_REBASE_ULEB_TIMES_SKIPPING_ULEB:
			if (um_uleb(&p, end, &count) || um_uleb(&p, end, &skip)) return -1;
			for (uint64_t i = 0; i < count; i++) { DO_REBASE(); off += skip + psz; }
			break;
		default:
			return -1;
		}
	}
#undef DO_REBASE
	return 0;
}

int um_bind_run(const uint8_t *p, size_t len, const struct um_seginfo *segs, uint32_t nsegs,
                uint32_t psz, int lazy, um_bind_cb cb, void *ctx)
{
	const uint8_t *end = p + len;
	struct um_bind_rec rec;
	uint64_t v, count, skip;
	int have_seg = 0, threaded = 0, r;
	memset(&rec, 0, sizeof(rec));
	rec.type = BIND_TYPE_POINTER;
#define DO_BIND() do { \
		if (!rec.name) return -1; \
		if (!threaded && (!have_seg || rec.seg_off + psz > segs[rec.seg].vmsize)) return -1; \
		rec.threaded_table_add = (uint8_t)threaded; rec.threaded_apply = 0; \
		if ((r = cb(ctx, &rec))) return r; } while (0)
	while (p < end) {
		uint8_t b = *p++, imm = b & BIND_IMMEDIATE_MASK;
		switch (b & BIND_OPCODE_MASK) {
		case BIND_OPCODE_DONE:
			if (!lazy)
				return 0;
			break;
		case BIND_OPCODE_SET_DYLIB_ORDINAL_IMM:
			rec.lib_ordinal = imm;
			break;
		case BIND_OPCODE_SET_DYLIB_ORDINAL_ULEB:
			if (um_uleb(&p, end, &v)) return -1;
			rec.lib_ordinal = (int32_t)v;
			break;
		case BIND_OPCODE_SET_DYLIB_SPECIAL_IMM:
			rec.lib_ordinal = imm ? (int32_t)(int8_t)(BIND_OPCODE_MASK | imm) : 0;
			break;
		case BIND_OPCODE_SET_SYMBOL_TRAILING_FLAGS_IMM: {
			const uint8_t *z = memchr(p, 0, (size_t)(end - p));
			if (!z) return -1;
			rec.name = (const char *)p;
			rec.flags = imm;
			p = z + 1;
			break;
		}
		case BIND_OPCODE_SET_TYPE_IMM:
			rec.type = imm;
			break;
		case BIND_OPCODE_SET_ADDEND_SLEB:
			if (um_sleb(&p, end, &rec.addend)) return -1;
			break;
		case BIND_OPCODE_SET_SEGMENT_AND_OFFSET_ULEB:
			if (imm >= nsegs || um_uleb(&p, end, &rec.seg_off)) return -1;
			rec.seg = imm; have_seg = 1;
			break;
		case BIND_OPCODE_ADD_ADDR_ULEB:
			if (um_uleb(&p, end, &skip)) return -1;
			rec.seg_off += skip;
			break;
		case BIND_OPCODE_DO_BIND:
			DO_BIND();
			if (!threaded) rec.seg_off += psz;
			break;
		case BIND_OPCODE_DO_BIND_ADD_ADDR_ULEB:
			if (um_uleb(&p, end, &skip)) return -1;
			DO_BIND();
			rec.seg_off += skip + psz;
			break;
		case BIND_OPCODE_DO_BIND_ADD_ADDR_IMM_SCALED:
			DO_BIND();
			rec.seg_off += (uint64_t)imm * psz + psz;
			break;
		case BIND_OPCODE_DO_BIND_ULEB_TIMES_SKIPPING_ULEB:
			if (um_uleb(&p, end, &count) || um_uleb(&p, end, &skip)) return -1;
			for (uint64_t i = 0; i < count; i++) { DO_BIND(); rec.seg_off += skip + psz; }
			break;
		case BIND_OPCODE_THREADED:
			if (imm == BIND_SUBOPCODE_THREADED_SET_BIND_ORDINAL_TABLE_SIZE_ULEB) {
				if (um_uleb(&p, end, &count)) return -1;
				threaded = 1;
			} else if (imm == BIND_SUBOPCODE_THREADED_APPLY) {
				if (!have_seg) return -1;
				struct um_bind_rec a = rec;
				a.threaded_table_add = 0;
				a.threaded_apply = 1;
				if ((r = cb(ctx, &a))) return r;
			} else {
				return -1;
			}
			break;
		default:
			return -1;
		}
	}
#undef DO_BIND
	return 0;
}

/* ---------------- export trie ---------------- */

static int trie_terminal(const uint8_t *trie, const uint8_t *p, const uint8_t *end, struct um_export *o)
{
	(void)trie;
	memset(o, 0, sizeof(*o));
	if (um_uleb(&p, end, &o->flags))
		return -1;
	if (o->flags & EXPORT_SYMBOL_FLAGS_REEXPORT) {
		if (um_uleb(&p, end, &o->other))
			return -1;
		const uint8_t *z = memchr(p, 0, (size_t)(end - p));
		if (!z)
			return -1;
		o->import_name = (const char *)p;
	} else {
		if (um_uleb(&p, end, &o->address))
			return -1;
		if ((o->flags & EXPORT_SYMBOL_FLAGS_STUB_AND_RESOLVER) && um_uleb(&p, end, &o->other))
			return -1;
	}
	return 0;
}

int um_trie_lookup(const uint8_t *trie, size_t len, const char *name, struct um_export *out)
{
	const uint8_t *end = trie + len, *p = trie;
	const char *s = name;
	unsigned guard = 0;
	while (p < end && guard++ < 4096) {
		uint64_t tsz;
		if (um_uleb(&p, end, &tsz))
			return -1;
		const uint8_t *term = p;
		if (tsz > (uint64_t)(end - p))
			return -1;
		if (*s == 0)
			return tsz ? trie_terminal(trie, term, term + tsz, out) : -1;
		p += tsz;
		if (p >= end)
			return -1;
		uint8_t nchild = *p++;
		const uint8_t *next = NULL;
		for (unsigned c = 0; c < nchild; c++) {
			const char *e = (const char *)p;
			const uint8_t *z = memchr(p, 0, (size_t)(end - p));
			if (!z)
				return -1;
			size_t el = (size_t)(z - p);
			p = z + 1;
			uint64_t child;
			if (um_uleb(&p, end, &child))
				return -1;
			if (!next && strncmp(e, s, el) == 0) {
				if (child >= len)
					return -1;
				next = trie + child;
				s += el;
			}
		}
		if (!next)
			return -1;
		p = next;
	}
	return -1;
}

struct twalk { const uint8_t *trie, *end; char name[4096]; um_trie_cb cb; void *ctx; unsigned depth; };

static int trie_walk_node(struct twalk *w, const uint8_t *p, size_t nlen)
{
	uint64_t tsz;
	if (++w->depth > 512)
		return -1;
	if (um_uleb(&p, w->end, &tsz) || tsz > (uint64_t)(w->end - p))
		return -1;
	if (tsz) {
		struct um_export e;
		if (trie_terminal(w->trie, p, p + tsz, &e))
			return -1;
		w->name[nlen] = 0;
		int r = w->cb(w->ctx, w->name, &e);
		if (r)
			return r;
	}
	p += tsz;
	if (p >= w->end)
		return -1;
	uint8_t nchild = *p++;
	for (unsigned c = 0; c < nchild; c++) {
		const uint8_t *z = memchr(p, 0, (size_t)(w->end - p));
		if (!z)
			return -1;
		size_t el = (size_t)(z - p);
		if (nlen + el >= sizeof(w->name))
			return -1;
		memcpy(w->name + nlen, p, el);
		p = z + 1;
		uint64_t child;
		if (um_uleb(&p, w->end, &child) || child >= (uint64_t)(w->end - w->trie))
			return -1;
		int r = trie_walk_node(w, w->trie + child, nlen + el);
		if (r)
			return r;
	}
	w->depth--;
	return 0;
}

int um_trie_walk(const uint8_t *trie, size_t len, um_trie_cb cb, void *ctx)
{
	if (!len)
		return 0;
	struct twalk *w = malloc(sizeof(*w)); /* 4 KiB name buffer; not on the (small) caller stack, nor in every thread's TLS */
	if (!w)
		return -1;
	w->trie = trie; w->end = trie + len; w->cb = cb; w->ctx = ctx; w->depth = 0;
	const int r = trie_walk_node(w, trie, 0);
	free(w);
	return r;
}

/* ---------------- classic relocation math ---------------- */

int um_x86_pcrel32(int32_t stored, uint64_t site, uint64_t target, int32_t *out)
{
	int64_t d = (int64_t)stored + (int64_t)(target - (site + 4));
	if (d < INT32_MIN || d > INT32_MAX)
		return -1;
	*out = (int32_t)d;
	return 0;
}

int um_arm64_branch26(uint32_t insn, uint64_t site, uint64_t target, uint32_t *out)
{
	int64_t d = (int64_t)(target - site);
	if ((d & 3) || d < -(1ll << 27) || d >= (1ll << 27))
		return -1;
	*out = (insn & 0xfc000000u) | ((uint32_t)(d >> 2) & 0x03ffffffu);
	return 0;
}
