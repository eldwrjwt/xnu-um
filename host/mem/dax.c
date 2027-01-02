/*
 * xnu-um host runtime: DAX window (hostops v6 hfs_dax_map / hfs_dax_unmap back end).
 *
 * The window is a range of guest-physical addresses right above RAM, [phys_base + phys_size, + window size).
 * Its host VA follows the RAM physmap (mem.c reserves both together), so the kernel's linear phystokv covers it.
 * Each extent maps [off, off + size) of a host file there read-only (MAP_SHARED: the host page cache, shared
 * by every VM that maps the same inode). Extents are 2 MiB aligned in the window; the same (inode, off, size)
 * mapped again returns the same pa and takes a reference; the key includes st_ctime because an overlay root's
 * copy-up keeps st_ino while the mapping would follow the new real inode, and every mutation moves ctime. The SKAS engine resolves a window pa to (fd, file
 * offset) with um_dax_lookup and mmaps the file in the stub, so a user mapping of a DAX page is a file-backed
 * VMA in the stub too.
 *
 * Host-side truncation of a mapped file makes touching the pages past the new EOF raise SIGBUS. In the host
 * process (kernel code reading through phystokv) the fault hook below maps a zero page there and resumes; in a
 * stub the SIGBUS reaches the kernel as an exception and becomes SIGBUS for that Darwin task (um_trap.c).
 *
 * Map budget: each extent costs the host process 1-2 VMAs, and the host process also holds kmem_map_lazy's RAM VMAs
 * (33k in a logged-in GUI session). A new extent is refused with ENOMEM (the kernel then falls back to hfs_read)
 * while the process's VMA count, recounted from /proc/self/maps every 256 new extents or when close, is above 90%
 * of vm.max_map_count; an mmap that fails for want of VMAs gets the same answer.
 *
 * Indexes (all under g_lk; a desktop holds ~2000 extents, which a list walk per call made a cost): the list of all
 * extents sorted by pa (first-fit allocation, starting at g_scan, below which no slot is free), a hash on (dev, ino)
 * of the live extents (reuse), and g_slot, one pointer per 2 MiB slot of the window to the extent that has it (unmap,
 * lookups). g_slot is an anonymous NORESERVE map: only the pages for slots ever used cost memory (8 bytes a slot).
 * Locking: every read and write of the list, g_scan, g_ihash, the g_slot entries, g_alloc_sum and the extents is under
 * g_lk. g_va, g_pa, g_size and the g_slot pointer are set once in um_dax_window_init, before any vCPU thread exists, and
 * only read after that. No signal handler touches the indexes: the SIGBUS hook below reads g_va, g_size and g_hpage only,
 * and an IRQ signal that lands in host code is deferred (cpu.c irq_signal), so no kernel code calling in here runs
 * nested inside a holder of g_lk. Callers: hostfs and slideshare (map), hostops (unmap, kmem_map_phys), the skas engine
 * (lookups, from thread context).
 *
 * Fast mode (um_ip_on): slots are 64 KiB (every guest process maps extents in its own page tables,
 * one table per 2 MiB touched: pack them); the slot table comes from calloc, which is the shared heap there, so every
 * process sees one table; the host maps nothing at map_fd time (each process, this one too, maps an extent when it
 * touches it, um_dax_fault); a released extent keeps its place (refs 0, out of the inode hash, slots still pointing at
 * it) until every other process has dropped it (um_ip_zap, waited for), and its fd stays open until then. Lock order:
 * klk, then g_lk (um_dax_fault runs with klk held); unmap lets go of g_lk before it takes klk. give-back is
 * refused there (one message at window init).
 * Env: XNU_UM_DAX_GIVEBACK=1 (default off) gives a released slot's VMAs and page table back.
 * XNU_UM_DAX=0 disables the window; XNU_UM_DAX_GB=<n> window size (default 64, VA only).
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#define _GNU_SOURCE
#include "runtime_int.h"
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include "inproc.h"

/* inproc: every guest process maps extents in its own page tables, one table per 2 MiB touched: pack them */
#define DAX_ALIGN (um_ip_on ? 64ull << 10 : 2ull << 20)

