/*
 * xnu-um host Mach-O loader: maps an x86_64 / arm64 / arm64e Mach-O image (MH_EXECUTE, MH_DYLIB,
 * MH_BUNDLE, MH_KEXT_BUNDLE, MH_FILESET) into this Linux process at a chosen slide, applies all
 * fixups and binds against host symbols and previously loaded images.
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#ifndef UM_LOADER_H
#define UM_LOADER_H
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#define UM_MAX_SEGS 4096   /* segments per header (x86_64 kernel collections list every entry's at top level) */
#define UM_MAX_DYLIBS 256

struct um_seg {
	char name[17];
	uint64_t vmaddr, vmsize, fileoff, filesize;
	uint32_t initprot, maxprot;
	uint32_t nsects;
	const void *cmd;           /* segment_command_64 in the file */
};

struct um_fileset_entry {
	const char *id;            /* e.g. "com.apple.kernel" */
	uint64_t vmaddr, fileoff;
	struct um_image *img;      /* sub-image (headers inside the fileset file) */
};

struct um_image {
	/* file */
	const char *path;
	const char *file_path;     /* the file actually mapped (um_image_open: a cache snapshot, else path); NULL for memory images */
	const uint8_t *file;       /* whole file (slice) */
	size_t file_size;
	const uint8_t *mh;         /* mach header inside 'file' */
	uint32_t cputype, cpusubtype, filetype, flags;
	int arm64e;
	/* layout */
	struct um_seg *segs;       /* [nsegs], heap (grown while parsing) */
	uint32_t nsegs;
	uint64_t vmlo, vmhi;       /* mapped vm range (unslid), excluding __PAGEZERO */
	uint64_t mh_vmaddr;        /* unslid vmaddr of the mach header */
	/* load commands */
	const char *install_name;
	const char *dylibs[UM_MAX_DYLIBS];
	uint32_t ndylibs;
	const uint8_t *symtab; uint32_t nsyms; const char *strtab; uint32_t strsize;
	const void *dysymtab;
	const void *dyld_info;
	const uint8_t *exports_trie; uint32_t exports_trie_size;
	const uint8_t *chained; uint32_t chained_size;
	struct um_fileset_entry *fileset; uint32_t nfileset;
	uint8_t uuid[16];
	int has_uuid;
	/* runtime */
	uint8_t *base;             /* runtime address of vmlo */
	uint64_t slide;            /* runtime = vmaddr + slide (the run address the image is linked for) */
	int64_t run_delta;         /* run address - host address of the same byte (0: runs where it is mapped;
	                              nonzero: um_load_opts.run_base, the kernel copies it there at boot, P-M8) */
	uint64_t pa;               /* physical address of 'base' if physmem-backed, else 0 */
	/* um_load_opts.share_file: page runs now mapped privately from the image file (host page cache, shared by
	   every process mapping the same file) instead of the allocation; host address, length, file offset */
	struct um_file_run { uint8_t *va; uint64_t len, fileoff; } *frun; unsigned nfrun;
	uint64_t map_size;
	uint8_t *island; uint64_t island_size, island_used; /* x86_64/arm64 branch stubs + GOT slots */
	int loaded;
	struct um_image *parent;   /* fileset sub-images */
	struct um_image *next;     /* global registry */
	/* symbol hash (built lazily from symtab) */
	uint32_t *hash; uint32_t hash_size;
	void *addr_index; uint32_t naddr_index; /* um_sym_at() */
	uint64_t nfixups;          /* statistics */
};

/* host symbols that images may bind to (Mach-O names, with the leading '_') */
struct um_hostsym { const char *name; uint64_t addr; };

/* memory provider: returns writable memory of 'size' bytes (aligned to 'align') for the image,
 * optionally near 'hint'. On success sets *pa (0 if not physmem). */
typedef void *(*um_alloc_fn)(void *ctx, uint64_t size, uint64_t align, void *hint, uint64_t *pa);

enum um_pac_mode {
	UM_PAC_AUTO = 0,  /* sign with process keys if PAC is enabled in this process, else raw */
	UM_PAC_RAW  = 1,  /* write auth pointers unsigned (process has PAC keys disabled) */
	UM_PAC_SIGN = 2,  /* always sign (arm64 hosts only) */
};

