/*
 * xnu-um x86_64: free-page reporting. Hands the host copies of free guest pages back to the host, so that memory a VM
 * touched once and freed (a finished build, a closed app) stops counting against the host / container.
 *
 * Boot-arg um_free_report=<seconds> [default 5; 0 = off]. On by default: with it the guest RAM memfd and the peak of the
 * host's memory are clearly smaller.
 * Needs the hostops v6 op phys_discard (absent: off).
 * Nothing is marked at EARLY_BOOT: a page written and freed before then would keep its old data under the mark. The
 * first sweep, um_free_report_first seconds after start [30], punches what is free by then.
 * Every <seconds>, while vm_page_free_count stays above vm_page_free_target + chunk, a kernel thread walks vm_pages[]
 * in physical order from where the last sweep stopped (one full pass at most per sweep) and
 *   1. takes free pages that are not yet marked off the free queue (vm_page_free_queue_remove under the free-queue
 *      lock, the way vm_page_find_contiguous steals free pages), up to um_free_report_chunk (default 512) at a time,
 *   2. marks them UMPV_DISCARDED (um_pmap_discard_mark),
 *   3. calls phys_discard(pa, len) once per physically contiguous run (host: fallocate(PUNCH_HOLE) on the guest RAM
 *      memfd; the pages read as zero afterwards),
 *   4. releases them with VMP_RELEASE_SKIP_FREE_CHECK, so the mark survives the release.
 * Walking the array (instead of vm_page_grab) matters on x86_64: vm_page_queue_enter_clump puts a released page back
 * next to its free neighbours and promotes full clumps to the head of the queue, so grab/release would hand the
 * same, already reported pages back every time.
 * um_freerep_now (um_hosted_room.c: the host is short of memory, and pages were freed for it) makes the next sweep come
 * at once. um_freerep_urgent (the last resort: less than its margin is left at the host, and free pages still have
 * their host copy) does so too, and that sweep takes the largest chunks and does not pause between them, so free
 * pages go back as fast as the host can punch.
 * um_freerep_pages counts only pages whose host copy really went, and grows with each chunk.
 * um_freerep_there estimates without a scan how many free pages still have their host copy: the free pages less the
 * marked ones, which are all marked pages (um_pmap_marked_count) less those in use. A page keeps its mark while in use,
 * so after the first sweep those are most of what XNU has handed out; each full sweep sets their number (fr_used)
 * right. Marked pages taken since make the estimate too low, marked pages in use freed since make it too high, until
 * the next full sweep. It is 0 while the sweeper would not run (XNU itself low on free pages).
 * A page freed later goes through pmap_recycle_page, which clears the mark, so a later sweep reports it again.
 * Free pages carry no data XNU relies on (grabbers zero-fill when they need zeroes), so dropping their host copy is
 * always safe. The host re-creates a zero page at the first touch.
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * UM-COMPONENT: osfmk
 */
#include <mach/mach_types.h>
#include <mach/vm_param.h>
#include <kern/startup.h>
#include <kern/thread.h>
#include <kern/sched.h>
#include <kern/sched_prim.h>
#include <kern/clock.h>
#include <vm/pmap.h>
#include <vm/vm_page.h>
#include <vm/vm_page_internal.h>
#include <pexpert/pexpert.h>
#include "um_private.h"

bool um_pmap_discard_mark(ppnum_t pn);                     /* <arch>/um_pmap.c */
bool um_pmap_discarded(ppnum_t pn);
uint64_t um_pmap_marked_count(void);

#define FR_CHUNK_MAX    2048u

typedef int64_t (*fr_discard_fn)(uint64_t pa, uint64_t size);

static uint32_t       fr_secs = 5, fr_first = 30, fr_chunk = 512, fr_verbose = 0;
static fr_discard_fn  fr_discard;
static vm_page_t      fr_held[FR_CHUNK_MAX];
static ppnum_t        fr_pn[FR_CHUNK_MAX];

/* statistics (one writer: the sweeper thread) */
uint64_t um_freerep_sweeps, um_freerep_grabbed, um_freerep_pages, um_freerep_runs, um_freerep_errors, um_freerep_ns;
/* machdep.um.freerep (um_sysctl.c): active (sweeper running), most pages held off the free queue at once, wakeups skipped because free <= target + chunk */
uint32_t um_freerep_active;
uint64_t um_freerep_held_max, um_freerep_skipped_floor;
uint32_t um_freerep_secs(void);
uint32_t um_freerep_chunk(void);
uint32_t um_freerep_secs(void) { return fr_secs; }
uint32_t um_freerep_chunk(void) { return fr_chunk; }

