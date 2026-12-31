/*
 * xnu-um host: load Apple kexts out of x86_64 kernel collections (MH_FILESET), P-G5 / P-R1 / P-M8.
 *
 * macOS 26 Intel ships kext code only inside BootKernelExtensions.kc (cache level 0: Apple's kernel plus
 * 203 boot kexts) and SystemKernelExtensions.kc (level 1). Their entries are already linked against Apple's
 * kernel. um_kc_load() takes the requested entries plus their OSBundleLibraries closure and re-binds them
 * to our kernel image by symbol name:
 *   - every entry of one collection keeps its collection-relative layout at one slide S (run = link + S),
 *     inside the kext basement, so kext-to-kext rel32 calls stay valid;
 *   - pointer fixups (DYLD_CHAINED_PTR_X86_64_KERNEL_CACHE): targets in a loaded entry are slid; targets in
 *     Apple's kernel or in a builtin kext (P-B2, e.g. corecrypto) are named from that entry's symtab and
 *     bound to our kernel's symbol of the same name;
 *   - direct `call/jmp rel32` into Apple's kernel (P-R1: boot KC entries have no stubs): a jump island is
 *     laid over Apple's kernel (and builtin kexts') code range at the same slide, with a 5-byte `jmp rel32`
 *     to our function at every Apple symbol start. No instruction decoding, entries' text is not patched;
 *   - unresolved functions go to per-name panic stubs, unresolved data to 0; both are reported.
 * The kernel gets the result as P-M8 prelinked kexts: per entry Load (run) != Source (host bytes), plus
 * _UMPrelinkRegions for the islands and stubs (kernel side: xnu/machine/um/um_kext.cpp).
 * Entries are back to back in a collection, so an entry has no room for a private __LINKEDIT: the header
 * handed over drops its __LINKEDIT segment and linkedit-data commands, with LC_SYMTAB/LC_DYSYMTAB zeroed
 * (OSKext then neither slides a symtab nor jettisons a linkedit).
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#ifndef UM_KC_H
#define UM_KC_H
#include "loader.h"
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

struct um_kc_cfg {
	struct um_image *kernel;       /* our loaded kernel image (names are resolved here) */
	um_alloc_fn alloc;             /* unused: entry bytes and islands are host sources (kext.h um_src_alloc) */
	uint64_t hint;                 /* unused */
	uint64_t run_top;              /* highest run address for the boot KC block (default UM_KC_RUN_TOP) */
	int verbose;
};
#define UM_KC_RUN_TOP 0xffe0000000ull  /* 512 MiB below UM_KIMAGE_BASE: islands reach our text with rel32 */

int um_kc_open(int level, const char *path, char *err, size_t errlen);   /* 0 boot KC, 1 system KC */
int um_kc_has(const char *bundle_id);                                       /* entry with this id in an open KC */
int um_kc_request(const char *bundle_id);                                   /* queue an entry (and its closure) */
/* place, fix up and register (um_kext_append_loaded / um_kext_add_region) every requested entry.
 * Returns the number of entries that failed. */
int um_kc_load(const struct um_kc_cfg *cfg, char *err, size_t errlen);
/* For bundle kexts linked against loaded entries (kext.c): a loaded entry's exported symbol -> run address
 * (1 found); run address in a loaded entry -> its host bytes (NULL if none); exact run address of an entry
 * symbol or an unresolved-import stub -> name (NULL if none). */
int um_kc_sym(const char *bundle_id, const char *name, uint64_t *run);
void *um_kc_run_ptr(uint64_t run, uint64_t len);
const char *um_kc_name_at(uint64_t run);
/* after um_kext_build_info(): free the collections' __PRELINK_INFO trees and unloaded entries' symbol indexes, and
 * drop the page references of the collection file mappings (they stay mapped for crash-report symbol names).
 * um_kc_run_ptr() returns NULL afterwards (entry sources are released with um_kext_release_sources()). */
void um_kc_release(void);
/* C++ ABI check: every Apple kernel vtable (boot KC) against ours, slot by slot by name. filter: substring or
 * NULL. Returns the number of vtables that differ. */
int um_kc_vtable_diff(FILE *f, struct um_image *kernel, const char *filter, int verbose);

#endif
