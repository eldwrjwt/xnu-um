/*
 * xnu-um host: kxld-style linking of unlinked kext bundles (MH_KEXT_BUNDLE with relocations) against the
 * loaded kernel image and previously linked kexts, in OSBundleLibraries dependency order.
 *
 *   um_kext_add_dir()   index every *.kext under a directory (recursively through Contents/PlugIns)
 *   um_kext_request()   ask for a kext: a .kext bundle path, a Mach-O path, or a bundle id from the index
 *   um_kext_link_all()  link every requested kext plus its dependency closure, dependencies first
 *   um_kext_report()    per-kext unresolved imports, grouped by owning subsystem
 *   um_kext_build_info() the struct um_kext_info table for the kernel side (xnu/machine/um um_kext.cpp)
 *
 * Symbol resolution for a kext (kxld semantics, host-side):
 *   1. the kext's own definitions (relocations already encode those),
 *   2. the transitive OSBundleLibraries closure of linked kexts, in load order,
 *   3. the kernel image's exported symbols. Bundle ids provided by the kernel (com.apple.kpi.*,
 *      com.apple.kernel*, com.apple.kec.corecrypto, com.apple.kec.pthread, plus um_kext_builtin()) are
 *      not loaded; if their symbol-set binary is in an indexed directory its N_INDR aliases are applied
 *      and its symbol list is used to name the owning KPI of an unresolved import.
 * C++: before relocation, every class with a super-metaclass pointer (__ZN<cls>10superClassE) gets its
 * vtable (__ZTV<cls>) and metaclass vtable (__ZTVN<cls>9MetaClassE) patched against the parent's
 * (resp. __ZTV11OSMetaClass), following libkern/kxld/kxld_vtable.c kxld_vtable_patch(): inherited
 * slots whose symbol name differs from the parent's slot are re-pointed at the parent's slot symbol.
 * Unresolved imports do not fail the link: branches bind to a per-symbol trap stub that names the
 * symbol when called, C++ function references likewise, everything else binds to 0.
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#ifndef UM_KEXT_H
#define UM_KEXT_H
#include <stdint.h>
#include <stdio.h>
#include "loader.h"

struct um_pl;

struct um_kext_missing { char *name; const char *owner; uint64_t stub; struct um_kext_missing *next; };
struct um_kext_override { uint64_t vm; char *name; };
/* P-G9: a parent vtable slot (name, raw run address); a name nothing exports binds to its slot's address */
struct um_kext_slotbind { char *name; uint64_t addr; int used; };

struct um_kext {
	char *id, *version, *bundle_path, *exe_path, *prelink_path;
	char *plist_text; size_t plist_len;
	struct um_pl *plist;
	char **deps; unsigned ndeps;         /* OSBundleLibraries ids */
	int builtin;                         /* provided by the kernel image (not loaded) */
	int requested;
	int state;                           /* 0 known, 1 linking, 2 linked, 3 codeless, -1 failed */
	char err[600];
	struct um_image *img;
	uint64_t kmod_info, start, stop;     /* runtime addresses */
	struct um_kext **closure; unsigned nclosure; /* linked dependency kexts (transitive), load order */
	struct um_kext_missing *missing; unsigned nmissing;
	struct um_kext_override *ov; unsigned nov, ovcap;
	unsigned nvtables, nvt_patched, nvt_errors;
	struct um_kext_slotbind *sb; unsigned nsb, sbcap; /* P-G9 parent slots (sorted by name; only while linking) */
	unsigned nslotbound;                 /* P-G9: names bound by a parent vtable slot's address */
	char **aliases; unsigned naliases;   /* symbol sets: pairs name, target */
	char **setsyms; unsigned nsetsyms;   /* symbol sets: sorted exported names */
	/* KC fileset entries (kc.c, P-G5/P-R1/P-M8) and bundles linked for the basement: bytes at src, run at run_mh */
	int kc;                              /* 0 bundle kext, 1 boot KC entry, 2 system KC entry */
	uint64_t run_mh, src, size;          /* run address of the header, host placement, bytes */
	unsigned nfix, nrebound, nisland;    /* statistics: pointer fixups, rebound by name, island thunks used */
	unsigned order;                      /* load order index */
	struct um_kext *next;                /* registry */
	struct um_kext *lnext;               /* load order */
};

struct um_kext_cfg {
	struct um_image *kernel;
	struct um_load_opts base;            /* alloc, pac, verbose, ... (hint is managed here) */
	void *hint;                          /* first kext placement hint (x86_64: just above the kernel) */
	uint64_t run_base;                   /* nonzero: bundles are linked to run in the kext basement from here up
	                                        (bytes stay at the host placement, P-M7/P-M8); um_kext_run_base_for() */
	int verbose;
};

