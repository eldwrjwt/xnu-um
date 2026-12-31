/*
 * xnu-um P-S9 step 1 (P-S8 option A): the slide window, kernel side.
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * UM-COMPONENT: osfmk
 *
 * The host gives the guest a range of guest-physical addresses right after the DAX window (after RAM when DAX is
 * off), backed by the RAM memfd, sparse, RW in the physmap: boot-args um_slide_base / um_slide_size (runtime,
 * PROPOSALS "P-S9 step 1 runtime part"). The SKAS engine maps a window pa into a stub as the memfd at the same
 * offset, so pages that are contiguous in the window become one stub VMA.
 *
 * Each shared_region_pager (osfmk/vm/vm_shared_region_pager.c, xnu/patches/um/vm-shared-region-slide-window.patch)
 * gets a contiguous run [pa0, pa0 + size) of the window when it is created, for the slid mapping it serves. Its VM
 * object is private: data_request slides the page at offset off into the window page pa0 + off and enters it with
 * vm_object_populate_with_private() (no guest RAM page, not on any paging queue), so every task that maps the
 * mapping sees the same window pages in the same order. COW writes to __DATA go to anonymous RAM through the shadow
 * chain as before. The run is freed when the pager is freed (after its object, and so every mapping, is gone).
 *
 * v1 limits: no reclaim of window pages while their run is live (bounded by the slid pages touched; the same pages
 * the RAM copies held). A freed run's host pages are dropped with phys_discard (P-PERF5 (a)) when the host supports
 * it for window pa, else kept until reuse. A pager that gets no run (window full or absent) uses the stock path.
 * Window pages are pv-tracked like DAX pages (um_pmap.c um_pvhead), so pmap_disconnect works at object teardown.
 */
#define VM_UNSAFE_TYPES 1
#include <mach/mach_types.h>
#include <kern/kalloc.h>
#include <kern/locks.h>
#include <kern/startup.h>
#include <vm/vm_page_internal.h>
#include <vm/pmap.h>
#include <pexpert/pexpert.h>
#include <libkern/OSAtomic.h>
#include "../um_private.h"
#include "../um_pmap_core.h"

uint64_t um_slide_base, um_slide_size;
uint32_t um_slide_pn0, um_slide_npn;
struct umpv_head **um_slide_pvdir;                      /* one chunk of UM_SLIDE_CHUNK heads per 2 MiB */
#define UM_SLIDE_CHUNK_SHIFT 9u
#define UM_SLIDE_CHUNK       (1u << UM_SLIDE_CHUNK_SHIFT)

static TUNABLE(uint32_t, um_slide_enable, "um_slide", 1);
static uint64_t *um_slide_map;                          /* allocation bitmap, one bit per page */
static LCK_GRP_DECLARE(um_slide_lck_grp, "um_slide");
static LCK_MTX_DECLARE(um_slide_lock, &um_slide_lck_grp);
static bool um_slide_ready;

/* statistics (machdep.um.slide_*): runs given to pagers, pagers left on the stock path, pages slid into the window,
   pages in use now */
uint64_t um_slide_st_runs, um_slide_st_fallback, um_slide_st_pages, um_slide_st_inuse;
/* P-PERF5 (a): pages of freed runs whose host copies were dropped (phys_discard) / kept (host refused) */
uint64_t um_slide_st_discarded, um_slide_st_kept;

/* called from um_vm_init (early, before kalloc) with the end of the DAX window (or RAM): returns the size for
   physmap_max */
uint64_t um_slide_early_window(uint64_t prev_end);
uint64_t
um_slide_early_window(uint64_t prev_end)
{
	uint64_t b = 0, s = 0;

	if (UM_BEXT_HAS(slide_size) && um_bext->slide_size != 0) {
		b = um_bext->slide_base;        /* P-BI1 */
		s = um_bext->slide_size;
	} else if (!PE_parse_boot_argn("um_slide_base", &b, sizeof(b)) ||
	    !PE_parse_boot_argn("um_slide_size", &s, sizeof(s))) {
		return 0;
	}
	if (b != prev_end || (b | s) & ((2ull << 20) - 1) || s == 0 || atop_64(b + s) > (uint64_t)PPNUM_MAX) {
		return 0;
	}
	um_slide_base = b;
	um_slide_size = s;
	um_slide_pn0 = (uint32_t)atop_64(b);
	um_slide_npn = (uint32_t)atop_64(s);
	return s;
}

