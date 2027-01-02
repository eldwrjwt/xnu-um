/* xnu-um host runtime: the native window, memory that guest processes map without the kernel.
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent */
#define _GNU_SOURCE
#include "runtime_int.h"
#include "inproc.h"
#include "iplk.h"
#include "mem_int.h"
#include "os.h"
#include <errno.h>
#include <pthread.h>
#include <stdatomic.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

/* ---------------- native window (own memfd, after the GPU window) ----------------
 * [g_nat_pa, g_nat_pa + g_nat_size) is backed by g_nfd ("xnu-um-nat") at offset pa - g_nat_pa and mapped RW linearly
 * in the physmap. Stubs map it MAP_SHARED (skas STUB_FD_NAT), so a task's first touch is a host page fault with no
 * XNU event. Ranges are handed out by a first-fit extent allocator (offsets into the window, page granular); freeing
 * punches the pages. The memfd is sparse: host memory is only what tasks and the kernel touched. */
#define NAT_MAX_EXTENTS 65536
static os_ram_t g_nfd = -1;
static uint8_t *g_nat_va;
static uint64_t g_nat_pa, g_nat_size;
static struct { uint64_t lo, hi; } g_nx[NAT_MAX_EXTENTS];   /* free extents, sorted, disjoint, not adjacent */
static unsigned g_nnx;
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;   /* the extents, and a punch of freed ones */
static _Atomic uint64_t g_nat_allocs, g_nat_frees, g_nat_bytes, g_nat_live, g_nat_discards;
#if defined(__aarch64__)
#define NAT_KPAGE 16384u   /* arm64 XNU kernel pages */
#else
#define NAT_KPAGE 4096u
#endif

uint64_t um_nat_open(uint64_t want)
{
	if (!want)
		return 0;
	if (os_page_size() > NAT_KPAGE) {   /* 64K hosts: um_nat_mincore/discard work per kernel page (docs/arm64.md) */
		um_log("native window off: host page %llu > kernel page %u (unsupported)", (unsigned long long)os_page_size(),
		       NAT_KPAGE);
		return 0;
	}
	const int e = os_ram_make("xnu-um-nat", want, &g_nfd);
	if (e)
		um_log("native window off: no memory for it: %s", strerror(e));
	return e ? 0 : want;
}

void um_nat_close(void)
{
	if (g_nfd >= 0)
		os_ram_drop(g_nfd);
	g_nfd = -1;
}

int um_nat_place(void *va, uint64_t pa, uint64_t size)
{
	const int e = size ? os_ram_show(va, size, OS_READ | OS_WRITE, g_nfd, 0) : 0;
	if (e)
		return e;
	g_nat_va = size ? va : NULL;
	g_nat_pa = size ? pa : 0;
	g_nat_size = size;
	if (size) {
		g_nx[0].lo = 0;
		g_nx[0].hi = size;
		g_nnx = 1;
	}
	return 0;
}

int um_nat_window(uint64_t *pa, uint64_t *size, int *memfd)
{
	*pa = g_nat_pa;
	*size = g_nat_size;
	*memfd = g_nfd;
	return g_nfd >= 0 && g_nat_size != 0;
}

int um_nat_pa_in_window(uint64_t pa, uint64_t len)
{
	return g_nat_size && len && pa >= g_nat_pa && pa - g_nat_pa < g_nat_size && len <= g_nat_size - (pa - g_nat_pa);
}

static int nat_args_ok(uint64_t pa, uint64_t size)
{
	return size && !((pa | size) & (NAT_KPAGE - 1)) && um_nat_pa_in_window(pa, size);
}