struct dax_ext {
	uint64_t pa, size, alloc, foff, id;
	int fd;                         /* -1: released and closed (a slot kept out of use, g_dead) */
	int own;                        /* the file belongs to this user: mincore answers for it */
	uint32_t refs;                  /* 0: being removed (inproc: other processes still drop it) */
	dev_t dev;
	ino_t ino;
	int64_t ctime_ns;               /* overlayfs keeps st_ino across a copy-up; any mutation moves ctime */
	struct dax_ext *next, *prev;    /* sorted by pa */
	struct dax_ext *inext;          /* inode hash chain (live extents only: refs > 0) */
};

#define DAX_SLOT_SHIFT g_slot_shift     /* log2(DAX_ALIGN): 21, inproc 16; set in um_dax_window_init */
#define DAX_IHASH_BITS 12
static unsigned g_slot_shift = 21;

static pthread_mutex_t g_lk = PTHREAD_MUTEX_INITIALIZER;
static struct dax_ext *g_ext;
static struct dax_ext *g_scan;          /* no free slot in [g_pa, g_scan->pa); NULL: search from g_ext */
static struct dax_ext *g_ihash[1u << DAX_IHASH_BITS];
static struct dax_ext **g_slot;         /* window slot -> extent holding it (dead ones too), NULL = free */
static uint64_t g_alloc_sum;            /* sum of alloc over the list (stats2) */
static uint8_t *g_va;
static uint64_t g_pa, g_size, g_hpage, g_next_id;
static _Atomic uint64_t g_maps, g_unmaps, g_sigbus, g_bytes, g_refused;
static int g_giveback;                  /* XNU_UM_DAX_GIVEBACK */
#if defined(__aarch64__)
void (*um_dax_gone)(uint64_t pa, uint64_t size);     /* the changed copies of an extent's pages go too (g_lk held) */
#endif
static uint64_t g_dead, g_back_fail;    /* slots whose put-back failed: now, ever (under g_lk) */
static uint64_t g_ext_n, g_map_limit, g_vmas, g_vmas_at;   /* under g_lk */
static uint64_t g_ip_kept;              /* inproc: released extents whose unmap failed, kept out of use for good (g_lk) */

