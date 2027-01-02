/*
 * xnu-um host runtime: guest RAM (one memfd mapped at physmap) and kernel VA helpers (kmem_*).
 *
 * RAM layout ("physical" addresses as seen by the kernel):
 *   [phys_base, boot_end)        kernel image + host-loaded kexts (bump allocator, um_phys_boot_alloc)
 *   [boot_end, avail_end)        free for the kernel's own allocator
 *   [avail_end, phys_base+size)  host-reserved (device rings, um_phys_host_alloc, growing down from the top), at most
 *                                --host-mem; main.c shrinks it to the registered devices' shm
 *                                (um_phys_host_fit) before the kernel learns avail_end
 * The kernel learns boot_end/avail_end from boot-args (um_phys_free=, um_phys_avail_end=).
 *
 * Kernel VA (x86_64): the whole window [UM_KWIN_BASE, UM_KWIN_END) is reserved
 * PROT_NONE at startup (MAP_FIXED_NOREPLACE, so nothing else in the process can land there).
 * The kernel image (at its link address UM_KIMAGE_BASE), host-loaded kexts (just above the image)
 * and every kmem_reserve are carved out of it by a first-fit range allocator; nothing is ever
 * released (hostops has no kmem_release). kmem_reserve is first-fit from UM_KWIN_BASE, so the
 * kernel's first reservation gets the 2 GiB kext basement [UM_KWIN_BASE, UM_KIMAGE_BASE);
 * the host itself never places anything there. On arm64 there is no window: reservations are
 * plain host mmaps.
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#define _GNU_SOURCE
#include "runtime_int.h"
#include "inproc.h"
#include <errno.h>
#include <fcntl.h>
#include <linux/userfaultfd.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>
#include "iplk.h"
#include "um_falloc.h"

static int g_fd = -1;
static uint8_t *g_map;
static uint64_t g_base, g_size, g_boot_next, g_avail_end, g_host_next;
static uint64_t g_hpage;
static uint64_t g_img_end;            /* end of the images the host loaded: not in the table, mapped in every process */
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;

/* VA ranges the kernel may remap/protect: kmem reservations and kernel-image mappings */
#define MAX_KRANGES 4096
static struct { uint64_t lo, hi; } g_kr[MAX_KRANGES];
static unsigned g_nkr;

int um_physmem_fd(void) { return g_fd; }
/* 0 or the Linux error */
static int um_ram_punch(uint64_t off, uint64_t len)
{
	return UM_IP_LK(LK_PUNCH, 0, um_fpunch(g_fd, off, len));
}
void *um_physmem_map(void) { return g_map; }
uint64_t um_physmem_base(void) { return g_base; }
uint64_t um_physmem_size(void) { return g_size; }
uint64_t um_phys_boot_end(void) { return g_boot_next; }
uint64_t um_phys_avail_end(void) { return g_avail_end; }

static uint64_t rup(uint64_t v, uint64_t a) { return (v + a - 1) & ~(a - 1); }

/* ---------------- kernel VA window (x86_64 and aarch64, same UM_KWIN_* values) ---------------- */
static int g_kwin_on;
#define MAX_CLAIMS 8192
static struct { uint64_t lo, hi; } g_cl[MAX_CLAIMS]; /* sorted by lo, disjoint */
static unsigned g_ncl;

int um_kwin_init(void)
{
#if defined(__x86_64__) || defined(__aarch64__)
	/* aarch64: the window ends at 0x180_0000_0000 (> 2^40), so a host with a 39-bit user VA fails here (ENOMEM) */
	uint64_t len = UM_KWIN_END - UM_KWIN_BASE;
	void *p = mmap((void *)(uintptr_t)UM_KWIN_BASE, len, PROT_NONE,
	               MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED_NOREPLACE, -1, 0);
	if (p == MAP_FAILED)
		return -errno;
	if (p != (void *)(uintptr_t)UM_KWIN_BASE) { /* pre-4.17 kernels ignore MAP_FIXED_NOREPLACE */
		munmap(p, len);
		return -EEXIST;
	}
	g_kwin_on = 1;
#endif
	return 0;
}

int um_kwin_enabled(void) { return g_kwin_on; }

/* caller holds g_lock. 1 if [a, a+size) is inside the window and unclaimed */
static int kwin_free_at(uint64_t a, uint64_t size)
{
	if (a < UM_KWIN_BASE || a + size > UM_KWIN_END || a + size < a)
		return 0;
	for (unsigned i = 0; i < g_ncl; i++)
		if (a < g_cl[i].hi && g_cl[i].lo < a + size)
			return 0;
	return 1;
}

static int kwin_insert(uint64_t a, uint64_t size)
{
	if (g_ncl >= MAX_CLAIMS)
		return -1;
	unsigned i = 0;
	while (i < g_ncl && g_cl[i].lo < a)
		i++;
	memmove(&g_cl[i + 1], &g_cl[i], (g_ncl - i) * sizeof(g_cl[0]));
	g_cl[i].lo = a;
	g_cl[i].hi = a + size;
	g_ncl++;
	return 0;
}

/* first fit at or above 'from' */
static uint64_t kwin_fit(uint64_t from, uint64_t size, uint64_t align)
{
	uint64_t cand = rup(from < UM_KWIN_BASE ? UM_KWIN_BASE : from, align);
	for (unsigned i = 0; i < g_ncl; i++) {
		if (g_cl[i].hi <= cand)
			continue;
		if (cand + size <= g_cl[i].lo)
			break;
		cand = rup(g_cl[i].hi, align);
	}
	return cand + size <= UM_KWIN_END && cand + size > cand ? cand : 0;
}

/* claim size bytes in the window: exactly at hint (exact), else at/after hint, else anywhere */
static void *kwin_claim(uint64_t size, uint64_t align, uint64_t hint, int exact)
{
	uint64_t a = 0;
	pthread_mutex_lock(&g_lock);
	if (exact) {
		if (!(hint & (g_hpage - 1)) && kwin_free_at(hint, size))
			a = hint;
	} else {
		if (hint)
			a = kwin_fit(hint, size, align);
		if (!a)
			a = kwin_fit(UM_KWIN_BASE, size, align);
	}
	if (a && kwin_insert(a, size))
		a = 0;
	pthread_mutex_unlock(&g_lock);
	return (void *)(uintptr_t)a;
}

/* ---------------- slide window (guest-physical, RAM-backed, after the DAX window) ----------------
 * [g_slide_pa, g_slide_pa + g_slide_size) is backed by the RAM memfd at [g_slide_off, ...) (g_slide_off = RAM size),
 * mapped RW in the physmap right after the DAX window's VA, so phystokv stays linear. The kernel learns it from
 * um_slide_base/um_slide_size and puts the shared region's slid pages there; skas maps window pa read-only into the
 * stubs (um_skas_set_slide). Sparse: nothing is allocated until the kernel writes a page. Inert for a kernel that
 * does not read the boot-args (it never touches pa beyond RAM). XNU_UM_SLIDE=0: no window; XNU_UM_SLIDE_MB: size
 * (default 512). */
static uint64_t g_slide_pa, g_slide_size, g_slide_off;

static uint64_t slide_window_request(void)
{
	const char *e = getenv("XNU_UM_SLIDE");
	if (e && *e == '0')
		return 0;
	const char *m = getenv("XNU_UM_SLIDE_MB");
	uint64_t mb = m && *m ? strtoull(m, NULL, 0) : 512;   /* steady use 224-258 MiB (SMC V4) */
	if (mb == 0 || mb > (64ull << 10))
		return 0;
	return rup(mb << 20, 2ull << 20);
}