int64_t UM_HCALL um_nat_alloc(uint64_t size, uint64_t *pa)
{
	if (!pa || !size || (size & (NAT_KPAGE - 1)) || !g_nat_size)
		return -UM_DARWIN_EINVAL;
	pthread_mutex_lock(&g_lock);
	for (unsigned i = 0; i < g_nnx; i++) {
		if (g_nx[i].hi - g_nx[i].lo < size)
			continue;
		uint64_t off = g_nx[i].lo;
		g_nx[i].lo += size;
		if (g_nx[i].lo == g_nx[i].hi) {
			memmove(&g_nx[i], &g_nx[i + 1], (g_nnx - i - 1) * sizeof(g_nx[0]));
			g_nnx--;
		}
		pthread_mutex_unlock(&g_lock);
		*pa = g_nat_pa + off;
		atomic_fetch_add(&g_nat_allocs, 1);
		atomic_fetch_add(&g_nat_live, size);
		return 0;   /* the range is a hole: it was never touched, or nat_free punched it */
	}
	pthread_mutex_unlock(&g_lock);
	return -UM_DARWIN_ENOMEM;
}

/* punch [pa, pa + size) out of the native memfd: every mapping (physmap, stubs) reads zero afterwards */
static int64_t nat_punch(uint64_t pa, uint64_t size)
{
	const int e = os_ram_give_back(g_nfd, pa - g_nat_pa, size);
	return e ? um_err(e) : 0;
}

int64_t UM_HCALL um_nat_free(uint64_t pa, uint64_t size)
{
	if (!nat_args_ok(pa, size))
		return -UM_DARWIN_EINVAL;
	const uint64_t lo = pa - g_nat_pa, hi = lo + size;
	pthread_mutex_lock(&g_lock);
	unsigned i = 0;
	while (i < g_nnx && g_nx[i].hi <= lo)
		i++;
	/* the range must not overlap a free extent (double free) */
	if (i < g_nnx && g_nx[i].lo < hi) {
		pthread_mutex_unlock(&g_lock);
		return -UM_DARWIN_EINVAL;
	}
	int join_prev = i > 0 && g_nx[i - 1].hi == lo, join_next = i < g_nnx && g_nx[i].lo == hi;
	if (join_prev && join_next) {
		g_nx[i - 1].hi = g_nx[i].hi;
		memmove(&g_nx[i], &g_nx[i + 1], (g_nnx - i - 1) * sizeof(g_nx[0]));
		g_nnx--;
	} else if (join_prev) {
		g_nx[i - 1].hi = hi;
	} else if (join_next) {
		g_nx[i].lo = lo;
	} else {
		if (g_nnx == NAT_MAX_EXTENTS) {
			pthread_mutex_unlock(&g_lock);
			return -UM_DARWIN_ENOMEM;   /* the range stays allocated (leaked to the window, not to the host) */
		}
		memmove(&g_nx[i + 1], &g_nx[i], (g_nnx - i) * sizeof(g_nx[0]));
		g_nx[i].lo = lo;
		g_nx[i].hi = hi;
		g_nnx++;
	}
	/* punch under the lock: a concurrent nat_alloc must not hand the range out before its pages are gone */
	int64_t r = nat_punch(pa, size);
	pthread_mutex_unlock(&g_lock);
	atomic_fetch_add(&g_nat_frees, 1);
	atomic_fetch_sub(&g_nat_live, size);
	return r;
}

int64_t um_nat_discard(uint64_t pa, uint64_t size)
{
	if (!nat_args_ok(pa, size))
		return -UM_DARWIN_EINVAL;
	atomic_fetch_add(&g_nat_discards, 1);
	atomic_fetch_add(&g_nat_bytes, size);
	return nat_punch(pa, size);
}

/*
 * The kernel pages [0, nk) of vec at window byte offset off whose bit 0 is clear are asked again: mincore says 0 for a
 * page Linux has swapped out, but the memfd's SEEK_DATA counts it as data, as it does a resident one; only a page that
 * was never made, or was punched, is in a hole. A page made between the two questions comes out as data, which is
 * what the callers want: they treat "not there" as never made (zero fill, and um_shm punches the old page), so any
 * doubt answers "there". A failed seek answers "there" for the rest of its run. One seek per swapped-out page and one
 * per run that ends in a hole: SEEK_DATA returns at once on data, while SEEK_HOLE would walk all data up to the next
 * hole, far past the run. No I/O; the seek waits only for a punch of the memfd that runs. The memfd's file offset,
 * which the seeks move, is used by nobody.
 */