bool um_pa_is_slide(uint64_t pa);
bool
um_pa_is_slide(uint64_t pa)
{
	return pa - um_slide_base < um_slide_size && um_slide_size != 0;
}

static void
um_slide_start(void)
{
	if (!um_slide_enable || um_slide_size == 0) {
		printf("xnu-um slide window: off (%s)\n", !um_slide_enable ? "um_slide=0" : "no window");
		return;
	}
	um_slide_map = kalloc_data((um_slide_npn + 63) / 64 * sizeof(uint64_t), Z_WAITOK | Z_ZERO);
	um_slide_pvdir = kalloc_type(struct umpv_head *, (um_slide_npn >> UM_SLIDE_CHUNK_SHIFT) + 1, Z_WAITOK | Z_ZERO);
	if (um_slide_map == NULL || um_slide_pvdir == NULL) {
		printf("xnu-um slide window: off (no memory for its tables)\n");
		return;
	}
	um_slide_ready = true;
	printf("xnu-um slide window: [%#llx, %#llx) %llu MiB\n", um_slide_base, um_slide_base + um_slide_size,
	    um_slide_size >> 20);
}
STARTUP(EARLY_BOOT, STARTUP_RANK_LAST, um_slide_start);

static inline bool
um_slide_bit(uint32_t i)
{
	return (um_slide_map[i >> 6] >> (i & 63)) & 1;
}

static void
um_slide_bits(uint32_t i, uint32_t n, bool set)
{
	for (uint32_t j = i; j < i + n; j++) {
		if (set) {
			um_slide_map[j >> 6] |= 1ull << (j & 63);
		} else {
			um_slide_map[j >> 6] &= ~(1ull << (j & 63));
		}
	}
}

/* pv heads for [pa, pa + size) exist (sleeps) */
static void
um_slide_pv_ensure(uint64_t pa, uint64_t size)
{
	for (uint64_t c = (pa - um_slide_base) >> (PAGE_SHIFT + UM_SLIDE_CHUNK_SHIFT);
	    c <= (pa + size - 1 - um_slide_base) >> (PAGE_SHIFT + UM_SLIDE_CHUNK_SHIFT); c++) {
		if (os_atomic_load(&um_slide_pvdir[c], acquire) != NULL) {
			continue;
		}
		struct umpv_head *h = kalloc_type(struct umpv_head, UM_SLIDE_CHUNK, Z_WAITOK | Z_ZERO | Z_NOFAIL);
		for (uint32_t i = 0; i < UM_SLIDE_CHUNK; i++) {
			h[i].attrs = UMPV_MANAGED | UMPV_REF;   /* not on paging queues: no reference emulation fault */
		}
		if (!os_atomic_cmpxchg(&um_slide_pvdir[c], (struct umpv_head *)NULL, h, release)) {
			kfree_type(struct umpv_head, UM_SLIDE_CHUNK, h);
		}
	}
}

/*
 * A contiguous run of size bytes (page multiple) for one pager, or 0 (no window, or none free: the pager uses the
 * stock path). First fit; pagers are few (14 slid mappings per shared region in the macOS 26 x86_64 cache).
 */
uint64_t um_slide_alloc(uint64_t size);
uint64_t
um_slide_alloc(uint64_t size)
{
	uint32_t n = (uint32_t)atop_64(round_page_64(size)), run = 0, i;
	uint64_t pa = 0;

	if (!um_slide_ready || n == 0 || n > um_slide_npn) {
		os_atomic_inc(&um_slide_st_fallback, relaxed);
		return 0;
	}
	lck_mtx_lock(&um_slide_lock);
	for (i = 0; i < um_slide_npn; i++) {
		if (um_slide_bit(i)) {
			run = 0;
			continue;
		}
		if (++run == n) {
			um_slide_bits(i + 1 - n, n, true);
			pa = um_slide_base + ptoa_64(i + 1 - n);
			break;
		}
	}
	lck_mtx_unlock(&um_slide_lock);
	if (pa == 0) {
		os_atomic_inc(&um_slide_st_fallback, relaxed);
		return 0;
	}
	um_slide_pv_ensure(pa, ptoa_64(n));
	os_atomic_inc(&um_slide_st_runs, relaxed);
	os_atomic_add(&um_slide_st_inuse, (uint64_t)n, relaxed);
	return pa;
}

