/*
 * xnu-um loader: pure fixup decoders (no I/O, no mmap). Unit-tested on any host arch.
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#ifndef UM_LOADER_FIXUPS_H
#define UM_LOADER_FIXUPS_H
#include <stddef.h>
#include <stdint.h>

/* ---------- chained fixups ---------- */
enum um_cfix_kind { UM_CFIX_REBASE = 1, UM_CFIX_BIND = 2 };
enum um_cfix_target {
	UM_CT_VMADDR = 1,     /* target is an unslid vmaddr: result = target + slide */
	UM_CT_OFFSET = 2,     /* target is an offset from the image base (mach header): result = base + target */
	UM_CT_CACHE_LEVEL = 3,/* kernel cache: result = level_base[cache_level] + target */
	UM_CT_SEGMENT = 4,    /* segmented: result = segment[seg_index] runtime start + target */
};

struct um_cfix {
	uint16_t format;      /* DYLD_CHAINED_PTR_* */
	uint8_t  kind;        /* um_cfix_kind */
	uint8_t  target_kind; /* um_cfix_target (rebases) */
	uint8_t  auth;        /* pointer must be signed */
	uint8_t  key;         /* 0 IA, 1 IB, 2 DA, 3 DB */
	uint8_t  addr_div;
	uint8_t  high8;       /* top byte to OR in (non-auth rebases) */
	uint16_t diversity;
	uint8_t  cache_level;
	uint8_t  seg_index;
	uint32_t ordinal;     /* bind: import index */
	int64_t  addend;      /* bind: inline addend */
	uint64_t target;      /* rebase target (see target_kind) */
	uint32_t next_bytes;  /* distance to the next fixup in bytes, 0 = end of chain */
};

/* 0 ok; -1 unsupported/invalid format. 'raw' is the 64-bit (or zero-extended 32-bit) word. */
int um_cfix_decode(uint16_t format, uint64_t raw, struct um_cfix *out);
/* bytes per pointer slot in memory for a format (4 or 8); 0 = unsupported */
unsigned um_cfix_ptr_size(uint16_t format);
const char *um_cfix_format_name(uint16_t format);

/* Walk all chains described by a dyld_chained_starts_in_image blob.
 * starts/starts_len: the starts_in_image table (bounded).
 * mem(ctx, off, len): returns a pointer to 'len' bytes at offset 'off' from the image base (mach header),
 *   or NULL if outside the image.
 * cb(ctx, off, loc, fix): called for each fixup with its base offset and location; return nonzero to stop.
 * Returns 0, or a negative error (-1 malformed, -2 unsupported format, -3 location outside image),
 * or the callback's nonzero return value. *nfix (optional) counts fixups visited. */
typedef uint8_t *(*um_mem_fn)(void *ctx, uint64_t off, uint64_t len);
typedef int (*um_cfix_cb)(void *ctx, uint64_t off, uint8_t *loc, const struct um_cfix *fix);
int um_cfix_walk(const uint8_t *starts, size_t starts_len, um_mem_fn mem, um_cfix_cb cb, void *ctx,
                 uint64_t *nfix);

/* imports table */
struct um_cimport { const char *name; int32_t lib_ordinal; uint8_t weak; int64_t addend; };
/* Decode import i of a chained fixups blob (header at blob). 0 ok, -1 bad. */
int um_cfix_import(const uint8_t *blob, size_t blob_len, uint32_t i, struct um_cimport *out);

/* ---------- dyld info (rebase / bind opcodes) ---------- */
struct um_seginfo { uint64_t vmaddr, vmsize; };
/* rebase: cb(ctx, seg, seg_off, type) per pointer to slide */
typedef int (*um_rebase_cb)(void *ctx, uint32_t seg, uint64_t seg_off, uint8_t type);
int um_rebase_run(const uint8_t *p, size_t len, const struct um_seginfo *segs, uint32_t nsegs,
                  uint32_t ptr_size, um_rebase_cb cb, void *ctx);

struct um_bind_rec {
	uint32_t seg;
	uint64_t seg_off;
	int32_t  lib_ordinal;
	uint8_t  type;
	uint8_t  flags;       /* BIND_SYMBOL_FLAGS_* */
	int64_t  addend;
	const char *name;
	/* threaded binds (BIND_OPCODE_THREADED): */
	uint8_t  threaded_table_add;  /* 1: add (name,ordinal,addend) to ordinal table instead of binding */
	uint8_t  threaded_apply;      /* 1: walk an arm64e threaded chain starting at seg/seg_off */
};
typedef int (*um_bind_cb)(void *ctx, const struct um_bind_rec *rec);
/* lazy=1 for lazy bind streams (DONE does not terminate). */
int um_bind_run(const uint8_t *p, size_t len, const struct um_seginfo *segs, uint32_t nsegs,
                uint32_t ptr_size, int lazy, um_bind_cb cb, void *ctx);

/* ---------- export trie ---------- */
struct um_export {
	uint64_t flags;
	uint64_t address;      /* offset from mach header (regular/thread local), or absolute value */
	uint64_t other;        /* reexport: dylib ordinal; stub+resolver: resolver offset */
	const char *import_name; /* reexport: name in that dylib ("" = same name) */
};
int um_trie_lookup(const uint8_t *trie, size_t len, const char *name, struct um_export *out);
/* enumerate: cb(ctx, name, export) for every terminal; name buffer is temporary */
typedef int (*um_trie_cb)(void *ctx, const char *name, const struct um_export *e);
int um_trie_walk(const uint8_t *trie, size_t len, um_trie_cb cb, void *ctx);

/* ---------- LEB128 ---------- */
int um_uleb(const uint8_t **p, const uint8_t *end, uint64_t *out);
int um_sleb(const uint8_t **p, const uint8_t *end, int64_t *out);

/* ---------- pointer auth helpers ---------- */
static inline uint64_t um_ptrauth_blend(uint64_t addr, uint16_t disc)
{
	return (addr & 0x0000ffffffffffffull) | ((uint64_t)disc << 48);
}

/* ---------- x86_64 / arm64 classic relocation math (pure) ---------- */
/* x86_64 pc-relative 32-bit fixup: new displacement for 'stored' displacement at 'site' (address of the
 * 4-byte field) targeting 'target' with kxld semantics for external relocs (stored = addend). */
int um_x86_pcrel32(int32_t stored, uint64_t site, uint64_t target, int32_t *out);
/* arm64 B/BL imm26 patch; returns -1 if out of +-128MB range */
int um_arm64_branch26(uint32_t insn, uint64_t site, uint64_t target, uint32_t *out);

#endif