static void
fr_sort(ppnum_t *a, uint32_t n)
{
	/* shell sort: n <= FR_CHUNK_MAX, no allocation */
	for (uint32_t gap = n / 2; gap > 0; gap /= 2) {
		for (uint32_t i = gap; i < n; i++) {
			ppnum_t v = a[i];
			uint32_t j = i;
			while (j >= gap && a[j - gap] > v) {
				a[j] = a[j - gap];
				j -= gap;
			}
			a[j] = v;
		}
	}
}

static int64_t fr_used;        /* marked pages in use at the end of the last full sweep (one writer: the sweeper) */

int64_t um_freerep_there(void);
int64_t
um_freerep_there(void)
{
	if (vm_page_free_count <= vm_page_free_target + FR_CHUNK_MAX) {
		return 0;               /* no sweep runs (fr_thread, fr_sweep): nothing would come back */
	}
	return (int64_t)vm_page_free_count - (int64_t)um_pmap_marked_count() + os_atomic_load(&fr_used, relaxed);
}

static uint32_t fr_want;       /* a sweep at once */
static uint32_t fr_urgent;     /* that sweep without pauses, in chunks of FR_CHUNK_MAX */
void um_freerep_now(void);
void um_freerep_urgent(void);

void
um_freerep_now(void)
{
	os_atomic_store(&fr_want, 1, release);
	thread_wakeup((event_t)&fr_secs);
}

void
um_freerep_urgent(void)
{
	os_atomic_store(&fr_urgent, 1, relaxed);
	um_freerep_now();
}

static uint32_t fr_cursor;     /* next vm_pages[] index to look at */

/* report and release fr_held[0..n) (taken in ascending vm_pages[] order, so runs are already sorted); returns the pages
   whose host copy went */
static uint32_t
fr_flush(uint32_t n)
{
	uint32_t k = 0, gone = 0;

	for (uint32_t i = 0; i < n; i++) {
		ppnum_t pn = VM_PAGE_GET_PHYS_PAGE(fr_held[i]);
		if (um_pmap_discard_mark(pn)) {
			fr_pn[k++] = pn;
		}
	}
	fr_sort(fr_pn, k);      /* already sorted except across the wrap-around of the cursor */
	for (uint32_t i = 0; i < k;) {
		uint32_t j = i + 1;
		while (j < k && fr_pn[j] == fr_pn[j - 1] + 1) {
			j++;
		}
		if (fr_discard(ptoa_64(fr_pn[i]), ptoa_64((uint64_t)(j - i))) != 0) {
			um_freerep_errors++;
			for (uint32_t x = i; x < j; x++) {
				pmap_recycle_page(fr_pn[x]);    /* still holds its old contents: the next owner must zero it */
			}
		} else {
			gone += j - i;
		}
		um_freerep_runs++;
		i = j;
	}
	for (uint32_t i = 0; i < n; i++) {
		vm_page_release(fr_held[i], VMP_RELEASE_SKIP_FREE_CHECK);
	}
	return gone;
}