int um_kext_add_dir(const char *dir, char *err, size_t errlen);
void um_kext_builtin(const char *id);
struct um_kext *um_kext_request(const char *path_or_id, char *err, size_t errlen);
/* returns the number of kexts that failed (0 = all linked); err gets the first failure */
int um_kext_link_all(const struct um_kext_cfg *cfg, char *err, size_t errlen);
struct um_kext *um_kext_first(void);    /* load order */
/* bundle kexts linked against KC entries: queue (um_kc_request) every OSBundleLibraries id of a requested bundle
 * that is not builtin and not an indexed bundle but is in an open KC; call before um_kc_load(), then link the
 * bundles after it. Returns the number queued. */
int um_kext_request_kc_deps(void);
/* run base for bundles under this kernel: UM_KC_RUN_TOP for kernels with the P-M7 prelink path (um_kext.cpp), else 0 */
uint64_t um_kext_run_base_for(struct um_image *kernel);
void um_kext_report(FILE *f, int verbose);
/* builds the P-K1 table with alloc (kernel-visible memory; NULL: a host source, um_src_alloc); returns its address (0 on failure) */
uint64_t um_kext_build_info(um_alloc_fn alloc, void *ctx, void *hint);
/* used by kc.c */
int um_kext_is_builtin(const char *id);
int um_kext_builtins_from_kernel(struct um_image *kernel); /* the image's own um_builtin_kexts[] table; count or -1 */
int um_kext_builtin_file(const char *json_path);    /* ids from xnu/config/builtin-kexts.json (P-B2); count or -1 */
struct um_kext *um_kext_find(const char *id);
void um_kext_append_loaded(struct um_kext *k);      /* registry + load order */
void um_kext_note_missing(struct um_kext *k, const char *name, uint64_t stub);
/* _UMPrelinkRegions (P-M8): page-aligned, kext_alloc'd at load by the kernel, filled from src; prot = VM_PROT_* */
int um_kext_add_region(uint64_t load, uint64_t src, uint64_t size, uint32_t prot);
/*
 * Host sources: bytes the kernel only copies at boot (the P-K1 table, KC entry bytes, _UMPrelinkRegions sources,
 * bundles linked for the kext basement). They live in anonymous or file-backed host memory, never in guest RAM, and
 * um_kext_release_sources() drops them once the kernel has copied them (main.c: on the first as_create hostop;
 * the kernel copies them in readPrelinkedExtensions, before any user address space exists).
 */
void *um_src_alloc(uint64_t size);                  /* zeroed anonymous pages (page-rounded), registered; NULL on failure */
void um_src_add(void *p, uint64_t size);            /* register a range mapped elsewhere (page-aligned) */
uint64_t um_kext_release_sources(void);             /* bytes released (now PROT_NONE reservations); once */
/* the trap that unresolved-import stubs jump to */
void um_kext_unresolved_call(const char *name) __attribute__((noreturn));

/* P-K1 table layout (host side of the proposal; the kernel side mirrors it) */
#define UM_KEXT_INFO_MAGIC 0x314b4d55u   /* "UMK1" */
struct um_kext_info_hdr {
	uint32_t magic, version;          /* UM_KEXT_INFO_MAGIC, 1 */
	uint32_t count, entry_size;       /* entries follow the header */
	uint64_t prelink_xml, prelink_len;/* <dict><key>_PrelinkInfoDictionary</key><array>...</array></dict> */
};
struct um_kext_info {
	uint64_t mh;                      /* runtime mach header (load commands carry final addresses), 0 = codeless */
	uint64_t size;                    /* bytes mapped from mh (segments + relocation island) */
	uint64_t kmod_info;               /* runtime &kmod_info (0 if none) */
	uint64_t start, stop;             /* kmod_info->start / ->stop (runtime, 0 if none) */
	uint64_t bundle_id, version;      /* const char * */
	uint64_t plist, plist_len;        /* this kext's Info.plist <dict> with _Prelink* keys added */
	uint64_t deps;                    /* const uint32_t[ndeps]: indices of direct dependencies in this table */
	uint32_t ndeps, nunresolved;      /* nunresolved > 0: some imports are bound to trap stubs / 0 */
	uint32_t flags, reserved;         /* flags bit 0: link failed (mh == 0); bit 1: mh = host source, run address in plist
	                                     (KC entries and bundles linked for the kext basement) */
};

#endif