struct um_load_opts {
	um_alloc_fn alloc; void *alloc_ctx; /* NULL = anonymous private memory */
	void *hint;                /* preferred base (e.g. near the kernel for x86_64 kexts) */
	int run_initializers;      /* run __mod_init_func / __init_offsets (never for the kernel) */
	int allow_undefined;       /* bind missing non-weak symbols to 0 instead of failing */
	int slide_load_commands;   /* like iBoot: rewrite segment/section vmaddrs in the in-memory header */
	int no_protect;            /* keep everything RW (debug) */
	int booter_rwx;            /* booter semantics: every segment except __LINKEDIT RWX (the kernel patches
	                              its own text at boot, e.g. static_if, and locks it down itself later) */
	int verbose;
	enum um_pac_mode pac;
	int share_file;            /* after fixups, map every page of a read-only segment (no VM_PROT_WRITE in
	                              initprot) that equals the file's bytes privately from the file (thin files;
	                              see um_image.frun). Clean pages are then shared through the page cache. */
	uint64_t run_base;         /* nonzero: link the image so that vmlo runs at run_base while its bytes stay at
	                              the host placement (kexts for the kext basement, P-M8). Initializers never run. */
	/* kext linking (kext.c). Used only for MH_KEXT_BUNDLE external relocations when set:
	 * kext_resolve   symbol lookup in the kext's dependency closure; 1 = found (replaces the flat lookup)
	 * reloc_override vtable patching: replacement symbol name for the external relocation at vmaddr, or NULL;
	 *                the name is looked up among the kext's own defined symbols first, then via kext_resolve
	 * missing        value to bind for an unresolved non-weak import (e.g. a trap stub); the load then
	 *                does not fail on unresolved imports */
	int (*kext_resolve)(void *ctx, const char *name, uint64_t *addr);
	const char *(*reloc_override)(void *ctx, uint64_t vmaddr);
	uint64_t (*missing)(void *ctx, struct um_image *im, const char *name, int is_branch);
	void *kext_ctx;
};

/* open + parse (no mapping). arch: required cputype, 0 = host arch, UM_ARCH_ANY = whatever the file is. */
#define UM_ARCH_ANY 0xffffffffu
struct um_image *um_image_open(const char *path, uint32_t arch, char *err, size_t errlen);
struct um_image *um_image_open_mem(const void *buf, size_t len, const char *name, uint32_t arch,
                                   char *err, size_t errlen);
/* map + fixups + protections + register in the global image list */
int um_image_load(struct um_image *img, const struct um_load_opts *o, char *err, size_t errlen);
/* image snapshot cache (loader/imgcache.c). With a dir set, um_image_open() maps a read-only snapshot of the file
   (<dir>/<name>-<dev>-<ino>-<mtime>-<size>, reflinked once, mode 0444) instead of the file itself, so replacing or
   rewriting the original cannot SIGBUS running VMs, and VMs on the same file version share one page-cache copy. */
int um_image_set_cache_dir(const char *dir);         /* NULL or "" = off; creates dir; -1 if it cannot */
const char *um_image_cache_dir(void);
int um_image_snapshot(const char *path, char *out, size_t outlen);   /* 0: out = snapshot path, locked shared */
/* unlink unlocked entries unused > max_age_s, then oldest unlocked ones while the dir is over cap_bytes; -> count */
int um_image_cache_evict(const char *dir, uint64_t cap_bytes, uint64_t max_age_s);
/* file-backed host ranges (append-only, async-signal-safe lookup): the fault handler names the file of a SIGBUS */
void um_filemap_add(const void *p, uint64_t len, const char *path);
const char *um_filemap_find(uint64_t addr);
/* only for um_image_open() images (never um_image_open_mem() buffers): drop this process's page references to the
   file mapping (MAP_PRIVATE, read-only); it stays mapped and refaults from the page cache for later symbol lookups */
void um_image_file_dontneed(struct um_image *img);
/* symbol lookup in one image (exports trie, then symtab) -> runtime address; 0 if not found */
uint64_t um_image_sym(struct um_image *img, const char *name);
/* locally defined (N_SECT) symbol of an image by name -> unslid vmaddr; 0 if none (linear scan) */
uint64_t um_image_local_def(struct um_image *img, const char *name);
/* exact (run) address -> symbol name in any loaded image (NULL if no symbol starts exactly there) */
const char *um_sym_at(uint64_t addr);
/* run address -> host bytes of a loaded image (identity for images that run where they are mapped); NULL if none */
void *um_run_ptr(uint64_t run, uint64_t len);
/* global: all loaded images in load order, then host symbols */
uint64_t um_sym_lookup(const char *name);
struct um_image *um_images(void);
void um_loader_add_hostsyms(const struct um_hostsym *tab, size_t n);
/* run address -> image containing it (for crash reports); NULL if none */
struct um_image *um_image_for_addr(uint64_t addr);
/* nearest preceding symbol for addr in img; returns name or NULL, *off = addr - sym */
const char *um_image_addr_to_sym(struct um_image *img, uint64_t addr, uint64_t *off);

/* executable ranges of all loaded images (used by the runtime IRQ path) */
int um_addr_in_image_text(uint64_t addr);

/* pointer signing (arm64e). Exposed for tests. */
uint64_t um_pac_sign(uint64_t value, uint64_t loc, unsigned key, int addr_div, uint16_t diversity,
                     enum um_pac_mode mode);
int um_pac_process_enabled(void);   /* 1 if PAC instructions sign in this process */
uint64_t um_pac_strip(uint64_t p);  /* xpaci: drop a signature (identity on x86_64 / raw pointers) */

/* memory accounting (memacct.c): register a host range under a category; report resident pages per category
 * (pagemap + mincore), the guest-RAM memfd's allocation (memfd >= 0) and /proc/self/status totals */
void um_memacct_add(const char *cat, const char *name, const void *p, uint64_t len);
void um_memacct_report(FILE *f, int per_range, int memfd, const char *when);

/* dump helpers (umld-inspect) */
const char *um_filetype_name(uint32_t ft);

#endif
