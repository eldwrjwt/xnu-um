/*
 * Shader translation for xnu-um-metald: a broker process that runs the AIR -> SPIR-V translator as a separate
 * executable (metal2vulkan, GPL-2.0-or-later OR LGPL-3.0-or-later: never linked, only executed; DESIGN.md section 10).
 *
 * Why a broker: after um_sandbox_lock() metald can neither fork nor exec nor open a file. uxl_start() forks the
 * broker while metald is still single-threaded and unlocked (before the Vulkan device exists). The broker keeps only
 * a SEQPACKET socketpair to metald; it never sees guest memory or the GPU. Its own confinement: no_new_privs and a
 * Landlock domain (inherited by the translator) that allows read+execute of /usr, /lib*, /etc/ld.so.cache and the
 * translator directory, read+write of one private work directory under $TMPDIR (/tmp; the container's /tmp is
 * discarded with it), and nothing else; the user+net+ipc+mount namespaces and RLIMIT_DATA/NOFILE are metald's.
 * Each translation runs with a CPU-time limit and a wall-clock timeout.
 *
 * Translator directory (MTLD CONFIG xlat_dir): metal2vulkan (executable) and profile.json (the Khronos profile the
 * SPIR-V is made for; today metal2vulkan's runtime-floor profile, which metald's device enables, see umtl_vk.c).
 *
 * 0.6 linked functions (MTLLinkedFunctions): a request names each linked function by stage, list and name and the
 * library it is in, by memfd. A library other than the pipeline's own is sent ahead (XL_OP_STAGE) and copied once
 * into the broker's work directory (at most UXL_MAX_LINK_LIBS of them, UXL_LINK_BYTES in all, least recently used
 * replaced); the broker alone writes the translator's --link STAGE:LIST:NAME[=AS]:FILE, FILE its own copy (or the
 * pipeline's library), never a path from metald. The disk cache key names each such library by its SHA-256.
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#ifndef UMTL_XLAT_H
#define UMTL_XLAT_H

#include <stddef.h>
#include <stdint.h>

#define XL_CACHE_MAX (256ull << 20)   /* disk cache bytes per VM */

struct uxl;

/* fork the broker; dir: the translator directory. Call single-threaded, before any thread exists.
   cache_dir: NULL/"" = no disk cache; else an existing directory private to this VM (owned by the caller's uid, no
   group/other access: a cache shared between VMs would be a channel between them), where the broker keeps
   translations across boots. Key: SHA-256 over the translator identity (h11: uxl_xlatid, by content), the device
   profile, the library's SHA-256 and every translator argument; entries (format 2) carry that identity in their
   header and a SHA-256 checksum, and are replaced atomically; at most XL_CACHE_MAX bytes. An entry made by another
   translator (other identity, or format 1 from before h11) is a miss. Only the broker writes it: the translator runs
   in a nested Landlock domain without it. A cache that cannot be used is reported in *why and translation goes on
   without it.
   seed_fd (h10; -1 = none): the launcher's O_RDONLY fd of $XNU_UM_METAL_SEED, a directory of seed packs nobody can
   write, owned by the caller's uid or root. h11: the broker opens only seed-<its own xlatid hex>.m2vpack in it
   (openat, O_RDONLY|O_NOFOLLOW; a regular file nobody can write, owned by this uid or root, its header naming the same
   identity, else the whole pack is refused); no such pack: no seed (logged once, not an error). The pack is read
   after the private cache misses, by pread under a read-only Landlock rule, never written (a seed hit is not copied
   into the private cache); every entry it answers passes its index SHA-256 and the private entry's checks (key,
   identity, header, checksum) or is a miss. The identity is computed once after the broker reported ready (it
   hashes the translator, ~75 ms, overlapping metald's Vulkan init) and logged to stderr with the pack's state; the
   first request waits for it. The broker keeps its own copy of the fd: the caller may close it after uxl_start. */
int  uxl_start(const char *dir, const char *cache_dir, int seed_fd, struct uxl **out, const char **why);
void uxl_stop(struct uxl *x);
/* h11: the translator identity (xlatid) of translator directory dir: SHA-256 over everything that decides a
   translation's bytes: XL entry format and broker version constants, metal2vulkan's and profile.json's bytes, and
   for each tool metal2vulkan runs from the broker's PATH (/usr/bin:/bin: llvm-as and llvm-as-19 for stitched graphs,
   spirv-val) the first one found: its bytes (or "absent"), and for llvm-as the name, size and mtime of the libLLVM
   shared objects next to it (129 MB: by stat, not bytes). Not the directory path: the same translator anywhere has
   the same identity. 0, or -1 (desc says what is unreadable). desc: a short summary (sizes), may be NULL. */
int uxl_xlatid(const char *dir, uint8_t out[32], char *desc, size_t desccap);

/* h11: the seed pack, <seed dir>/seed-<xlatid hex>.m2vpack, immutable (mode 0444), one per translator identity:
   struct uxl_pack_hdr, count struct uxl_pack_ent sorted by key (strictly ascending) at index_off, then the entries,
   each a private cache entry file's bytes (format 2). sum: SHA-256 of the header (sum zeroed) and the index. */
#define UXL_PACK_MAGIC     "M2VPACK1"
#define UXL_PACK_VERSION   1u
#define UXL_CACHE_FORMAT   2u   /* the per-VM cache entry magic is "M2VC000" this (umtl_xlat.c XL_CACHE_MAGIC) */
#define UXL_PACK_MAX_N     65536u
#define UXL_PACK_MAX_BYTES (1ull << 30)
struct uxl_pack_hdr {
	char     magic[8];
	uint32_t version, count;
	uint8_t  xlatid[32];
	uint64_t index_off, file_size;
	uint8_t  sum[32];
};
struct uxl_pack_ent {
	uint8_t  key[32];
	uint64_t off, len;
	uint8_t  sha[32];             /* SHA-256 of the entry's len bytes at off */
};