/* the pager and its object are gone: no page of the run is mapped any more */
void um_slide_free(uint64_t pa, uint64_t size);
void
um_slide_free(uint64_t pa, uint64_t size)
{
	uint32_t n = (uint32_t)atop_64(round_page_64(size));

	if (pa == 0 || !um_pa_is_slide(pa)) {
		return;
	}
	/*
	 * P-PERF5 (a): give the run's host pages back (host: fallocate(PUNCH_HOLE) on the RAM memfd at the window
	 * offset; they read zero afterwards). Nothing maps the run any more, and the next pager slides every page it
	 * serves before entering it, so stale contents are never needed. A host that refuses (older host: -EINVAL /
	 * ENOTSUP for a pa outside RAM) keeps them until reuse, as before.
	 */
	int64_t (*discard)(uint64_t, uint64_t) = um_hostop_v6(phys_discard);
	if (discard != NULL && discard(pa, ptoa_64(n)) == 0) {
		os_atomic_add(&um_slide_st_discarded, (uint64_t)n, relaxed);
	} else {
		os_atomic_add(&um_slide_st_kept, (uint64_t)n, relaxed);
	}
	lck_mtx_lock(&um_slide_lock);
	um_slide_bits((uint32_t)atop_64(pa - um_slide_base), n, false);
	lck_mtx_unlock(&um_slide_lock);
	os_atomic_sub(&um_slide_st_inuse, (uint64_t)n, relaxed);
}

void um_slide_count_page(void);
void
um_slide_count_page(void)
{
	os_atomic_inc(&um_slide_st_pages, relaxed);
}

/*
 * P-PERF5 (b) strict variant: shared slid pages across VMs (opt-in, boot-arg um_slide_fixed=<seed>, which also
 * fixes the slide in bsd/vm/vm_unix.c; hostop slide_share). Trade-off: every VM booted with the same seed and the
 * same dyld cache has the same shared-region slide, so ASLR of the shared cache is the same across those VMs.
 * The host computes the slid runs itself from the cache files, read-only (host/slidegen); the guest only looks
 * them up and never publishes one (slide_share_commit is not used). A pager's run is keyed by sha256 over 63 bytes
 * (um_slide_key.h): the backing cache file's own dyld uuid (header bytes 0x58..0x67, um_slide_uuid.c), the
 * mapping's file offset and size, the slide and the page size. On a hit the host returns a read-only DAX-window
 * range that already holds the slid pages; the pager maps those instead of sliding. On a miss the pager slides
 * into its own window run as without sharing.
 * A hit skips only the slide (STATUS.md, P-PERF5 b strict): each source cache page is still faulted in and checked
 * (vm_page_validate_cs_mapped in um_srp_window_page) exactly as without sharing, a failure is handled the same way,
 * and the private page gets the bits of that check; then the host's slid page is entered instead of a slid copy.
 * Only for mappings that cannot be executable: an executable (or possibly executable) mapping is refused here and
 * always slid in the guest.
 * Everything the host returns is checked: page-aligned, the whole range inside the DAX window (DAX pages are read-only
 * to as_map, and the slid mappings are copy-on-write, so nothing ever writes them).
 */
#include <libkern/crypto/sha2.h>
#include <kern/clock.h>
#include "um_slide_key.h"
extern int um_slide_cache_uuid(void *vp, void *mo, uint8_t uuid[16], uint32_t *why);
extern bool um_pa_is_dax(uint64_t pa);
extern void um_dax_pv_ensure_range(uint64_t pa, uint64_t size);
extern uint64_t um_dax_base, um_dax_size;

static TUNABLE(uint32_t, um_slide_share_seed, "um_slide_fixed", 0);
/* machdep.um.srp_page_ns: pages entered by um_srp_window_page and the time from its start (source fault, check,
   slide or not) to the page entered, [0] / [1] slid in the guest, [2] / [3] host-slid (hit) */
uint64_t um_srp_pg_st[4];
/* machdep.um.srp_src: the source cache pages those pages were made from, [0] / [1] slid: DAX-backed (host page
   cache) / guest RAM, [2] / [3] the same for host-slid (hit) pages; um_srp_fb_st: hit pages the stock check marked
   tainted / nx, redone slid in the guest [0], or entered from the host because no fallback run fit [1] */