static uint64_t count_vmas(void)
{
	char buf[65536];
	uint64_t n = 0;
	int fd = open("/proc/self/maps", O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return 0;
	for (;;) {
		ssize_t r = read(fd, buf, sizeof(buf));
		if (r <= 0)
			break;
		for (ssize_t i = 0; i < r; i++)
			n += buf[i] == '\n';
	}
	close(fd);
	return n;
}

/* how many mappings Linux allows a process (hostops_b.h map_limit) */
uint64_t um_map_limit(void)
{
	char b[32];
	const int fd = open("/proc/sys/vm/max_map_count", O_RDONLY | O_CLOEXEC);
	const ssize_t r = fd >= 0 ? read(fd, b, sizeof(b) - 1) : -1;
	if (fd >= 0)
		close(fd);
	const uint64_t n = r > 0 ? (b[r] = 0, strtoull(b, NULL, 10)) : 0;
	return n ? n : 65530;
}

/* g_lk held: room for one more extent (2 VMAs) under 90% of vm.max_map_count? */
static int vma_room_locked(void)
{
	if (!g_map_limit)
		g_map_limit = um_map_limit();
	const uint64_t hi = g_map_limit / 10 * 9;
	if (!g_vmas_at || g_ext_n - g_vmas_at >= 256 || g_ext_n < g_vmas_at || g_vmas + 2 * (g_ext_n - g_vmas_at) + 512 >= hi) {
		g_vmas = count_vmas();
		g_vmas_at = g_ext_n ? g_ext_n : 1;
	}
	return g_vmas + 2 * (g_ext_n >= g_vmas_at ? g_ext_n - g_vmas_at : 0) + 2 < hi;
}

uint64_t um_dax_window_request(void)
{
	const char *e = getenv("XNU_UM_DAX");
	if (e && *e == '0')
		return 0;
	const char *g = getenv("XNU_UM_DAX_GB");
	uint64_t gb = g && *g ? strtoull(g, NULL, 0) : 64;
	if (gb == 0 || gb > 4096)
		return 0;
	return gb << 30;
}

static int dax_sigbus_hook(int sig, void *vsi, void *uc);

/* mem.c leaves the window out of MADV_DONTDUMP then, so that released slots merge with it */
int um_dax_giveback(void)
{
	const char *e = getenv("XNU_UM_DAX_GIVEBACK");
	return e && *e == '1';
}

/*
 * Put an extent's slot back to the reservation (g_lk held); 0 = done. replaces the whole slot, which belongs to this
 * extent alone: replacing only the file's pages leaves the page-table page and, with it, 2 VMAs per slot ever used.
 */
static int slot_back(uint64_t pa, uint64_t size, uint64_t alloc)
{
	return mmap(g_va + (pa - g_pa), g_giveback ? alloc : size, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED | MAP_NORESERVE,
	            -1, 0) == MAP_FAILED ? -1 : 0;
}

static inline int in_win(uint64_t pa, uint64_t len)
{
	return g_size && pa >= g_pa && len <= g_size && pa - g_pa <= g_size - len;
}

static inline struct dax_ext **ihash_head(dev_t dev, ino_t ino)
{
	uint64_t h = (uint64_t)ino * 0x9e3779b97f4a7c15ull ^ (uint64_t)dev * 0xc2b2ae3d27d4eb4full;
	return &g_ihash[h >> (64 - DAX_IHASH_BITS)];
}

/* g_lk held: take a live extent out of the inode hash (its refs just reached 0) */
static void ihash_del(struct dax_ext *x)
{
	for (struct dax_ext **pp = ihash_head(x->dev, x->ino); *pp; pp = &(*pp)->inext)
		if (*pp == x) {
			*pp = x->inext;
			x->inext = NULL;
			return;
		}
}

/* g_lk held: point x's slots at v (x on insert, NULL on removal) */
static void slots_set(const struct dax_ext *x, struct dax_ext *v)
{
	for (uint64_t s = (x->pa - g_pa) >> DAX_SLOT_SHIFT, e = s + (x->alloc >> DAX_SLOT_SHIFT); s < e; s++)
		g_slot[s] = v;
}

/* g_lk held: the extent holding window pa, NULL if none (a dead one counts: callers check refs) */
static inline struct dax_ext *slot_ext(uint64_t pa)
{
	return in_win(pa, 1) ? g_slot[(pa - g_pa) >> DAX_SLOT_SHIFT] : NULL;
}

/* g_lk held: unlink x from the list and the slot table and free it; it is out of the inode hash already */
static void ext_free(struct dax_ext *x)
{
	/* the slot x leaves free lies below g_scan: g_scan moves back to x's predecessor, below which nothing changed */
	if (g_scan && x->pa <= g_scan->pa)
		g_scan = x->prev;
	if (x->prev)
		x->prev->next = x->next;
	else
		g_ext = x->next;
	if (x->next)
		x->next->prev = x->prev;
#if defined(__aarch64__)
	if (um_dax_gone)
		um_dax_gone(x->pa, x->size);
#endif
	slots_set(x, NULL);
	g_alloc_sum -= x->alloc;
	free(x);
}

/* slots whose put-back failed stay in the list with refs 0, so nobody gets them; try them again (g_lk held) */
static void retry_dead_locked(void)
{
	for (struct dax_ext *x = g_ext, *n; g_dead && x; x = n) {
		n = x->next;
		/* a dead one has fd -1; refs 0 with an open fd is an inproc release in progress (um_ip_zap): not ours */
		if (x->refs || x->fd >= 0 || slot_back(x->pa, x->size, x->alloc))
			continue;
		ext_free(x);
		g_dead--;
	}
}

void um_dax_window_init(void *va, uint64_t pa, uint64_t size)
{
	g_va = va;
	g_pa = pa;
	g_hpage = (uint64_t)sysconf(_SC_PAGESIZE);
	g_giveback = um_dax_giveback();
	if (g_giveback && um_ip_on) {
		um_log("dax: XNU_UM_DAX_GIVEBACK=1 is refused in in-process mode: give-back off");
		g_giveback = 0;
	}
	g_slot_shift = um_ip_on ? 16 : 21;
	size &= ~(DAX_ALIGN - 1);       /* whole slots only (the window is whole GiB) */
	if (um_ip_on)
		um_ip_dax_base((uint64_t)(uintptr_t)va);
	if (size) {
		/* 8 bytes per slot of VA (256 KiB for 64 GiB; inproc 8 MiB); only touched pages cost memory, and slots fill
		   from the bottom. inproc: calloc is the shared heap (a big block is fresh pages), so every process sees it */
		const size_t tb = (size >> DAX_SLOT_SHIFT) * sizeof(*g_slot);
		void *t = um_ip_on ? calloc(1, tb) : mmap(NULL, tb, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
		if (!t)
			t = MAP_FAILED;
		if (t == MAP_FAILED) {
			um_log("dax: no memory for the window's slot table (%s): DAX off", strerror(errno));
			return;
		}
		g_slot = t;
	}
	g_size = size;
	if (size)
		um_add_fault_hook(dax_sigbus_hook);
}

int um_dax_window(uint64_t *pa, uint64_t *size)
{
	*pa = g_pa;
	*size = g_size;
	return g_size != 0;
}

int64_t um_dax_map_fd(int fd, uint64_t off, uint64_t size, uint64_t *pa)
{
	struct stat st;
	if (!g_size)
		return -UM_DARWIN_ENOSYS;
	if (!size || (off & (g_hpage - 1)))
		return -UM_DARWIN_EINVAL;
	size = (size + g_hpage - 1) & ~(g_hpage - 1);
	if (fstat(fd, &st) || !S_ISREG(st.st_mode))
		return -45;                                           /* Darwin ENOTSUP */
	int64_t ctime_ns = (int64_t)st.st_ctim.tv_sec * 1000000000 + st.st_ctim.tv_nsec;
	pthread_mutex_lock(&g_lk);
	if (g_dead)
		retry_dead_locked();
	struct dax_ext **ih = ihash_head(st.st_dev, st.st_ino);
	for (struct dax_ext *x = *ih; x; x = x->inext)
		if (x->dev == st.st_dev && x->ino == st.st_ino && x->ctime_ns == ctime_ns && x->foff == off && x->size == size) {
			x->refs++;
			const uint64_t xpa = x->pa;
			pthread_mutex_unlock(&g_lk);
			*pa = xpa;              /* kernel memory: never written under g_lk (inproc: its fault path, um_dax_fault, takes it) */
			return 0;
		}
	/* first fit; nothing below g_scan is free */
	uint64_t alloc = (size + DAX_ALIGN - 1) & ~(DAX_ALIGN - 1), at = g_scan ? g_scan->pa : g_pa;
	struct dax_ext *prev = g_scan ? g_scan->prev : NULL, *nx = g_scan ? g_scan : g_ext;
	for (; nx; prev = nx, nx = nx->next) {
		if (nx->pa - at >= alloc)
			break;
		at = nx->pa + nx->alloc;
	}
	if (at + alloc > g_pa + g_size || at + alloc < at || !vma_room_locked()) {
		pthread_mutex_unlock(&g_lk);
		atomic_fetch_add(&g_refused, 1);
		return -UM_DARWIN_ENOMEM;
	}
	struct dax_ext *x = calloc(1, sizeof(*x));      /* before the map: nothing to put back when it fails */
	if (!x) {
		pthread_mutex_unlock(&g_lk);
		return -UM_DARWIN_ENOMEM;
	}
	int nfd = fcntl(fd, F_DUPFD_CLOEXEC, 64);
	if (nfd < 0) {
		int e = errno;
		free(x);
		pthread_mutex_unlock(&g_lk);
		return um_err(e);
	}
	/* inproc: every process, this one too, maps an extent when it touches it (um_dax_fault) */
	if (!um_ip_on && mmap(g_va + (at - g_pa), size, PROT_READ, MAP_SHARED | MAP_FIXED, nfd, (off_t)off) == MAP_FAILED) {
		int e = errno;
		free(x);
		close(nfd);
		pthread_mutex_unlock(&g_lk);
		if (e == ENOMEM)
			atomic_fetch_add(&g_refused, 1);
		return um_err(e);
	}
	x->pa = at;
	x->size = size;
	x->alloc = alloc;
	x->foff = off;
	x->fd = nfd;
	x->refs = 1;
	x->dev = st.st_dev;
	x->ino = st.st_ino;
	x->ctime_ns = ctime_ns;
	x->own = st.st_uid == geteuid();
	x->id = ++g_next_id;
	x->prev = prev;
	x->next = nx;
	if (prev)
		prev->next = x;
	else
		g_ext = x;
	if (nx)
		nx->prev = x;
	x->inext = *ih;
	*ih = x;
	slots_set(x, x);
	g_alloc_sum += alloc;
	/* a one-slot search stops at the first free slot, so now none is free below x's end (bigger ones skip small gaps) */
	if (alloc == DAX_ALIGN)
		g_scan = x;
	g_ext_n++;
	pthread_mutex_unlock(&g_lk);
	atomic_fetch_add(&g_maps, 1);
	atomic_fetch_add(&g_bytes, size);
	*pa = at;
	return 0;
}

int64_t um_dax_unmap(uint64_t pa, uint64_t size)
{
	pthread_mutex_lock(&g_lk);
	struct dax_ext *x = slot_ext(pa);
	if (x && x->pa == pa && x->refs) {
		if (size && ((size + g_hpage - 1) & ~(g_hpage - 1)) != x->size) {
			pthread_mutex_unlock(&g_lk);
			return -UM_DARWIN_EINVAL;
		}
		if (--x->refs == 0 && um_ip_on) {
			/* the extent keeps its place (refs 0: nobody finds it, its slots stay taken) until no process has it
			   mapped; not under g_lk, which their fault path takes (klk first, then g_lk) */
			ihash_del(x);
			const uint64_t v = (uint64_t)(uintptr_t)g_va + (x->pa - g_pa), xs = x->size;
			pthread_mutex_unlock(&g_lk);
			um_ip_klock();
			const int bad = mmap((void *)(uintptr_t)v, xs, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED | MAP_NORESERVE,
			                     -1, 0) == MAP_FAILED ? errno : 0;
			um_ip_kunlock();
			atomic_fetch_add(&g_unmaps, 1);
			atomic_fetch_sub(&g_bytes, xs);
			if (bad) {
				/* the old file is still mapped in this process: a reused slot would read its bytes. Keep the extent for
				   good (refs 0, fd open: nobody frees it, nobody gets its slots), as g_dead in normal mode */
				pthread_mutex_lock(&g_lk);
				const uint64_t k = ++g_ip_kept;
				pthread_mutex_unlock(&g_lk);
				if (!(k & (k - 1)))
					um_log("dax: inproc: a released extent could not be unmapped (%s): %llu kept out of use for good",
					       strerror(bad), (unsigned long long)k);
				return 0;
			}
			um_ip_zap(v, xs);       /* every other process drops it, and we wait */
			pthread_mutex_lock(&g_lk);
			/* x is still listed and still x: only retry_dead_locked frees a refs-0 extent, and only one with fd -1. Its
			   slot is freed and g_scan moves back only now, after every process dropped it (ext_free reads the
			   neighbours afresh under g_lk) */
			close(x->fd);
			x->fd = -1;
			g_ext_n--;
			ext_free(x);
			pthread_mutex_unlock(&g_lk);
			return 0;
		}
		if (x->refs == 0) {
			ihash_del(x);
			int bad = slot_back(x->pa, x->size, x->alloc) ? errno : 0;
			close(x->fd);
			x->fd = -1;
			g_ext_n--;
			atomic_fetch_add(&g_unmaps, 1);
			atomic_fetch_sub(&g_bytes, x->size);
			if (bad) {
				/* the file's pages are still there: keep the slot out of use until a retry works */
				g_dead++;
				g_back_fail++;
				if (!(g_back_fail & (g_back_fail - 1)))         /* the 1st, 2nd, 4th, ... */
					um_log("dax: a released slot could not be put back (%s): %lu so far, %lu kept out of use, retried at the next map",
					       strerror(bad), (unsigned long)g_back_fail, (unsigned long)g_dead);
			} else {
				ext_free(x);
			}
		}
		pthread_mutex_unlock(&g_lk);
		return 0;
	}
	pthread_mutex_unlock(&g_lk);
	return -UM_DARWIN_EINVAL;
}

/* window pa -> host fd and file offset; [pa, pa+len) must lie in one extent. 0 = found. The kernel only maps
   a window page while its extent is mapped (the extent outlives every mapping of it), so the fd stays valid. */
int um_dax_lookup(uint64_t pa, uint64_t len, struct um_dax_ref *r)
{
	int rc = -1;
	if (!in_win(pa, len ? len : 1))
		return -1;
	pthread_mutex_lock(&g_lk);
	const struct dax_ext *x = slot_ext(pa);
	if (x && x->refs && pa - x->pa < x->size && len <= x->size - (pa - x->pa)) {
		r->id = x->id;
		r->fd = x->fd;
		r->own = x->own;
		r->foff = x->foff + (pa - x->pa);
		r->xoff = pa - x->pa;
		r->len = x->size - (pa - x->pa);
		rc = 0;
	}
	pthread_mutex_unlock(&g_lk);
	return rc;
}

/*
 * hostops_b.h dax_resident. mincore reads the page cache through this process's mapping: no fault, no read-ahead. Where the
 * extent is not mapped (fast mode, before its first touch here) the reservation answers: nothing present. Linux says "present"
 * for every page of a file that the caller neither owns nor may write, so such a file gets an error instead.
 */
int64_t um_dax_resident(uint64_t pa, uint32_t n, uint64_t *bits)
{
	unsigned char v[64];
	struct um_dax_ref r;
	*bits = 0;
	if (!n || n > sizeof(v) || (pa & (g_hpage - 1)))
		return -UM_DARWIN_EINVAL;
	if (um_dax_lookup(pa, n * g_hpage, &r))
		return -UM_DARWIN_EINVAL;
	if (!r.own)
		return -UM_DARWIN_EPERM;
	if (mincore(g_va + (pa - g_pa), n * g_hpage, v))
		return um_err(errno);
	for (uint32_t i = 0; i < n; i++)
		*bits |= (uint64_t)(v[i] & 1) << i;
	return 0;
}

/* inproc: this process drops every extent mapping of the window (klk held) */
void um_dax_drop(void)
{
	/* a failed drop would leave old files mapped at addresses that are given out again (wrong data) */
	if (um_ip_on && g_size && mmap(g_va, g_size, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED | MAP_NORESERVE, -1, 0) == MAP_FAILED)
		um_host_abort("inproc: dropping the file window failed: stale file mappings would stay");
}

/* inproc, klk held: a first touch of an extent through the RAM window in this process maps all of it. 1 = done */
int um_dax_fault(uint64_t addr)
{
	const uint64_t w = (uint64_t)(uintptr_t)g_va;
	struct um_dax_ref r;
	if (!um_ip_on || !g_size || addr < w || addr >= w + g_size)
		return 0;
	const uint64_t pa = g_pa + ((addr - w) & ~(g_hpage - 1));
	if (um_dax_lookup(pa, g_hpage, &r))
		return 0;
	const uint64_t o = r.xoff;
	/* marked, then looked up again: a release after the mark finds this process, one before it is seen here */
	um_ip_dax_see(w + (pa - g_pa) - o, r.len + o);
	if (um_dax_lookup(pa, g_hpage, &r) || r.xoff != o)
		return 0;
	if (um_ip_kmmap(w + (pa - g_pa) - o, r.len + o, PROT_READ, r.fd, r.foff - o))
		return 0;
	um_ip_hot(addr);
	return 1;
}

/* [pa, pa+len) -> the extents it runs through, in order, each one starting where the one before ends (the host
   lays extents out first-fit at 2 MiB, so a file whose extent ends on a 2 MiB boundary and the next one are
   pa-adjacent). All parts come from one hold of g_lk, so they are one consistent picture. r[i].len = the bytes of
   that part. Returns the number of parts (1..max), -1 if a page of the range is in no live extent (refs 0: a slot
   kept out of use is none), -2 if it needs more than max parts (r[] then holds the first max). */
int um_dax_lookup_range(uint64_t pa, uint64_t len, struct um_dax_ref *r, uint32_t max)
{
	if (!len || !max || !in_win(pa, len))
		return -1;
	int n = 0;
	pthread_mutex_lock(&g_lk);
	const struct dax_ext *x = slot_ext(pa);
	while (len) {
		/* sorted by pa: after the first part the next extent must start exactly where the last one ended */
		if (!x || !x->refs || pa < x->pa || pa - x->pa >= x->size) {
			n = -1;
			break;
		}
		if ((uint32_t)n == max) {
			n = -2;
			break;
		}
		const uint64_t off = pa - x->pa, k = x->size - off < len ? x->size - off : len;
		r[n].id = x->id;
		r[n].fd = x->fd;
		r[n].foff = x->foff + off;
		r[n].len = k;
		n++;
		pa += k;
		len -= k;
		x = x->next;
	}
	pthread_mutex_unlock(&g_lk);
	return n;
}

/* map [pa, pa+size) of the window at host VA va (kmem_map_phys); read-only */
int64_t um_dax_map_at(void *va, uint64_t pa, uint64_t size, int prot)
{
	uint8_t *v = va;
	while (size) {
		struct um_dax_ref r;
		if (um_dax_lookup(pa, g_hpage, &r))
			return -UM_DARWIN_EINVAL;
		uint64_t n = r.len < size ? r.len : size;
		if (um_ip_on) {
			const int e = um_ip_kmmap((uint64_t)(uintptr_t)v, n, prot & ~PROT_WRITE, r.fd, r.foff);
			if (e)
				return um_err(e);
		} else if (mmap(v, n, prot & ~PROT_WRITE, MAP_SHARED | MAP_FIXED, r.fd, (off_t)r.foff) == MAP_FAILED) {
			return um_err(errno);
		}
		v += n;
		pa += n;
		size -= n;
	}
	return 0;
}

void um_dax_stats(uint64_t *maps, uint64_t *unmaps, uint64_t *bytes, uint64_t *sigbus)
{
	*maps = atomic_load(&g_maps);
	*unmaps = atomic_load(&g_unmaps);
	*bytes = atomic_load(&g_bytes);
	*sigbus = atomic_load(&g_sigbus);
}

/* extents now, window bytes in use (2 MiB slots), refusals (window full or VMA budget), last VMA count, its limit */
void um_dax_stats2(uint64_t *extents, uint64_t *slot_bytes, uint64_t *refused, uint64_t *vmas, uint64_t *vma_limit)
{
	pthread_mutex_lock(&g_lk);
	const uint64_t sb = g_alloc_sum;
	*extents = g_ext_n;
	*vmas = g_vmas;
	*vma_limit = g_map_limit;
	pthread_mutex_unlock(&g_lk);
	*slot_bytes = sb;
	*refused = atomic_load(&g_refused);
}

/* fault hook (signal context): SIGBUS on a window page = the host file shrank; read zeros from now on */
static int dax_sigbus_hook(int sig, void *vsi, void *uc)
{
	siginfo_t *si = vsi;
	(void)uc;
	if (sig != SIGBUS || !g_size)
		return 0;
	uint8_t *a = si->si_addr;
	if (a < g_va || a >= g_va + g_size)
		return 0;
	uint8_t *pg = (uint8_t *)((uintptr_t)a & ~(uintptr_t)(g_hpage - 1));
	if (mmap(pg, g_hpage, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) == MAP_FAILED)
		return 0;
	atomic_fetch_add(&g_sigbus, 1);
	static const char m[] = "xnu-um dax: SIGBUS on a DAX window page (host file shrank): zero page mapped\n";
	write(2, m, sizeof(m) - 1);
	return 1;
}