/* h11 (make seed): write <seed_dir>/seed-<xlatid of xlat_dir>.m2vpack from the format-2 entries of private cache
   `from` whose identity is xlat_dir's (others are counted and skipped). Atomic (an unnamed O_TMPFILE file, written,
   made 0444, fsync'ed, then linked under its name, which never replaces anything) and refused if the pack exists.
   seed_dir is created (0700) if missing and left a-w. >0: entries written (msg: the pack's path and counts);
   negative errno (msg: why), -61 (ENODATA) when no entry matches. */
int uxl_pack_write(const char *xlat_dir, const char *from, const char *seed_dir, char *msg, size_t msgcap);

const char *uxl_info(struct uxl *x);   /* the broker's start report, e.g. "disk cache on" or why it is off */

struct uxl_req {
	int lib_fd;                   /* memfd with the library bytes (sealed by the caller) */
	uint64_t lib_len;
	uint64_t lib_id;              /* changes whenever the bytes do (the broker rewrites its copy then) */
	const char *vfn, *ffn;        /* ffn NULL: vertex only, or vfn a kernel (its module comes back as vert) */
	uint32_t ncolor;
	uint32_t color_fmt[8];        /* MTLPixelFormat, 0 = none */
	uint32_t depth_fmt, stencil_fmt;
	const char *vertex_desc_json; /* NULL: none */
	const char *consts;           /* nconsts NUL-terminated "ID:TYPE:VALUE" (--constant), back to back */
	uint32_t nconsts;             /* <= UXL_MAX_CONSTS */
	/* 0.6: linked functions */
	const struct uxl_link *links; /* nlinks <= UXL_MAX_LINKS */
	uint32_t nlinks;
	const char *link_opts;        /* nlink_opts NUL-terminated strings, (option, value) pairs: "--link-constant"
	                                 "NAME[=AS]:ID:TYPE:VALUE" or "--link-specialized" "NAME[=AS]" */
	uint32_t nlink_opts;          /* strings; nlinks + nlink_opts / 2 <= UXL_MAX_LINK_ARGS */
	int stitched;                 /* 0.7: the library is an xnu-um stitch spec and vfn its graph (--stitched; the
	                                 node functions are links) */
};
#define UXL_MAX_CONSTS 512u   /* 2 x UMTL_MAX_FCONST: a render pipeline's vertex and fragment functions */
struct uxl_link {
	const char *what;             /* "STAGE:LIST:NAME[=AS]": STAGE kernel|vertex|fragment, LIST functions|private; no
	                                 ':' in NAME or AS */
	int lib_fd;                   /* the library it is in, as uxl_req's: lib_id == uxl_req.lib_id is the pipeline's */
	uint64_t lib_len, lib_id;
};
#define UXL_MAX_LINKS     64u
#define UXL_MAX_LINK_LIBS 8u              /* other libraries one translation links from */
#define UXL_LINK_BYTES    (128ull << 20)  /* their bytes; also the broker's staged copies in all */
#define UXL_MAX_LINK_ARGS 512u

struct uxl_out {
	uint8_t *vert, *frag;         /* SPIR-V (frag NULL without a fragment stage) */
	uint32_t vert_len, frag_len;
	char *meta;                   /* the pipeline description (NUL terminated JSON) */
	uint32_t meta_len;
	uint64_t ns;                  /* wall time of the translation */
	uint32_t disk_hit;            /* answered from disk (the translator did not run): 1 the private cache, 2 the seed
	                                 pack */
	char msg[224];                /* refusal / failure text */
};

/* 0: translated. -45 (ENOTSUP): the translator refused (msg). -5 (EIO): the broker is gone or misbehaved.
   Thread-safe (one request at a time; metald's pipeline worker is the only caller once it runs). */
int  uxl_translate(struct uxl *x, const struct uxl_req *r, struct uxl_out *o);
void uxl_sha256(const void *p, size_t n, uint8_t out[32]);   /* SHA-256 of a buffer (h15: shared pipeline keys) */
void uxl_out_free(struct uxl_out *o);

/* With the private disk cache only (else no-ops / -2; uxl_prepare: or with a seed): */
int  uxl_cache_on(struct uxl *x);
/* hash a library ahead of its first pipeline (the cache key needs its SHA-256: ~2 ms per MB here) */
int  uxl_prepare(struct uxl *x, int lib_fd, uint64_t lib_len, uint64_t lib_id);
/* named blobs next to the translations (name: [a-z0-9-]{1,96}; <= 64 MiB): the engine's driver cache data.
   get: 0 and a malloc'ed copy, -2 none, -22 corrupt (the caller starts empty) */
int  uxl_blob_get(struct uxl *x, const char *name, uint8_t **data, uint64_t *len);
int  uxl_blob_put(struct uxl *x, const char *name, const void *data, uint64_t len);

/* the device's depth/stencil formats (VkFormat, VkFormatFeatureFlags of optimal tiling), at most 16, once, before the
   first library: the broker adds the ones it knows to the floor profile the translator runs with (a pipeline with a
   depth or stencil attachment needs its format there), and the disk cache identity follows. 0 (msg: what it did),
   -22 refused (floor profile kept), -5 broker gone. */
int  uxl_device_formats(struct uxl *x, const uint32_t *vkfmt, const uint32_t *features, uint32_t n, char *msg,
                        size_t msgcap);

/* Metal enumerator names (without the MTLPixelFormat/MTLVertexFormat prefix), NULL if unknown */
const char *uxl_pixel_format_name(uint32_t mtl);
const char *uxl_vertex_format_name(uint32_t mtl);

#endif