int um_slide_window(uint64_t *pa, uint64_t *size, uint64_t *memfd_off)
{
	*pa = g_slide_pa;
	*size = g_slide_size;
	*memfd_off = g_slide_off;
	return g_slide_size != 0;
}

static int in_slide(uint64_t pa, uint64_t len)
{
	return g_slide_size && pa >= g_slide_pa && len <= g_slide_size && pa - g_slide_pa <= g_slide_size - len;
}

int um_slide_pa_in_window(uint64_t pa, uint64_t len) { return len && in_slide(pa, len); }

static _Atomic uint64_t g_slide_discards, g_slide_discard_bytes;

int64_t um_slide_discard(uint64_t pa, uint64_t size)
{
	if (!size || !in_slide(pa, size) || ((pa | size) & (g_hpage - 1)))
		return -UM_DARWIN_EINVAL;
	const int e = um_ram_punch(g_slide_off + (pa - g_slide_pa), size);
	if (e)
		return um_err(e);
	atomic_fetch_add(&g_slide_discards, 1);
	atomic_fetch_add(&g_slide_discard_bytes, size);
	return 0;
}

/* ---------------- GPU memory window (own memfd, after the slide window) ----------------
 * [g_gpu_pa, g_gpu_pa + g_gpu_size) is the kernel's GPU allocator range (boot_ext.gpu_base/gpu_size), and
 * [g_gpu_pa + g_gpu_size, g_gpu_end) the host part for device shared windows (um_gpu_host_alloc, UM_DEV_SHM_GPU).
 * Both are backed by g_gfd ("xnu-um-gpu") at offset pa - g_gpu_pa and mapped RW linearly in the physmap after the
 * slide window. It is the only guest memory a helper process may receive: never guest RAM.
 * Sparse; XNU_UM_GPU_MB (default 512, 0 = off), XNU_UM_GPU_HOST_MB (default 32). */
static int g_gfd = -1;
static uint64_t g_gpu_pa, g_gpu_size, g_gpu_end, g_gpu_host_next;

static uint64_t env_mb(const char *name, uint64_t dflt, uint64_t max)
{
	const char *m = getenv(name);
	uint64_t mb = m && *m ? strtoull(m, NULL, 0) : dflt;
	return mb > max ? 0 : rup(mb << 20, 2ull << 20);
}

int um_gpu_window(uint64_t *pa, uint64_t *size, int *memfd)
{
	*pa = g_gpu_pa;
	*size = g_gpu_end - g_gpu_pa;
	*memfd = g_gfd;
	return g_gfd >= 0 && g_gpu_end > g_gpu_pa;
}

int um_gpu_kernel_window(uint64_t *pa, uint64_t *size)
{
	*pa = g_gpu_size ? g_gpu_pa : 0;
	*size = g_gpu_size;
	return g_gpu_size != 0;
}

static int in_gpu(uint64_t pa, uint64_t len)
{
	return g_gfd >= 0 && len && pa >= g_gpu_pa && pa < g_gpu_end && len <= g_gpu_end - pa;
}

int um_gpu_pa_in_window(uint64_t pa, uint64_t len) { return in_gpu(pa, len); }

uint64_t um_gpu_host_alloc(uint64_t size, uint64_t align)
{
	if (g_gfd < 0 || !size)
		return 0;
	pthread_mutex_lock(&g_lock);
	uint64_t pa = rup(g_gpu_host_next, align < 0x4000 ? 0x4000 : align);
	if (pa + size > g_gpu_end || pa + size < pa) {
		pthread_mutex_unlock(&g_lock);
		return 0;
	}
	g_gpu_host_next = rup(pa + size, 0x4000);
	pthread_mutex_unlock(&g_lock);
	return pa; /* never handed out before and never freed: the memfd pages read zero without being allocated */
}

int64_t um_gpu_discard(uint64_t pa, uint64_t size)
{
	if (!in_gpu(pa, size) || ((pa | size) & (g_hpage - 1)))
		return -UM_DARWIN_EINVAL;
	const int e = um_fpunch(g_gfd, pa - g_gpu_pa, size);
	return e ? um_err(e) : 0;
}

void um_gpu_window_log(void)
{
	if (atomic_load(&g_slide_discards))
		um_log("slide window: %llu discards gave back %llu KiB",
		       (unsigned long long)atomic_load(&g_slide_discards),
		       (unsigned long long)atomic_load(&g_slide_discard_bytes) >> 10);
	struct stat st;
	if (g_gfd < 0 || fstat(g_gfd, &st))
		return;
	um_log("gpu window: kernel %#llx+%#llx, host part %llu/%llu KiB used, memfd %llu KiB allocated",
	       (unsigned long long)g_gpu_pa, (unsigned long long)g_gpu_size,
	       (unsigned long long)(g_gpu_host_next - g_gpu_pa - g_gpu_size) >> 10,
	       (unsigned long long)(g_gpu_end - g_gpu_pa - g_gpu_size) >> 10, (unsigned long long)st.st_blocks / 2);
}

static uint64_t gpu_window_open(uint64_t want)
{
	if (!want)
		return 0;
	g_gfd = memfd_create("xnu-um-gpu", MFD_ALLOW_SEALING); /* no CLOEXEC: stubs map it, like the RAM memfd */
	if (g_gfd >= 0 && !ftruncate(g_gfd, (off_t)want)) {
		if (fcntl(g_gfd, F_ADD_SEALS, F_SEAL_SHRINK))
			um_log("gpu memfd: F_SEAL_SHRINK failed (%s); udmabuf export unavailable", strerror(errno));
		return want;
	}
	um_log("gpu window off: memfd: %s", strerror(errno));
	if (g_gfd >= 0)
		close(g_gfd);
	g_gfd = -1;
	return 0;
}

/* ---------------- PCI slot memory window (the slot device's own memfd, below RAM) ----------------
 * With --pci-slot on x86_64, the window is guest pa [PCIMEM_PA, PCIMEM_PA + PCIMEM_WIN) = the slot's
 * pref window, below 4 GiB and below RAM (macOS's PCI configurator places no BAR above 4 GiB when CPUID reports a
 * VMM). Its VA is physmap - (phys_base - PCIMEM_PA), the VA XNU's own linear phystokv (physmap_base + pa) gives: the
 * physmap reservation starts that much lower, and the lead stays PROT_NONE, so no other mapping can land there and
 * VA -> pa stays exact. RAM keeps its VA (the physmap itself). The window stays PROT_NONE until the slot attaches the
 * device's memfd (um_pcimem_attach): RW at the window base, len = the BAR. The runtime never creates, grows or
 * empties that memfd: it is the device's (sealed SHRINK+SEAL, on tmpfs: umpci_host.c), and the slot empties it once
 * the device has ended. Never executable. Outside the window clamp: the exit report counts its pages (st_blocks), and
 * the cgroup peak counts them too.
 * Fast mode, only with XNU_UM_INPROC_PCIMEM=1 (default 0): the physmap has a fixed place right above the kernel
 * window, so the lead cannot go below it. The reservation stays at IP_PHYS and RAM starts pci_lead above it. Guest
 * processes get the window as they get the RAM: attached before the first one is cloned, and key_all (inproc.c)
 * gives it the kernel's key with everything else in [UM_KWIN_BASE, IP_END), the PROT_NONE lead included. A task's
 * own mappings are made by skas where XNU's pmap says. Without the switch the layout is the one without a slot,
 * and the slot must not offer the BAR (um_pcimem_ip_ok). */