static void nat_data_fill(uint64_t off, uint64_t nk, uint8_t *vec)
{
	for (uint64_t k = 0; k < nk;) {
		if (vec[k] & 1) {
			k++;
			continue;
		}
		uint64_t e = k + 1;   /* [k, e): a run of clear pages */
		while (e < nk && !(vec[e] & 1))
			e++;
		for (uint64_t at = k; at < e;) {
			const off_t d = lseek(g_nfd, (off_t)(off + at * NAT_KPAGE), SEEK_DATA);
			if (d < 0) {
				if (errno != ENXIO)   /* no answer: the rest of the run is there */
					memset(vec + at, 1, e - at);
				break;                /* ENXIO: no data up to the end of the memfd */
			}
			const uint64_t dk = ((uint64_t)d - off) / NAT_KPAGE;
			if (dk >= e)
				break;                /* the rest of the run is a hole */
			vec[dk] = 1;
			at = dk + 1;
		}
		k = e;
	}
}

int64_t UM_HCALL um_nat_mincore(uint64_t pa, uint64_t size, uint8_t *vec)
{
	if (!vec || !nat_args_ok(pa, size))
		return -UM_DARWIN_EINVAL;
	const uint64_t hp = os_page_size(), per = NAT_KPAGE > hp ? NAT_KPAGE / hp : 1, nk = size / NAT_KPAGE;
	uint8_t tmp[256];
	uint64_t done = 0;   /* kernel pages filled */
	while (done < nk) {
		uint64_t kn = nk - done;
		if (kn * per > sizeof(tmp))
			kn = sizeof(tmp) / per;
		if (mincore(g_nat_va + (pa - g_nat_pa) + done * NAT_KPAGE, kn * NAT_KPAGE, tmp)) {
			memset(vec + done, 0, kn);   /* no answer: the seeks give it, resident pages are data too */
		} else {
			for (uint64_t k = 0; k < kn; k++) {
				uint8_t res = 0;
				for (uint64_t j = 0; j < per; j++)
					res |= tmp[k * per + j] & 1;
				vec[done + k] = res;
			}
		}
		nat_data_fill(pa - g_nat_pa + done * NAT_KPAGE, kn, vec + done);
		done += kn;
	}
	return 0;
}

void um_nat_stats(uint64_t *allocs, uint64_t *frees, uint64_t *live, uint64_t *discards, uint64_t *alloc_bytes)
{
	uint64_t used;
	*allocs = atomic_load(&g_nat_allocs);
	*frees = atomic_load(&g_nat_frees);
	*live = atomic_load(&g_nat_live);
	*discards = atomic_load(&g_nat_discards);
	*alloc_bytes = g_nfd >= 0 && !os_ram_used(g_nfd, &used) ? used : 0;   /* host memory in use */
}

/* nat_resident: the window memfd's allocated bytes (shmem i_blocks: resident and swapped-out pages; holes and
   punched pages are not counted). One fstat, no scan, never blocks on I/O. 0 with no window. */
#define UM_DARWIN_EIO 5
int64_t UM_HCALL um_nat_resident(void)
{
	uint64_t used;
	if (g_nfd < 0)
		return 0;
	return os_ram_used(g_nfd, &used) ? -UM_DARWIN_EIO : (int64_t)used;
}

void um_nat_fill_ops(struct um_hostops *ops)
{
	(void)ops;
#ifdef UM_HOSTOPS_NATIVE
	/* only with a window (boot_ext nat_size and UM_BOOTEXT_HAVE_NATIVE say the same) */
	if (g_nat_size) {
		ops->nat_alloc = um_nat_alloc;
		ops->nat_free = um_nat_free;
		ops->nat_mincore = um_nat_mincore;
#ifdef UM_HOSTOPS_NAT_RESIDENT
		ops->nat_resident = um_nat_resident;
#endif
#ifdef UM_HOSTOPS_NAT_SWAP
		/* evaluated once here; a report, the kernel does not act on it */
		const char *why = "";
		const int64_t sw = um_swap_state_init(&why);
		ops->nat_swap_state = um_nat_swap_state;
		um_log("nat_swap_state: %lld (%s)", (long long)sw, why);
#endif
	}
#endif
}