uint64_t um_srp_src_st[4], um_srp_fb_st[2];
void um_srp_note_page(bool shared, uint64_t t0, bool src_dax);
void
um_srp_note_page(bool shared, uint64_t t0, bool src_dax)
{
	uint64_t ns;

	absolutetime_to_nanoseconds(mach_absolute_time() - t0, &ns);
	os_atomic_inc(&um_srp_pg_st[shared ? 2 : 0], relaxed);
	os_atomic_add(&um_srp_pg_st[shared ? 3 : 1], ns, relaxed);
	os_atomic_inc(&um_srp_src_st[(shared ? 2 : 0) + (src_dax ? 0 : 1)], relaxed);
}
void um_srp_note_fallback(bool ok);
void
um_srp_note_fallback(bool ok)
{
	os_atomic_inc(&um_srp_fb_st[ok ? 0 : 1], relaxed);
}
/* machdep.um.slide_share: hit, miss (slid here), commit ok, commit failed (both unused since the strict variant:
   lookup only), host answer rejected, no key (cache uuid not readable, or no slide_share host op), exec (the
   mapping may be executable: not looked up) */
uint64_t um_slide_sh_st[7];
/* machdep.um.slide_nokey: the no-key lookups by reason (UM_SLIDE_NOKEY_*, um_slide_key.h) */
uint64_t um_slide_nokey_st[UM_SLIDE_NOKEY_N];

/* sharing is configured: the pager looks up the cache file and asks the host (um_slide_share_lookup) */
bool um_slide_share_on(void);
bool
um_slide_share_on(void)
{
	return um_slide_share_seed != 0 && um_hostop_sz(slide_share) != NULL;
}

static bool
um_slide_share_range_ok(uint64_t pa, uint64_t size)
{
	return (pa & PAGE_MASK) == 0 && size != 0 && um_dax_size != 0 && pa >= um_dax_base &&
	       size <= um_dax_size && pa - um_dax_base <= um_dax_size - size;
}

/*
 * Called at pager creation. vnode: the cache file at the bottom of the backing chain; file_off / size: the
 * mapping's file offset (the pager's backing offset) and size; exec: the mapping may be executable (prot,
 * protection or max_protection, vm_shared_region_slide_mapping si_um_exec). Returns the DAX pa of the host's slid
 * run (hit), else 0 (the caller slides into its own window run).
 */
uint64_t um_slide_share_lookup(void *vnode, void *dax_mo, uint64_t file_off, uint64_t size, uint32_t slide,
    bool exec);
uint64_t
um_slide_share_lookup(void *vnode, void *dax_mo, uint64_t file_off, uint64_t size, uint32_t slide, bool exec)
{
	int64_t (*get)(const uint8_t *, uint64_t, uint64_t *) = um_hostop_sz(slide_share);
	uint8_t uuid[16], in[UM_SLIDE_KEY_IN_LEN], key[32];
	SHA256_CTX c;
	uint64_t pa = 0;
	uint32_t why = UM_SLIDE_NOKEY_OP;
	int64_t r;

	if (um_slide_share_seed == 0) {
		return 0;
	}
	if (exec) {
		/* host-slid pages skip the guest's hash check of the source page: never for executable mappings */
		os_atomic_inc(&um_slide_sh_st[6], relaxed);
		return 0;
	}
	if (get == NULL || um_slide_cache_uuid(vnode, dax_mo, uuid, &why) != 0) {
		os_atomic_inc(&um_slide_sh_st[5], relaxed);
		os_atomic_inc(&um_slide_nokey_st[why < UM_SLIDE_NOKEY_N ? why : UM_SLIDE_NOKEY_VNODE], relaxed);
		return 0;
	}
	um_slide_key_input(in, uuid, file_off, size, slide);
	SHA256_Init(&c);
	SHA256_Update(&c, in, sizeof(in));
	SHA256_Final(key, &c);
	r = get(key, size, &pa);
	if (r == 0 && um_slide_share_range_ok(pa, size)) {
		um_dax_pv_ensure_range(pa, size);
		os_atomic_inc(&um_slide_sh_st[0], relaxed);
		return pa;
	}
	if (r == 0) {
		os_atomic_inc(&um_slide_sh_st[4], relaxed);
		printf("xnu-um slide share: host returned pa %#llx size %#llx outside the DAX window: not used\n", pa, size);
		return 0;
	}
	os_atomic_inc(&um_slide_sh_st[1], relaxed);
	return 0;
}