#define PCIMEM_WIN       (1ull << 30)
#define PCIMEM_PA        0x80000000ull   /* = pcislot_module.c's default pref window */
static uint64_t g_pci_pa, g_pci_len;
static uint8_t *g_pci_va;
static int g_pci_fd = -1;
static int g_pci_want;

int um_pcimem_ip_ok(void)
{
	if (!um_ip_on)
		return 1;
	const char *e = getenv("XNU_UM_INPROC_PCIMEM");
	return e && e[0] == '1' && !e[1];
}
/* before um_physmem_init (runtime.c: when --pci-slot is given) */
void um_pcimem_request(int on) { g_pci_want = on && um_pcimem_ip_ok(); }

int um_pcimem_reserved(uint64_t *pa, uint64_t *size)
{
	*pa = g_pci_va ? g_pci_pa : 0;
	*size = g_pci_va ? PCIMEM_WIN : 0;
	return g_pci_va != NULL;
}

int um_pcimem_window(uint64_t *pa, uint64_t *size, int *memfd)
{
	*pa = g_pci_pa;
	*size = g_pci_len;
	*memfd = g_pci_fd;
	return g_pci_fd >= 0 && g_pci_len != 0;
}

static int in_pci(uint64_t pa, uint64_t len)
{
	return g_pci_fd >= 0 && len && pa >= g_pci_pa && pa - g_pci_pa < g_pci_len && len <= g_pci_len - (pa - g_pci_pa);
}

int um_pcimem_pa_in_window(uint64_t pa, uint64_t len) { return in_pci(pa, len); }

/* Once, at install time (before skas installs, so every stub inherits the fd; before the kernel runs). The caller
   keeps memfd open for the whole run. 0 or -errno. */
int um_pcimem_attach(int memfd, uint64_t len)
{
	if (!g_pci_va || g_pci_fd >= 0 || memfd < 0 || !len || len > PCIMEM_WIN || (len & (g_hpage - 1)))
		return -EINVAL;
	if (mmap(g_pci_va, len, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_NORESERVE | MAP_FIXED, memfd, 0) == MAP_FAILED)
		return -errno;
	/* a new mapping loses MADV_DONTDUMP: set it again; the coredump filter covers the default case */
	if (madvise(g_pci_va, len, MADV_DONTDUMP))
		um_log("pci memory window: MADV_DONTDUMP failed (%s)", strerror(errno));
	g_pci_len = len;
	g_pci_fd = memfd;
	return 0;
}

/* ---------------- native window (own memfd, after the GPU window) ----------------
 * [g_nat_pa, g_nat_pa + g_nat_size) is backed by g_nfd ("xnu-um-nat") at offset pa - g_nat_pa and mapped RW linearly
 * in the physmap. Stubs map it MAP_SHARED (skas STUB_FD_NAT), so a task's first touch is a host page fault with no
 * XNU event. Ranges are handed out by a first-fit extent allocator (offsets into the window, page granular); freeing
 * punches the pages. The memfd is sparse: host memory is only what tasks and the kernel touched. */
#define NAT_MAX_EXTENTS 65536
static int g_nfd = -1;
static uint8_t *g_nat_va;
static uint64_t g_nat_pa, g_nat_size;
static struct { uint64_t lo, hi; } g_nx[NAT_MAX_EXTENTS];   /* free extents, sorted, disjoint, not adjacent */
static unsigned g_nnx;
static pthread_mutex_t g_nat_lock = PTHREAD_MUTEX_INITIALIZER;   /* the extents, and a punch of freed ones */
static _Atomic uint64_t g_nat_allocs, g_nat_frees, g_nat_bytes, g_nat_live, g_nat_discards;
#if defined(__aarch64__)
#define NAT_KPAGE 16384u   /* arm64 XNU kernel pages */
#else
#define NAT_KPAGE 4096u
#endif

