/* xnu-um host runtime: lazy kernel mappings, which need userfaultfd of Linux.
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent */
#define _GNU_SOURCE
#include "runtime_int.h"
#include "inproc.h"
#include "mem_int.h"
#include "os.h"
#include <errno.h>
#include <fcntl.h>
#include <linux/userfaultfd.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>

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
	/* never in fast mode: a fault there maps a whole chunk, also addresses for which nobody waited until the other
	   processes had dropped their old mapping (um_ip_premap) */
	const char *e = um_ip_on ? "0" : getenv("XNU_UM_KMEM_LAZY");
	if (e && !strcmp(e, "0")) {
		snprintf(g_uffd_why, sizeof g_uffd_why, "%s", um_ip_on ? "fast mode" : "XNU_UM_KMEM_LAZY=0");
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

static int64_t UM_HCALL op_kmem_map_lazy(void *va, uint64_t pa, uint64_t size, uint32_t prot)
{
	uint64_t v = (uint64_t)(uintptr_t)va;
	if (g_uffd < 0)
		return -UM_DARWIN_ENOTSUP;
	if ((v | pa | size) & (os_page_size() - 1) || !size)
		return -UM_DARWIN_EINVAL;
	/* RAM only: the DAX window and anything outside RAM are refused */
	const uint64_t base = um_physmem_base();
	if (pa < base || pa + size > base + um_physmem_size() || pa + size < pa || !um_krange_holds(v, size))
		return -UM_DARWIN_EINVAL;
	/* PROT_NONE until registered: with the final prot, an access in between (copyio re-touching a page that pageout
	   is relazying at another pa) would fault the memfd page in silently, a host PTE behind the kernel's back */
	const int bad = os_ram_show(va, size, 0, um_physmem_fd(), pa - base);
	if (bad)
		return um_err(bad);
	struct uffdio_register r = { .range = { .start = v, .len = size },
	                             .mode = UFFDIO_REGISTER_MODE_MISSING | UFFDIO_REGISTER_MODE_MINOR };
	if (ioctl(g_uffd, UFFDIO_REGISTER, &r) ||
	    (r.ioctls & ((1ull << _UFFDIO_CONTINUE) | (1ull << _UFFDIO_ZEROPAGE))) !=
	        ((1ull << _UFFDIO_CONTINUE) | (1ull << _UFFDIO_ZEROPAGE))) {
		int e = errno ? errno : EOPNOTSUPP;
		/* never leave a plain (fault-on-demand) mapping behind: guards would become readable */
		os_empty(va, size);
		return e == EINVAL ? -UM_DARWIN_ENOTSUP : um_err(e);
	}
	const int e = prot_of(prot) ? os_protect(va, size, prot_of(prot)) : 0;
	if (e) {
		os_empty(va, size);
		return um_err(e);
	}
	atomic_fetch_add(&g_lz_maps, 1);
	return 0;
}

static int64_t UM_HCALL op_kmem_pte_install(void *va, uint64_t size)
{
	uint64_t v = (uint64_t)(uintptr_t)va, end = v + size;
	if (g_uffd < 0)
		return -UM_DARWIN_ENOTSUP;
	if ((v | size) & (os_page_size() - 1) || !size || !um_kwin_holds(v, size))
		return -UM_DARWIN_EINVAL;
	uint64_t pages = 0, zeroed = 0;
	int stuck = 0;
	while (v < end) {
		struct uffdio_continue c = { .range = { .start = v, .len = end - v }, .mode = UFFDIO_CONTINUE_MODE_DONTWAKE };
		int rc = ioctl(g_uffd, UFFDIO_CONTINUE, &c);
		if (c.mapped > 0) {
			v += (uint64_t)c.mapped;
			pages += (uint64_t)c.mapped / os_page_size();
			stuck = 0;
			if (!rc)
				break;
			continue;
		}
		int e = rc ? errno : EIO;
		if (e == EAGAIN && ++stuck < 64) /* the mm is changing (another mmap in flight): retry */
			continue;
		if (e == EEXIST) { /* already present */
			v += os_page_size();
			stuck = 0;
			continue;
		}
		if (e == EFAULT && ++stuck < 64) { /* hole: no page in the memfd yet; zero-fill the run up to the next page */
			struct uffdio_zeropage z = { .range = { .start = v, .len = end - v },
			                             .mode = UFFDIO_ZEROPAGE_MODE_DONTWAKE };
			int zr = ioctl(g_uffd, UFFDIO_ZEROPAGE, &z);
			if (z.zeropage > 0) {
				v += (uint64_t)z.zeropage;
				zeroed += (uint64_t)z.zeropage / os_page_size();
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

static int64_t UM_HCALL op_kmem_pte_zap(void *va, uint64_t size)
{
	uint64_t v = (uint64_t)(uintptr_t)va;
	if (g_uffd < 0)
		return -UM_DARWIN_ENOTSUP;
	if ((v | size) & (os_page_size() - 1) || !size || !um_kwin_holds(v, size))
		return -UM_DARWIN_EINVAL;
	if (madvise(va, size, MADV_DONTNEED))
		return um_err(errno);
	atomic_fetch_add(&g_lz_zaps, 1);
	atomic_fetch_add(&g_lz_zap_pages, size / os_page_size());
	return 0;
}

void um_lazy_fill_ops(struct um_hostops *ops)
{
	/* always filled (the kernel tests for NULL); -ENOTSUP when userfaultfd is not usable */
	lazy_init();
	ops->kmem_map_lazy = op_kmem_map_lazy;
	ops->kmem_pte_install = op_kmem_pte_install;
	ops->kmem_pte_zap = op_kmem_pte_zap;
	if (um_verbose || g_uffd < 0)
		um_log("kmem_map_lazy: %s: %s", g_uffd >= 0 ? "on" : "off, kernel uses kmem_map_phys", g_uffd_why);
}