static void
fr_sweep(void)
{
	uint64_t t0 = mach_absolute_time(), ns;
	uint32_t count = vm_pages_count, scanned = 0, taken = 0, total = 0, kept = 0, n = 0;
	uint32_t runs0 = (uint32_t)um_freerep_runs, k;
	bool urgent = os_atomic_xchg(&fr_urgent, 0, relaxed) != 0;
	uint32_t chunk = urgent ? FR_CHUNK_MAX : fr_chunk;

	if (count == 0) {
		return;
	}
	while (scanned < count && vm_page_free_count > vm_page_free_target + chunk) {
		/* hold the free-queue lock (a spin lock) for at most 4096 entries */
		vm_free_page_lock_spin();
		for (uint32_t lim = scanned + 4096; scanned < count && scanned < lim && n < chunk; scanned++) {
			uint32_t i = fr_cursor;
			fr_cursor = i + 1 < count ? i + 1 : 0;
			vm_page_t m = vm_page_get(i);
			if (m->vmp_q_state != VM_PAGE_ON_FREE_Q || m->vmp_lopage) {
				continue;
			}
			ppnum_t pn = VM_PAGE_GET_PHYS_PAGE(m);
			if (um_pmap_discarded(pn)) {
				kept++;         /* free and marked already */
				continue;
			}
			vm_page_free_queue_remove(VM_MEMORY_CLASS_REGULAR, m, pn, VM_PAGE_NOT_ON_Q);
			VM_PAGE_ZERO_PAGEQ_ENTRY(m);
			fr_held[n++] = m;
		}
		vm_free_page_unlock();
		if (n == chunk || (n != 0 && scanned >= count)) {
			if (n > um_freerep_held_max) {
				um_freerep_held_max = n;
			}
			taken += n;
			k = fr_flush(n);
			total += k;
			os_atomic_add(&um_freerep_pages, (uint64_t)k, relaxed);        /* as it goes */
			n = 0;
			if (!urgent && os_atomic_xchg(&fr_urgent, 0, relaxed) != 0) {
				urgent = true;          /* asked for during this sweep: the rest of it goes fast */
				chunk = FR_CHUNK_MAX;
			}
			if (!urgent) {
				/* let others run between chunks: a host call can take a few hundred microseconds */
				assert_wait_timeout((event_t)&fr_chunk, THREAD_UNINT, 1, NSEC_PER_MSEC);
				thread_block(THREAD_CONTINUE_NULL);
			}
		}
	}
	if (n != 0) {
		if (n > um_freerep_held_max) {
			um_freerep_held_max = n;
		}
		taken += n;
		k = fr_flush(n);
		total += k;
		os_atomic_add(&um_freerep_pages, (uint64_t)k, relaxed);
	}
	if (scanned >= count) {
		/* every marked page that is not free now, whatever freed or took pages while the sweep ran */
		os_atomic_store(&fr_used, (int64_t)um_pmap_marked_count() - (int64_t)kept - (int64_t)total, relaxed);
	}
	absolutetime_to_nanoseconds(mach_absolute_time() - t0, &ns);
	um_freerep_sweeps++;
	um_freerep_grabbed += taken;
	um_freerep_ns += ns;
	if (fr_verbose && total != 0) {
		printf("xnu-um freerep: sweep %llu%s: %u pages reported in %u runs (%u of %u entries scanned), %llu us;"
		    " total %llu MiB, %llu errors\n", (unsigned long long)um_freerep_sweeps, urgent ? " (urgent)" : "",
		    total, (uint32_t)um_freerep_runs - runs0, scanned, count, (unsigned long long)(ns / 1000),
		    (unsigned long long)(ptoa_64(um_freerep_pages) >> 20), (unsigned long long)um_freerep_errors);
	}
}

__attribute__((noreturn))
static void
fr_thread(__unused void *param, __unused wait_result_t wr)
{
	if (fr_first > fr_secs) {
		assert_wait_timeout((event_t)&fr_first, THREAD_UNINT, fr_first - fr_secs, NSEC_PER_SEC);
		thread_block(THREAD_CONTINUE_NULL);
	}
	for (;;) {
		assert_wait_timeout((event_t)&fr_secs, THREAD_UNINT, fr_secs, NSEC_PER_SEC);
		if (os_atomic_load(&fr_want, acquire) != 0) {   /* asked for during the last sweep */
			clear_wait(current_thread(), THREAD_AWAKENED);
		}
		thread_block(THREAD_CONTINUE_NULL);
		os_atomic_store(&fr_want, 0, relaxed);          /* this sweep does it */
		if (vm_page_free_count > vm_page_free_target + (os_atomic_load(&fr_urgent, relaxed) ? FR_CHUNK_MAX : fr_chunk)) {
			fr_sweep();
		} else {
			os_atomic_store(&fr_urgent, 0, relaxed);
			um_freerep_skipped_floor++;
		}
	}
}

static void
fr_init(void)
{
	(void)PE_parse_boot_argn("um_free_report", &fr_secs, sizeof(fr_secs));
	if (fr_secs == 0) {
		return;
	}
	(void)PE_parse_boot_argn("um_free_report_first", &fr_first, sizeof(fr_first));
	(void)PE_parse_boot_argn("um_free_report_chunk", &fr_chunk, sizeof(fr_chunk));
	(void)PE_parse_boot_argn("um_free_report_verbose", &fr_verbose, sizeof(fr_verbose));
	if (fr_chunk == 0 || fr_chunk > FR_CHUNK_MAX) {
		fr_chunk = 512;
	}
	fr_discard = um_hostop_v6(phys_discard);
	if (fr_discard == NULL) {
		printf("xnu-um freerep: the host has no phys_discard op (hostops v6): off\n");
		return;
	}
	thread_t th;
	if (kernel_thread_start_priority(fr_thread, NULL, MINPRI_KERNEL, &th) == KERN_SUCCESS) {
		um_freerep_active = 1;
		thread_set_thread_name(th, "um_freerep");
		thread_deallocate(th);
		printf("xnu-um freerep: every %u s from t+%u s, chunk %u pages\n",
		    fr_secs, fr_first > fr_secs ? fr_first : fr_secs, fr_chunk);
	}
}
STARTUP(EARLY_BOOT, STARTUP_RANK_LAST, fr_init);