static uint64_t nat_window_open(uint64_t want)
{
	if (!want)
		return 0;
	if (g_hpage > NAT_KPAGE) {   /* 64K hosts: um_nat_mincore/discard work per kernel page (docs/arm64.md) */
		um_log("native window off: host page %llu > kernel page %u (unsupported)", (unsigned long long)g_hpage,
		       NAT_KPAGE);
		return 0;
	}
	g_nfd = memfd_create("xnu-um-nat", 0);   /* no CLOEXEC: stubs map it (the zygote dups it) */
	if (g_nfd >= 0 && !ftruncate(g_nfd, (off_t)want))
		return want;
	um_log("native window off: memfd: %s", strerror(errno));
	if (g_nfd >= 0)
		close(g_nfd);
	g_nfd = -1;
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

int64_t um_nat_alloc(uint64_t size, uint64_t *pa)
{
	if (!pa || !size || (size & (NAT_KPAGE - 1)) || !g_nat_size)
		return -UM_DARWIN_EINVAL;
	pthread_mutex_lock(&g_nat_lock);
	for (unsigned i = 0; i < g_nnx; i++) {
		if (g_nx[i].hi - g_nx[i].lo < size)
			continue;
		uint64_t off = g_nx[i].lo;
		g_nx[i].lo += size;
		if (g_nx[i].lo == g_nx[i].hi) {
			memmove(&g_nx[i], &g_nx[i + 1], (g_nnx - i - 1) * sizeof(g_nx[0]));
			g_nnx--;
		}
		pthread_mutex_unlock(&g_nat_lock);
		*pa = g_nat_pa + off;
		atomic_fetch_add(&g_nat_allocs, 1);
		atomic_fetch_add(&g_nat_live, size);
		return 0;   /* the range is a hole: it was never touched, or nat_free punched it */
	}
	pthread_mutex_unlock(&g_nat_lock);
	return -UM_DARWIN_ENOMEM;
}

/* punch [pa, pa + size) out of the native memfd: every mapping (physmap, stubs) reads zero afterwards */
static int64_t nat_punch(uint64_t pa, uint64_t size)
{
	const int e = um_fpunch(g_nfd, pa - g_nat_pa, size);
	return e ? um_err(e) : 0;
}

int64_t um_nat_free(uint64_t pa, uint64_t size)
{
	if (!nat_args_ok(pa, size))
		return -UM_DARWIN_EINVAL;
	const uint64_t lo = pa - g_nat_pa, hi = lo + size;
	pthread_mutex_lock(&g_nat_lock);
	unsigned i = 0;
	while (i < g_nnx && g_nx[i].hi <= lo)
		i++;
	/* the range must not overlap a free extent (double free) */
	if (i < g_nnx && g_nx[i].lo < hi) {
		pthread_mutex_unlock(&g_nat_lock);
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
			pthread_mutex_unlock(&g_nat_lock);
			return -UM_DARWIN_ENOMEM;   /* the range stays allocated (leaked to the window, not to the host) */
		}
		memmove(&g_nx[i + 1], &g_nx[i], (g_nnx - i) * sizeof(g_nx[0]));
		g_nx[i].lo = lo;
		g_nx[i].hi = hi;
		g_nnx++;
	}
	/* punch under the lock: a concurrent nat_alloc must not hand the range out before its pages are gone */
	int64_t r = nat_punch(pa, size);
	pthread_mutex_unlock(&g_nat_lock);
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

int64_t um_nat_mincore(uint64_t pa, uint64_t size, uint8_t *vec)
{
	if (!vec || !nat_args_ok(pa, size))
		return -UM_DARWIN_EINVAL;
	const uint64_t hp = g_hpage, per = NAT_KPAGE > hp ? NAT_KPAGE / hp : 1, nk = size / NAT_KPAGE;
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
	struct stat st;
	*allocs = atomic_load(&g_nat_allocs);
	*frees = atomic_load(&g_nat_frees);
	*live = atomic_load(&g_nat_live);
	*discards = atomic_load(&g_nat_discards);
	*alloc_bytes = g_nfd >= 0 && !fstat(g_nfd, &st) ? (uint64_t)st.st_blocks * 512 : 0;   /* host memory in use */
}

/* nat_resident: the window memfd's allocated bytes (shmem i_blocks: resident and swapped-out pages; holes and
   punched pages are not counted). One fstat, no scan, never blocks on I/O. 0 with no window. */
#define UM_DARWIN_EIO 5
int64_t um_nat_resident(void)
{
	struct stat st;
	if (g_nfd < 0)
		return 0;
	if (fstat(g_nfd, &st))
		return -UM_DARWIN_EIO;
	return (int64_t)st.st_blocks * 512;
}

/* cgroup v2 memory.max of this process's container (bytes), 0 = none or unreadable */
static uint64_t cgroup_memory_max(void)
{
	FILE *f = fopen("/sys/fs/cgroup/memory.max", "re");
	char b[32] = "";
	if (!f)
		return 0;
	if (!fgets(b, sizeof(b), f))
		b[0] = 0;
	fclose(f);
	return b[0] >= '0' && b[0] <= '9' ? strtoull(b, NULL, 10) : 0;
}

/* the slide window and the GPU window (kernel part gk + host part gh) are sparse shmem; together with the RAM
   they must stay under the container limit minus 512 MiB (helpers, page tables, the host's own memory), so a runaway
   in one window ends as ENOMEM-like exhaustion inside the guest (slide: stock pager path; GPU: allocation failure)
   rather than an OOM kill of the VM. Over budget: the host part stays, the rest is split between slide and gk in
   proportion to their requests, 2 MiB granular; a window left under 64 MiB is turned off. 1 if anything changed. */
int um_windows_clamp(uint64_t ram, uint64_t mx, uint64_t *slide, uint64_t *gk, uint64_t *gh)
{
	const uint64_t M2 = 2ull << 20, MIN = 64ull << 20, RES = 512ull << 20;
	uint64_t want = *slide + *gk + *gh;
	uint64_t budget = mx > ram + RES ? mx - ram - RES : 0;
	if (want <= budget)
		return 0;
	uint64_t s = *slide, k = *gk, h = *gk ? *gh : 0;
	uint64_t avail = budget > h ? budget - h : 0;
	uint64_t ns = s + k ? (uint64_t)((unsigned __int128)avail * s / (s + k)) & ~(M2 - 1) : 0;
	uint64_t nk = (avail - ns) & ~(M2 - 1);
	if (nk > k)
		nk = k;
	if (ns < MIN)
		ns = 0;
	if (nk < MIN)
		nk = 0;
	*slide = ns;
	*gk = nk;
	if (!nk)
		*gh = 0;
	return 1;
}

/* What the native window costs the container. Native pages come out of guest RAM 1:1 (the guest's
   balloon gives back a RAM page for each native page it uses), so the window is zero-sum against the RAM: only a
   native cap above the RAM can add memory, and only that part is charged. The window's VA size stays as requested
   (sparse, costs nothing). Returns the native size to open: nreq, or 0 when even the charge does not fit next to
   used (RAM + slide + GPU + 512 MiB reserve) under mx. */
uint64_t um_native_clamp(uint64_t ram, uint64_t mx, uint64_t used, uint64_t nreq, uint64_t cap)
{
	const uint64_t charge = cap > ram ? cap - ram : 0;
	if (!mx || !nreq || !charge)
		return nreq;
	const uint64_t left = mx > used ? mx - used : 0;
	return charge <= left ? nreq : 0;
}

int um_physmem_init(uint64_t base, uint64_t size, uint64_t host_mem)
{
	g_hpage = (uint64_t)sysconf(_SC_PAGESIZE);
	if (size < (64ull << 20) || (size & 0x3fff) || (base & 0x3fff) || host_mem >= size / 2)
		return -EINVAL;
	/* inherited by stub processes on purpose (no CLOEXEC). sealable, and sealed against shrinking once its
	   final size is set below (udmabuf needs F_SEAL_SHRINK). Hole punching (freerep) stays allowed; F_SEAL_GROW and
	   F_SEAL_WRITE are never set. */
	g_fd = memfd_create("xnu-um-ram", MFD_ALLOW_SEALING);
	if (g_fd < 0)
		return -errno;
	/* the DAX window's VA follows the physmap, so phystokv stays linear (dax.c).
	   the slide window follows the DAX window, backed by the RAM memfd past the RAM (offset = size). */
	int aligned = !((base + size) & ((2ull << 20) - 1));
	uint64_t win = aligned ? um_dax_window_request() : 0;
	uint64_t slide = aligned ? slide_window_request() : 0;
	/* the GPU window follows the slide window; kernel part + host part, one memfd of its own */
	uint64_t gk = aligned ? env_mb("XNU_UM_GPU_MB", 512, 64ull << 10) : 0;
	uint64_t gh = gk ? env_mb("XNU_UM_GPU_HOST_MB", 32, 4096) : 0;
	/* the native window follows the GPU window; its own memfd, sparse (XNU_UM_NAT_MB, default 1x RAM: native
	   pages stand in for guest anonymous memory, which the RAM already bounds) */
	uint64_t nreq = aligned ? env_mb("XNU_UM_NAT_MB", size >> 20, 1ull << 22) : 0;
	{   /* the sparse windows (shmem) must fit the container next to the RAM. The native window is zero-sum
	       against the RAM (um_native_clamp): only its cap above the RAM is charged, normally nothing. */
		const char *c = getenv("XNU_UM_WINDOW_CLAMP");
		uint64_t mx = c && *c == '0' ? 0 : cgroup_memory_max();
		uint64_t s0 = slide, k0 = gk, n0 = nreq;
		int ch = mx && um_windows_clamp(size, mx, &slide, &gk, &gh);
		if (mx && nreq) {
			/* the guest uses at most RAM/4 of native pages (XNU_UM_NAT_CAP_MB overrides) */
			const uint64_t cap = env_mb("XNU_UM_NAT_CAP_MB", (size >> 20) / 4, 1ull << 22);
			nreq = um_native_clamp(size, mx, size + slide + gk + gh + (512ull << 20), nreq, cap);
			ch |= nreq != n0;
		}
		if (ch)
			um_log("windows clamped to the container (memory.max %llu MiB - 512 - RAM %llu MiB): slide %llu -> %llu MiB, "
			       "gpu %llu -> %llu MiB, native %llu -> %llu MiB (XNU_UM_WINDOW_CLAMP=0: off)",
			       (unsigned long long)(mx >> 20), (unsigned long long)(size >> 20), (unsigned long long)(s0 >> 20),
			       (unsigned long long)(slide >> 20), (unsigned long long)(k0 >> 20), (unsigned long long)(gk >> 20),
			       (unsigned long long)(n0 >> 20), (unsigned long long)(nreq >> 20));
	}
	uint64_t gpu = gpu_window_open(gk && gh ? gk + gh : 0);
	if (!gpu)
		gk = gh = 0;
	/* the guest (um_native.c) wants base and size 2 MiB aligned; env_mb sizes are 2 MiB multiples, checked anyway */
	uint64_t nat = aligned && !((base + size + win + slide + gpu) & ((2ull << 20) - 1)) ? nat_window_open(nreq) : 0;
	if (ftruncate(g_fd, (off_t)(size + slide)))
		return -errno;
	/* the PCI slot's memory window, VA only, phys_base - PCIMEM_PA below the physmap (see um_pcimem_attach): the
	   reservation starts pci_lead lower; the physmap is r + pci_lead */
	uint64_t pci_lead = 0;
#if defined(__x86_64__)
	if (g_pci_want && base >= PCIMEM_PA + PCIMEM_WIN)
		pci_lead = base - PCIMEM_PA;
#endif
	const uint64_t span = pci_lead + size + win + slide + gpu + nat;
	/* fast mode: a fixed address shared by every process; normal mode: anywhere, as before fast mode existed */
	void *r = um_ip_on ? mmap((void *)IP_PHYS, span, PROT_NONE,
	                          MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED_NOREPLACE, -1, 0)
	                   : mmap(NULL, span, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
	if (r == MAP_FAILED && um_ip_on) {   /* fast mode: guest RAM must be at IP_PHYS, no second try elsewhere */
		const int e = errno;
		fprintf(stderr, "xnu-um: fast mode: guest RAM at its fixed address: %s\n", strerror(e));
		return -e;
	}
	if (r == MAP_FAILED && (win || slide || gpu || nat || pci_lead)) {
		win = slide = gpu = gk = gh = nat = pci_lead = 0;
		if (g_gfd >= 0)
			close(g_gfd);
		g_gfd = -1;
		if (g_nfd >= 0)
			close(g_nfd);
		g_nfd = -1;
		if (ftruncate(g_fd, (off_t)size))
			return -errno;
		r = mmap(NULL, size, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
	}
	if (r == MAP_FAILED)
		return -errno;
	void *p = mmap((uint8_t *)r + pci_lead, size, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_NORESERVE | MAP_FIXED, g_fd, 0);
	if (p == MAP_FAILED)
		return -errno;
	if (slide && mmap((uint8_t *)p + size + win, slide, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_NORESERVE | MAP_FIXED,
	                  g_fd, (off_t)size) == MAP_FAILED)
		return -errno;
	if (gpu && mmap((uint8_t *)p + size + win + slide, gpu, PROT_READ | PROT_WRITE,
	                MAP_SHARED | MAP_NORESERVE | MAP_FIXED, g_gfd, 0) == MAP_FAILED)
		return -errno;
	if (nat && mmap((uint8_t *)p + size + win + slide + gpu, nat, PROT_READ | PROT_WRITE,
	                MAP_SHARED | MAP_NORESERVE | MAP_FIXED, g_nfd, 0) == MAP_FAILED)
		return -errno;
	g_nat_va = nat ? (uint8_t *)p + size + win + slide + gpu : NULL;
	g_pci_va = pci_lead ? (uint8_t *)p - pci_lead : NULL;      /* = r: physmap + (PCIMEM_PA - phys_base) */
	g_pci_pa = pci_lead ? PCIMEM_PA : 0;
	g_nat_pa = nat ? base + size + win + slide + gpu : 0;
	g_nat_size = nat;
	if (nat) {
		g_nx[0].lo = 0;
		g_nx[0].hi = nat;
		g_nnx = 1;
	}
	g_gpu_pa = gpu ? base + size + win + slide : 0;
	g_gpu_size = gk;
	g_gpu_end = g_gpu_pa + gpu;
	g_gpu_host_next = g_gpu_pa + gk;
	if (fcntl(g_fd, F_ADD_SEALS, F_SEAL_SHRINK))
		um_log("guest RAM memfd: F_SEAL_SHRINK failed (%s); udmabuf export unavailable", strerror(errno));
	g_slide_pa = slide ? base + size + win : 0;
	g_slide_size = slide;
	g_slide_off = size;
	um_dax_window_init((uint8_t *)p + size, base + size, win);
	/* keep the sparse windows out of core dumps (a dump would read, and so allocate, every hole). The
	   process-wide coredump_filter (crash.c) is the main guard; this also covers XNU_UM_CORE_SHARED=1. Mappings
	   made later inside the range (DAX extents) are new VMAs and rely on the filter. */
	/* the DAX window's reservation is untouched PROT_NONE memory, which a dump skips anyway */
	uint64_t skip = um_dax_giveback() ? win : 0;
	if (madvise(p, size + win - skip, MADV_DONTDUMP) ||
	    (slide + gpu + nat && madvise((uint8_t *)p + size + win, slide + gpu + nat, MADV_DONTDUMP)))
		um_log("guest windows: MADV_DONTDUMP failed (%s)", strerror(errno));
	g_map = p;
	g_base = base;
	g_size = size;
	g_boot_next = base;
	g_avail_end = base + size - rup(host_mem, 0x4000);
	g_host_next = base + size;   /* host allocations grow down from the top of RAM */
	return 0;
}

/* shrink the host-reserved part to `need` bytes (rounded up to 2 MiB) once the devices are registered and
   before the kernel learns avail_end; the rest goes back to the kernel's RAM. Never grows the reservation and never
   goes below what is already handed out. Returns the new avail_end. */
uint64_t um_phys_host_fit(uint64_t need)
{
	pthread_mutex_lock(&g_lock);
	uint64_t top = g_base + g_size, want = rup(need, 2ull << 20);
	uint64_t end = want < top - g_base ? (top - want) & ~((2ull << 20) - 1) : g_avail_end;
	if (end > g_host_next)
		end = g_host_next & ~((2ull << 20) - 1);
	if (end > g_avail_end)
		g_avail_end = end;
	end = g_avail_end;
	pthread_mutex_unlock(&g_lock);
	return end;
}

uint64_t um_phys_boot_alloc(uint64_t size, uint64_t align)
{
	pthread_mutex_lock(&g_lock);
	uint64_t pa = rup(g_boot_next, align < 0x4000 ? 0x4000 : align);
	if (pa + size > g_avail_end || pa + size < pa) {
		pthread_mutex_unlock(&g_lock);
		return 0;
	}
	g_boot_next = rup(pa + size, 0x4000);
	pthread_mutex_unlock(&g_lock);
	return pa;
}

uint64_t um_phys_host_alloc(uint64_t size, uint64_t align)
{
	pthread_mutex_lock(&g_lock);
	const uint64_t a = align < 0x4000 ? 0x4000 : align;
	if (!size || rup(size, 0x4000) > g_host_next - g_avail_end) {
		pthread_mutex_unlock(&g_lock);
		return 0;
	}
	uint64_t pa = (g_host_next - rup(size, 0x4000)) & ~(a - 1);
	if (pa < g_avail_end) {
		pthread_mutex_unlock(&g_lock);
		return 0;
	}
	g_host_next = pa;
	pthread_mutex_unlock(&g_lock);
	memset(um_phys_to_host(pa), 0, size);
	return pa;
}

static void add_krange(uint64_t lo, uint64_t hi)
{
	pthread_mutex_lock(&g_lock);
	if (g_nkr < MAX_KRANGES) {
		g_kr[g_nkr].lo = lo;
		g_kr[g_nkr].hi = hi;
		__atomic_store_n(&g_nkr, g_nkr + 1, __ATOMIC_RELEASE); /* entries are append-only: readers need no lock */
	}
	pthread_mutex_unlock(&g_lock);
}

/* async-signal-safe (fault handler): is va kernel VA the host handed out? */
int um_kva_is_kernel(uint64_t va)
{
	if (g_kwin_on)
		return va >= UM_KWIN_BASE && va < UM_KWIN_END;
	unsigned n = __atomic_load_n(&g_nkr, __ATOMIC_ACQUIRE);
	for (unsigned i = 0; i < n; i++)
		if (va >= g_kr[i].lo && va < g_kr[i].hi)
			return 1;
	return 0;
}

/* lock-free, same answer as before: g_kr is append-only and add_krange publishes each entry with a release store of
   g_nkr, so callers with interrupts off or under a kernel spin lock (kmem_protect from the kcview #GP / write-fault
   path) never wait on g_lock. Unlike in_krange_nolock it checks only the handed-out ranges, also with the window on. */
static int in_krange(uint64_t va, uint64_t size)
{
	if (va + size < va)
		return 0;
	const unsigned n = __atomic_load_n(&g_nkr, __ATOMIC_ACQUIRE);
	for (unsigned i = 0; i < n; i++)
		if (va >= g_kr[i].lo && va + size <= g_kr[i].hi)
			return 1;
	return 0;
}

/* reserve VA (PROT_NONE), aligned, optionally exactly at (exact) / near hint */
static void *reserve(uint64_t size, uint64_t align, void *hint, int exact)
{
	if (align < g_hpage)
		align = g_hpage;
	if (g_kwin_on) /* the window is already PROT_NONE */
		return kwin_claim(size, align, (uint64_t)(uintptr_t)hint, exact);
	if (exact) {
		void *p = mmap(hint, size, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED_NOREPLACE, -1, 0);
		if (p != MAP_FAILED && p != hint) {
			munmap(p, size);
			p = MAP_FAILED;
		}
		return p == MAP_FAILED ? NULL : p;
	}
	int fl = MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE;
	if (hint && !((uintptr_t)hint & (align - 1))) {
		void *p = mmap(hint, size, PROT_NONE, fl | MAP_FIXED_NOREPLACE, -1, 0);
		if (p != MAP_FAILED)
			return p;
	}
	uint64_t total = size + align;
	uint8_t *p = mmap(hint, total, PROT_NONE, fl, -1, 0);
	if (p == MAP_FAILED)
		return NULL;
	uintptr_t a = rup((uintptr_t)p, align);
	if (a > (uintptr_t)p)
		munmap(p, a - (uintptr_t)p);
	if ((uintptr_t)p + total > a + size)
		munmap((void *)(a + size), (uintptr_t)p + total - (a + size));
	return (void *)a;
}

/* loader alloc callback. ctx != NULL (any non-NULL pointer, e.g. &um_alloc_exact): the image must
   be placed exactly at hint (its link address) or the load fails */
const int um_alloc_exact = 1;

void *um_phys_image_alloc(void *ctx, uint64_t size, uint64_t align, void *hint, uint64_t *pa)
{
	int exact = ctx != NULL && hint != NULL;
	size = rup(size, 0x4000);
	uint64_t p = um_phys_boot_alloc(size, align);
	if (!p)
		return NULL;
	void *va = reserve(size, align, hint, exact);
	if (!va)
		return NULL;
	if (mmap(va, size, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, g_fd, (off_t)(p - g_base)) == MAP_FAILED)
		return NULL;
	add_krange((uint64_t)(uintptr_t)va, (uint64_t)(uintptr_t)va + size);
	if ((uint64_t)(uintptr_t)va + size > g_img_end)
		g_img_end = (uint64_t)(uintptr_t)va + size;
	*pa = p;
	return va;
}

/* Image pages the loader maps from the image file (um_image.frun, um_load_opts.share_file): the physmap alias
   of their boot-range pages gets the same file bytes, read-only (a write through physmap faults instead of silently
   diverging from the image VA), and the guest-RAM pages behind them are punched out of the memfd. The boot range is
   never handed to the kernel's allocator (um_vm_init.c: not managed), so nothing else lives there. */
int um_phys_alias_file(int fd, uint64_t pa, uint64_t len, uint64_t fileoff)
{
	if (pa < g_base || pa + len > g_boot_next || ((pa | len | fileoff) & (g_hpage - 1)))
		return -EINVAL;
	if (mmap(g_map + (pa - g_base), len, PROT_READ, MAP_PRIVATE | MAP_FIXED, fd, (off_t)fileoff) == MAP_FAILED)
		return -errno;
	return -um_ram_punch(pa - g_base, len);
}

static int prot_of(uint32_t p)
{
	return ((p & UM_PROT_READ) ? PROT_READ : 0) | ((p & UM_PROT_WRITE) ? PROT_WRITE : 0) |
	       ((p & UM_PROT_EXEC) ? PROT_EXEC : 0);
}

static void *op_kmem_reserve(uint64_t size, uint64_t align)
{
	if (!size || (align & (align - 1)))
		return NULL;
	size = rup(size, g_hpage);
	void *va = reserve(size, align, NULL, 0);
	if (va)
		add_krange((uint64_t)(uintptr_t)va, (uint64_t)(uintptr_t)va + size);
	return va;
}

int64_t um_ip_hf_range_ok(uint64_t v, uint64_t size) { return !((v | size) & (g_hpage - 1)) && in_krange(v, size); }
/* inproc: where guest-physical pa lives: a file and an offset. For the fault handler */
int um_ip_backing(uint64_t pa, int *fd, uint64_t *off)
{
	if (pa >= g_base && pa < g_base + g_size) {
		*off = pa - g_base;
		*fd = g_fd;
	} else if (in_slide(pa, 4096)) {
		*off = g_slide_off + (pa - g_slide_pa);
		*fd = g_fd;
	} else if (in_gpu(pa, 4096)) {
		*fd = g_gfd;
		*off = pa - g_gpu_pa;
	} else if (in_pci(pa, 4096)) {
		*fd = g_pci_fd;
		*off = pa - g_pci_pa;
	} else if (um_ip_on && um_ip_hf_pa(pa, 4096, fd, off)) {   /* um_ip_on: 0 at build time outside the fast host */
		;                                       /* the heap file's window, at another kernel address */
	} else {
		struct um_dax_ref r;                    /* takes dax.c's lock: its holders touch no kernel memory */
		if (um_dax_lookup(pa, 4096, &r))
			return -1;
		*fd = r.fd;
		*off = r.foff;
	}
	return 0;
}

uint64_t um_ip_image_end(void) { return g_img_end; }
uint64_t um_ip_ram_va(uint64_t pa, uint64_t size)
{
	return pa >= g_base && size <= g_size && pa - g_base <= g_size - size ? (uint64_t)(uintptr_t)g_map + (pa - g_base) : 0;
}

static int64_t op_kmem_map_phys(void *va, uint64_t pa, uint64_t size, uint32_t prot)
{
	uint64_t v = (uint64_t)(uintptr_t)va, off = 0;
	int fd = -1, had = 0;
	if ((v | pa | size) & (g_hpage - 1) || !size)
		return -UM_DARWIN_EINVAL;
	if (um_ip_hf(v)) {
		const int e = um_ip_hf_fill(v, pa, size, prot);
		return e ? um_err(e) : 0;
	}
	uint64_t dpa, dsz;
	if (um_dax_window(&dpa, &dsz) && pa >= dpa && pa - dpa < dsz && in_krange(v, size)) {
		if (prot & UM_PROT_WRITE)
			return -13;                         /* Darwin EACCES: DAX pages are read-only */
		if (um_ip_on) {
			um_ip_premap(v, size, 1);
			um_ip_klock();
			(void)um_ip_kset(v, pa, size, prot, 1, 0, &had);
			const int64_t r = um_dax_map_at(va, pa, size, prot_of(prot));
			um_ip_kunlock();
			if (had)
				um_ip_zap(v, size);
			return r;
		}
		return um_dax_map_at(va, pa, size, prot_of(prot));
	}
	const int pci = in_pci(pa, size);           /* the slot device's memfd, at offset pa - g_pci_pa */
	if (pci && (prot & UM_PROT_EXEC))
		return -13;                                 /* Darwin EACCES: device memory is never executable */
	const int hfa = um_ip_on && um_ip_hf_pa(pa, size, &fd, &off);      /* the heap file's window elsewhere: swap I/O */
	if (hfa && (prot & UM_PROT_EXEC))
		return -13;                                 /* Darwin EACCES: never code */
	if (!(pci || in_gpu(pa, size) || in_slide(pa, size) || hfa ||
	      (pa >= g_base && pa + size <= g_base + g_size && pa + size > pa)) ||
	    !in_krange(v, size) || um_ip_backing(pa, &fd, &off))
		return -UM_DARWIN_EINVAL;
	if (um_ip_on) {
		um_ip_premap(v, size, 1);
		um_ip_klock();
		(void)um_ip_kset(v, pa, size, prot, 1, 0, &had);
	}
	const int bad = um_ip_on ? um_ip_kmmap(v, size, prot_of(prot), fd, off) :
	                mmap(va, size, prot_of(prot), MAP_SHARED | MAP_FIXED, fd, (off_t)off) == MAP_FAILED ? errno : 0;
	if (um_ip_on) {
		um_ip_kunlock();
		if (had)
			um_ip_zap(v, size);
	}
	return bad ? um_err(bad) : 0;
}

static int64_t kmem_unmap1(void *va, uint64_t size, int lazy)
{
	uint64_t v = (uint64_t)(uintptr_t)va;
	int had = 0;
	uint64_t lz = 0;
	if ((v | size) & (g_hpage - 1) || !in_krange(v, size))
		return -UM_DARWIN_EINVAL;
	if (um_ip_hf(v)) {
		const int e = um_ip_hf_punch(v, size);
		return e ? um_err(e) : 0;
	}
	if (um_ip_on) {
		um_ip_premap(v, size, 0);
		um_ip_klock();
		lz = um_ip_kset(v, 0, size, 0, 0, lazy, &had);
	}
	const int bad = mmap(va, size, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED | MAP_NORESERVE, -1, 0) == MAP_FAILED ? errno : 0;
	if (um_ip_on) {
		um_ip_kunlock();
		if (lz)
			um_ip_lz_wake(v, size, lz);
		if (had)
			um_ip_zap(v, size);
	}
	return bad ? um_err(bad) : 0;
}

static int64_t op_kmem_unmap(void *va, uint64_t size) { return kmem_unmap1(va, size, 0); }
int64_t um_kmem_unmap_lazy(void *va, uint64_t size) { return kmem_unmap1(va, size, 1); }
static int64_t op_kmem_protect(void *va, uint64_t size, uint32_t prot)
{
	uint64_t v = (uint64_t)(uintptr_t)va;
	if ((v | size) & (g_hpage - 1) || !in_krange(v, size))
		return -UM_DARWIN_EINVAL;
	if (um_ip_hf(v)) {
		um_log("heap file: protection change of %#llx + %#llx to %u refused", (unsigned long long)v, (unsigned long long)size, prot);
		return -UM_DARWIN_EINVAL;
	}
	const int img = v >= UM_KIMAGE_BASE && v < g_img_end;
	if (um_ip_on && !img) {
		/* the table first, then drop the range everywhere: the next touch maps it with the new protection */
		um_ip_klock();
		const int less = um_ip_kreprot(v, size, prot);
		const int bad = mmap(va, size, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED | MAP_NORESERVE, -1, 0) == MAP_FAILED ? errno : 0;
		um_ip_kunlock();
		if (less)
			um_ip_zap(v, size);
		return bad ? um_err(bad) : 0;
	}
	if (mprotect(va, size, prot_of(prot)))
		return um_err(errno);
	if (um_ip_on)
		um_ip_kprot(v, size, (uint32_t)prot_of(prot));
	return 0;
}

/* ---------------- lazy kernel mappings (one VMA, PTEs installed and zapped per page) ----------------
 * One userfaultfd in SIGBUS mode (UFFD_FEATURE_SIGBUS: a fault is never queued, the faulting thread gets SIGBUS,
 * which um_kfault_try routes to kfault like any other kernel fault) with UFFD_FEATURE_MINOR_SHMEM. A lazy range is
 * an ordinary MAP_SHARED memfd mapping registered MISSING|MINOR, so every page without a PTE faults:
 *   install = UFFDIO_CONTINUE (maps the page-cache page); a hole (EFAULT: no page) gets UFFDIO_ZEROPAGE, which puts
 *             a zero page into the memfd and maps it; a page that is already present (EEXIST) is skipped.
 *   zap     = MADV_DONTNEED (drops the PTEs; shared shmem keeps the page cache, so contents are kept).
 * No handler thread, no host lock: install and zap work from the VMA alone (no va -> pa table), so they are safe
 * with interrupts off. UFFD_USER_MODE_ONLY (Linux 5.11) is what lets an unprivileged process create the fd when
 * vm.unprivileged_userfaultfd = 0; without it (older kernel) the fd needs that sysctl = 1 or CAP_SYS_PTRACE. A host
 * syscall that touches an absent page gets EFAULT (never a fault); the kernel only passes present pages to hostops.
 * Unavailable (no userfaultfd, denied, seccomp, Linux < 5.14 for MINOR_SHMEM, XNU_UM_KMEM_LAZY=0): the three ops
 * return -ENOTSUP and the kernel uses kmem_map_phys. */
static int g_uffd = -1;
static char g_uffd_why[160] = "not initialised";
static _Atomic uint64_t g_lz_maps, g_lz_inst, g_lz_inst_pages, g_lz_zero_pages, g_lz_zaps, g_lz_zap_pages;
#define UM_DARWIN_ENOTSUP 45

static void lazy_init(void)
{
	if (g_uffd >= 0) { /* called again (tests): start over */
		close(g_uffd);
		g_uffd = -1;
	}
	/* never in fast mode: a fault there maps a whole chunk, also addresses for which nobody waited until the other processes had
	   dropped their old mapping (um_ip_premap) */
	const char *e = um_ip_on ? "0" : getenv("XNU_UM_KMEM_LAZY");
	if (e && !strcmp(e, "0")) {
		snprintf(g_uffd_why, sizeof g_uffd_why, "XNU_UM_KMEM_LAZY=0");
		return;
	}
	int fd = (int)syscall(SYS_userfaultfd, O_CLOEXEC | O_NONBLOCK | UFFD_USER_MODE_ONLY);
	int err = fd < 0 ? errno : 0;
	if (fd < 0 && err == EINVAL) /* pre-5.11: no UFFD_USER_MODE_ONLY */
		fd = (int)syscall(SYS_userfaultfd, O_CLOEXEC | O_NONBLOCK);
	if (fd < 0) {
		err = errno;
		snprintf(g_uffd_why, sizeof g_uffd_why, "userfaultfd: %s%s", strerror(err),
		         err == EPERM ? " (vm.unprivileged_userfaultfd=0 without UFFD_USER_MODE_ONLY, or a seccomp filter)" :
		         err == ENOSYS ? " (kernel without CONFIG_USERFAULTFD, or a seccomp filter)" : "");
		return;
	}
	struct uffdio_api api = { .api = UFFD_API, .features = UFFD_FEATURE_SIGBUS | UFFD_FEATURE_MINOR_SHMEM };
	if (ioctl(fd, UFFDIO_API, &api)) {
		snprintf(g_uffd_why, sizeof g_uffd_why, "UFFDIO_API(SIGBUS|MINOR_SHMEM): %s (needs Linux 5.14)",
		         strerror(errno));
		close(fd);
		return;
	}
	g_uffd = fd;
	snprintf(g_uffd_why, sizeof g_uffd_why, "userfaultfd SIGBUS+MINOR_SHMEM, features %#llx",
	         (unsigned long long)api.features);
}

int um_kmem_lazy_available(const char **why)
{
	if (why)
		*why = g_uffd_why;
	return g_uffd >= 0;
}

void um_kmem_lazy_log(void)
{
	if (g_uffd < 0)
		return;
	um_log("kmem lazy: %llu maps, %llu installs (%llu pages, %llu zero-filled), %llu zaps (%llu pages)",
	       (unsigned long long)atomic_load(&g_lz_maps), (unsigned long long)atomic_load(&g_lz_inst),
	       (unsigned long long)atomic_load(&g_lz_inst_pages), (unsigned long long)atomic_load(&g_lz_zero_pages),
	       (unsigned long long)atomic_load(&g_lz_zaps), (unsigned long long)atomic_load(&g_lz_zap_pages));
}

/* lock-free (install/zap may run with interrupts off): [va, va+size) inside the window or one kernel range */
static int in_krange_nolock(uint64_t va, uint64_t size)
{
	if (va + size < va)
		return 0;
	if (g_kwin_on)
		return va >= UM_KWIN_BASE && va + size <= UM_KWIN_END;
	unsigned n = __atomic_load_n(&g_nkr, __ATOMIC_ACQUIRE);
	for (unsigned i = 0; i < n; i++)
		if (va >= g_kr[i].lo && va + size <= g_kr[i].hi)
			return 1;
	return 0;
}

static int64_t op_kmem_map_lazy(void *va, uint64_t pa, uint64_t size, uint32_t prot)
{
	uint64_t v = (uint64_t)(uintptr_t)va;
	if (g_uffd < 0)
		return -UM_DARWIN_ENOTSUP;
	if ((v | pa | size) & (g_hpage - 1) || !size)
		return -UM_DARWIN_EINVAL;
	/* RAM only: the DAX window and anything outside RAM are refused */
	if (pa < g_base || pa + size > g_base + g_size || pa + size < pa || !in_krange(v, size))
		return -UM_DARWIN_EINVAL;
	/* PROT_NONE until registered: with the final prot, an access in between (copyio re-touching a page that pageout
	   is relazying at another pa) would fault the memfd page in silently, a host PTE behind the kernel's back */
	if (mmap(va, size, PROT_NONE, MAP_SHARED | MAP_FIXED, g_fd, (off_t)(pa - g_base)) == MAP_FAILED)
		return um_err(errno);
	struct uffdio_register r = { .range = { .start = v, .len = size },
	                             .mode = UFFDIO_REGISTER_MODE_MISSING | UFFDIO_REGISTER_MODE_MINOR };
	if (ioctl(g_uffd, UFFDIO_REGISTER, &r) ||
	    (r.ioctls & ((1ull << _UFFDIO_CONTINUE) | (1ull << _UFFDIO_ZEROPAGE))) !=
	        ((1ull << _UFFDIO_CONTINUE) | (1ull << _UFFDIO_ZEROPAGE))) {
		int e = errno ? errno : EOPNOTSUPP;
		/* never leave a plain (fault-on-demand) mapping behind: guards would become readable */
		mmap(va, size, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED | MAP_NORESERVE, -1, 0);
		return e == EINVAL ? -UM_DARWIN_ENOTSUP : um_err(e);
	}
	if (prot_of(prot) != PROT_NONE && mprotect(va, size, prot_of(prot))) {
		int e = errno;
		mmap(va, size, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED | MAP_NORESERVE, -1, 0);
		return um_err(e);
	}
	atomic_fetch_add(&g_lz_maps, 1);
	return 0;
}

static int64_t op_kmem_pte_install(void *va, uint64_t size)
{
	uint64_t v = (uint64_t)(uintptr_t)va, end = v + size;
	if (g_uffd < 0)
		return -UM_DARWIN_ENOTSUP;
	if ((v | size) & (g_hpage - 1) || !size || !in_krange_nolock(v, size))
		return -UM_DARWIN_EINVAL;
	uint64_t pages = 0, zeroed = 0;
	int stuck = 0;
	while (v < end) {
		struct uffdio_continue c = { .range = { .start = v, .len = end - v }, .mode = UFFDIO_CONTINUE_MODE_DONTWAKE };
		int rc = ioctl(g_uffd, UFFDIO_CONTINUE, &c);
		if (c.mapped > 0) {
			v += (uint64_t)c.mapped;
			pages += (uint64_t)c.mapped / g_hpage;
			stuck = 0;
			if (!rc)
				break;
			continue;
		}
		int e = rc ? errno : EIO;
		if (e == EAGAIN && ++stuck < 64) /* the mm is changing (another mmap in flight): retry */
			continue;
		if (e == EEXIST) { /* already present */
			v += g_hpage;
			stuck = 0;
			continue;
		}
		if (e == EFAULT && ++stuck < 64) { /* hole: no page in the memfd yet; zero-fill the run up to the next page */
			struct uffdio_zeropage z = { .range = { .start = v, .len = end - v },
			                             .mode = UFFDIO_ZEROPAGE_MODE_DONTWAKE };
			int zr = ioctl(g_uffd, UFFDIO_ZEROPAGE, &z);
			if (z.zeropage > 0) {
				v += (uint64_t)z.zeropage;
				zeroed += (uint64_t)z.zeropage / g_hpage;
				stuck = 0;
				if (!zr)
					break;
				continue;
			}
			int ze = zr ? errno : EIO;
			if (ze == EEXIST || ze == EAGAIN) /* a page appeared meanwhile, or the mm is changing: CONTINUE again */
				continue;
			e = ze;
		}
		atomic_fetch_add(&g_lz_inst, 1);
		atomic_fetch_add(&g_lz_inst_pages, pages + zeroed);
		atomic_fetch_add(&g_lz_zero_pages, zeroed);
		return um_err(e == ENOENT ? EINVAL : e); /* ENOENT: not a lazy range */
	}
	atomic_fetch_add(&g_lz_inst, 1);
	atomic_fetch_add(&g_lz_inst_pages, pages + zeroed);
	atomic_fetch_add(&g_lz_zero_pages, zeroed);
	return 0;
}

static int64_t op_kmem_pte_zap(void *va, uint64_t size)
{
	uint64_t v = (uint64_t)(uintptr_t)va;
	if (g_uffd < 0)
		return -UM_DARWIN_ENOTSUP;
	if ((v | size) & (g_hpage - 1) || !size || !in_krange_nolock(v, size))
		return -UM_DARWIN_EINVAL;
	if (madvise(va, size, MADV_DONTNEED))
		return um_err(errno);
	atomic_fetch_add(&g_lz_zaps, 1);
	atomic_fetch_add(&g_lz_zap_pages, size / g_hpage);
	return 0;
}

static void op_icache_sync(void *va, uint64_t size)
{
	__builtin___clear_cache((char *)va, (char *)va + size);
}

void um_mem_fill_ops(struct um_hostops *ops)
{
	ops->kmem_reserve = op_kmem_reserve;
	ops->kmem_map_phys = op_kmem_map_phys;
	ops->kmem_unmap = op_kmem_unmap;
	ops->kmem_protect = op_kmem_protect;
	ops->icache_sync = op_icache_sync;
	/* always filled (the kernel tests for NULL); -ENOTSUP when userfaultfd is not usable */
	lazy_init();
	ops->kmem_map_lazy = op_kmem_map_lazy;
	ops->kmem_pte_install = op_kmem_pte_install;
	ops->kmem_pte_zap = op_kmem_pte_zap;
	if (um_verbose || g_uffd < 0)
		um_log("kmem_map_lazy: %s: %s", g_uffd >= 0 ? "on" : "off, kernel uses kmem_map_phys", g_uffd_why);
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
