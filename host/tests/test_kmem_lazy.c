/*
 * xnu-um host: unit test of the lazy kernel mappings (mem/mem.c: kmem_map_lazy, kmem_pte_install,
 * kmem_pte_zap) and of the slide window (um_slide_window, physmap and kmem_map_phys of window pa). Runs the real mem.c against a 64 MiB guest RAM memfd in this process. Absent pages are detected
 * with a SIGBUS/SIGSEGV handler (the runtime routes these to kfault; here they only longjmp back).
 * If userfaultfd is not usable on this host, the behaviour checks are skipped (exit 0) after the -ENOTSUP check.
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#define _GNU_SOURCE
#include "runtime.h"
#include "runtime_int.h"
#include <errno.h>
#include <fcntl.h>
#include <setjmp.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

int um_kwin_init(void);
int um_physmem_init(uint64_t base, uint64_t size, uint64_t host_mem);
void um_mem_fill_ops(struct um_hostops *ops);

/* runtime.c stand-ins (this test links mem.c, dax.c and errno.c only) */
int um_verbose;
void um_log(const char *fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	fputs("xnu-um: ", stderr);
	vfprintf(stderr, fmt, ap);
	fputc('\n', stderr);
	va_end(ap);
}

/* dax.c registers its SIGBUS hook through crash.c; the window is off here (XNU_UM_DAX=0) */
void um_add_fault_hook(um_fault_hook_t hook)
{
	(void)hook;
}

static int g_checks, g_fail;
#define CHECK(c, ...) do { g_checks++; if (!(c)) { g_fail++; printf("FAIL %s:%d: ", __FILE__, __LINE__); \
	printf(__VA_ARGS__); printf("\n"); } } while (0)

static sigjmp_buf g_jb;
static volatile int g_sig;
static void on_fault(int sig, siginfo_t *si, void *uc)
{
	(void)si;
	(void)uc;
	g_sig = sig;
	siglongjmp(g_jb, 1);
}

/* 0 = read ok (value in *out), else the signal */
static int try_read(volatile uint64_t *p, uint64_t *out)
{
	g_sig = 0;
	if (sigsetjmp(g_jb, 1))
		return g_sig;
	*out = *p;
	return 0;
}

static int try_write(volatile uint64_t *p, uint64_t v)
{
	g_sig = 0;
	if (sigsetjmp(g_jb, 1))
		return g_sig;
	*p = v;
	return 0;
}

/* VMAs of /proc/self/maps that intersect [lo, hi) */
static int vmas_in(uint64_t lo, uint64_t hi)
{
	FILE *f = fopen("/proc/self/maps", "r");
	char line[512];
	int n = 0;
	while (f && fgets(line, sizeof line, f)) {
		unsigned long a, b;
		if (sscanf(line, "%lx-%lx", &a, &b) == 2 && a < hi && b > lo)
			n++;
	}
	if (f)
		fclose(f);
	return n;
}

static double now_us(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec * 1e6 + t.tv_nsec / 1e3;
}

int main(void)
{
	setenv("XNU_UM_DAX", "0", 1);
	setenv("XNU_UM_WINDOW_CLAMP", "0", 1); /* the windows are sparse and this test uses little: also in a small container */
	setenv("XNU_UM_GPU_MB", "64", 1);      /* 64 MiB kernel part + 4 MiB host part */
	setenv("XNU_UM_GPU_HOST_MB", "4", 1);
	struct sigaction sa = { 0 };
	sa.sa_sigaction = on_fault;
	sa.sa_flags = SA_SIGINFO | SA_NODEFER;
	sigaction(SIGBUS, &sa, NULL);
	sigaction(SIGSEGV, &sa, NULL);

	const uint64_t base = 0x800000000ull, ram = 64ull << 20;
	uint64_t pg = (uint64_t)sysconf(_SC_PAGESIZE);
	CHECK(um_kwin_init() == 0, "um_kwin_init");
	CHECK(um_physmem_init(base, ram, 0) == 0, "um_physmem_init");
	struct um_hostops ops;
	memset(&ops, 0, sizeof ops);

	/* the RAM memfd is sealed against shrinking only; hole punching (freerep) still works */
	{
		int seals = fcntl(um_physmem_fd(), F_GET_SEALS);
		CHECK(seals == F_SEAL_SHRINK, "RAM memfd seals = F_SEAL_SHRINK only (got %#x)", seals);
		struct stat st;
		fstat(um_physmem_fd(), &st);
		CHECK(ftruncate(um_physmem_fd(), st.st_size - (off_t)pg) == -1 && errno == EPERM, "shrink refused (EPERM)");
		*(volatile uint64_t *)um_phys_to_host(base + 3 * pg) = 7;
		CHECK(fallocate(um_physmem_fd(), FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, (off_t)(3 * pg), (off_t)pg) == 0 &&
		      *(volatile uint64_t *)um_phys_to_host(base + 3 * pg) == 0, "hole punch allowed and reads zero after");
	}

	/* slide window (default 512 MiB; DAX is off here, so it starts right after RAM) */
	uint64_t spa = 0, ssz = 0, soff = 0;
	CHECK(um_slide_window(&spa, &ssz, &soff) == 1, "slide window present by default");
	CHECK(spa == base + ram && ssz == (512ull << 20) && soff == ram, "slide window pa %#llx size %#llx off %#llx",
	      (unsigned long long)spa, (unsigned long long)ssz, (unsigned long long)soff);
	{
		struct stat st;
		CHECK(fstat(um_physmem_fd(), &st) == 0 && (uint64_t)st.st_size == ram + ssz, "memfd covers RAM + window");
		uint64_t blocks0 = (uint64_t)st.st_blocks;
		volatile uint64_t *sp = um_phys_to_host(spa + 5 * pg); /* linear physmap */
		*sp = 0x51de;
		uint64_t back = 0;
		CHECK(pread(um_physmem_fd(), &back, sizeof back, (off_t)(soff + 5 * pg)) == (ssize_t)sizeof back &&
		      back == 0x51de, "physmap write to the window lands at memfd offset RAM size + off");
		CHECK(fstat(um_physmem_fd(), &st) == 0 && (uint64_t)st.st_blocks - blocks0 <= 2 * (pg / 512) + 8,
		      "window is sparse (one page allocated)");
	}

	/* disabled: the ops exist and say -ENOTSUP (Darwin 45) */
	setenv("XNU_UM_KMEM_LAZY", "0", 1);
	um_mem_fill_ops(&ops);
	CHECK(ops.kmem_map_lazy && ops.kmem_pte_install && ops.kmem_pte_zap, "ops filled");
	void *v0 = ops.kmem_reserve(16 * pg, pg);
	CHECK(v0 != NULL, "kmem_reserve");
	CHECK(ops.kmem_map_lazy(v0, base + (8ull << 20), 16 * pg, UM_PROT_READ | UM_PROT_WRITE) == -45,
	      "disabled: map_lazy -ENOTSUP");
	CHECK(ops.kmem_pte_install(v0, pg) == -45 && ops.kmem_pte_zap(v0, pg) == -45, "disabled: install/zap -ENOTSUP");

	unsetenv("XNU_UM_KMEM_LAZY");
	um_mem_fill_ops(&ops);
	const char *why;
	if (!um_kmem_lazy_available(&why)) {
		printf("SKIP: userfaultfd not usable here (%s); %d checks, %d failures\n", why, g_checks, g_fail);
		return g_fail != 0;
	}
	printf("lazy: %s\n", why);

	/* RAM pages [8 MiB, 8 MiB + 256 pages) hold a pattern written through the physmap */
	const unsigned N = 256;
	uint64_t pa = base + (8ull << 20);
	uint8_t *phys = um_phys_to_host(pa);
	for (unsigned i = 0; i < N; i++)
		*(uint64_t *)(phys + i * pg) = 0xa5a5000000000000ull | i;
	uint8_t *va = ops.kmem_reserve(2 * N * pg, 2ull << 20);
	CHECK(va != NULL, "kmem_reserve 2N");
	uint64_t vlo = (uint64_t)(uintptr_t)va, x = 0;

	/* argument checks */
	CHECK(ops.kmem_map_lazy(va + 1, pa, pg, UM_PROT_READ) == -UM_DARWIN_EINVAL, "misaligned va");
	CHECK(ops.kmem_map_lazy(va, base + ram, pg, UM_PROT_READ) == -UM_DARWIN_EINVAL, "pa outside RAM");
	CHECK(ops.kmem_map_lazy((void *)0x1000, pa, pg, UM_PROT_READ) == -UM_DARWIN_EINVAL, "va not kernel");
	CHECK(ops.kmem_pte_install((void *)0x1000, pg) == -UM_DARWIN_EINVAL, "install: va not kernel");

	/* map: one VMA, nothing present */
	CHECK(ops.kmem_map_lazy(va, pa, N * pg, UM_PROT_READ | UM_PROT_WRITE) == 0, "map_lazy");
	CHECK(vmas_in(vlo, vlo + N * pg) == 1, "one VMA for the lazy range (got %d)", vmas_in(vlo, vlo + N * pg));
	CHECK(try_read((uint64_t *)va, &x) == SIGBUS, "absent page faults with SIGBUS (got %d)", g_sig);
	CHECK(try_read((uint64_t *)(va + 200 * pg), &x) == SIGBUS, "absent page 200 faults");

	/* install keeps contents; writes reach guest RAM */
	CHECK(ops.kmem_pte_install(va, 4 * pg) == 0, "install 0..3");
	int ok = 1;
	for (unsigned i = 0; i < 4; i++)
		ok &= try_read((uint64_t *)(va + i * pg), &x) == 0 && x == (0xa5a5000000000000ull | i);
	CHECK(ok, "installed pages read the RAM contents");
	CHECK(try_read((uint64_t *)(va + 4 * pg), &x) == SIGBUS, "page 4 still absent (guard)");
	CHECK(try_write((uint64_t *)(va + pg), 0x1234) == 0 && *(uint64_t *)(phys + pg) == 0x1234,
	      "write through the lazy VA reaches guest RAM");
	CHECK(ops.kmem_pte_install(va, 8 * pg) == 0, "install over already-present pages is not an error");
	CHECK(vmas_in(vlo, vlo + N * pg) == 1, "still one VMA after installs");

	/* holes become zero pages (and are allocated in the memfd) */
	CHECK(fallocate(um_physmem_fd(), FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, (off_t)(um_phys_fdoff(pa) + 9 * pg),
	                (off_t)(3 * pg)) == 0, "punch 9..11");
	CHECK(ops.kmem_pte_install(va + 8 * pg, 8 * pg) == 0, "install 8..15 across a hole");
	ok = 1;
	for (unsigned i = 8; i < 16; i++) {
		uint64_t want = i >= 9 && i <= 11 ? 0 : (0xa5a5000000000000ull | i);
		ok &= try_read((uint64_t *)(va + i * pg), &x) == 0 && x == want;
	}
	CHECK(ok, "hole pages read zero, the others their contents");
	CHECK(try_write((uint64_t *)(va + 10 * pg), 77) == 0 && *(uint64_t *)(phys + 10 * pg) == 77,
	      "zero-filled hole page is guest RAM (shared with the physmap)");

	/* zap: absent again, contents kept, reinstall shows them */
	CHECK(ops.kmem_pte_zap(va + pg, 2 * pg) == 0, "zap 1..2");
	CHECK(try_read((uint64_t *)(va + pg), &x) == SIGBUS && try_read((uint64_t *)(va + 2 * pg), &x) == SIGBUS,
	      "zapped pages fault");
	CHECK(try_read((uint64_t *)va, &x) == 0 && try_read((uint64_t *)(va + 3 * pg), &x) == 0, "neighbours stay");
	CHECK(*(uint64_t *)(phys + pg) == 0x1234, "zap keeps the RAM contents");
	CHECK(ops.kmem_pte_install(va + pg, pg) == 0 && try_read((uint64_t *)(va + pg), &x) == 0 && x == 0x1234,
	      "reinstall shows the kept contents");
	CHECK(vmas_in(vlo, vlo + N * pg) == 1, "still one VMA after zaps");

	/* protect part read-only: install still works, writes fault */
	CHECK(ops.kmem_protect(va + 32 * pg, 4 * pg, UM_PROT_READ) == 0, "protect 32..35 read-only");
	CHECK(ops.kmem_pte_install(va + 32 * pg, 4 * pg) == 0, "install into the read-only part");
	CHECK(try_read((uint64_t *)(va + 33 * pg), &x) == 0 && x == (0xa5a5000000000000ull | 33), "read-only page reads");
	CHECK(try_write((uint64_t *)(va + 33 * pg), 1) == SIGSEGV, "read-only page refuses writes (got %d)", g_sig);
	CHECK(ops.kmem_protect(va + 32 * pg, 4 * pg, UM_PROT_READ | UM_PROT_WRITE) == 0, "protect back");

	/* kmem_map_phys over part replaces it with an ordinary mapping; kmem_unmap leaves a hole */
	CHECK(ops.kmem_map_phys(va + 64 * pg, pa + 64 * pg, pg, UM_PROT_READ | UM_PROT_WRITE) == 0, "map_phys over 64");
	CHECK(try_read((uint64_t *)(va + 64 * pg), &x) == 0 && x == (0xa5a5000000000000ull | 64), "map_phys page reads");
	CHECK(ops.kmem_pte_install(va + 64 * pg, pg) == -UM_DARWIN_EINVAL, "install on a non-lazy page: EINVAL");
	CHECK(ops.kmem_unmap(va + 80 * pg, pg) == 0, "unmap 80");
	CHECK(try_read((uint64_t *)(va + 80 * pg), &x) == SIGSEGV, "unmapped page faults (SIGSEGV)");

	/* adjacent lazy ranges (VA- and pa-adjacent) merge into one VMA */
	uint8_t *vb = va + N * pg;
	CHECK(ops.kmem_map_lazy(vb, pa + N * pg, 16 * pg, UM_PROT_READ | UM_PROT_WRITE) == 0, "second lazy range");
	CHECK(ops.kmem_map_lazy(vb + 16 * pg, pa + (N + 16) * pg, 16 * pg, UM_PROT_READ | UM_PROT_WRITE) == 0,
	      "third lazy range, adjacent");
	CHECK(vmas_in((uint64_t)(uintptr_t)vb, (uint64_t)(uintptr_t)vb + 32 * pg) == 1,
	      "adjacent lazy ranges merge (got %d VMAs)", vmas_in((uint64_t)(uintptr_t)vb, (uint64_t)(uintptr_t)vb + 32 * pg));

	/* read-only lazy range over never-written RAM: install zero-fills */
	uint8_t *vr = ops.kmem_reserve(8 * pg, pg);
	uint64_t par = base + (32ull << 20);
	CHECK(ops.kmem_map_lazy(vr, par, 8 * pg, UM_PROT_READ) == 0, "read-only lazy range");
	CHECK(ops.kmem_pte_install(vr, 8 * pg) == 0 && try_read((uint64_t *)(vr + 7 * pg), &x) == 0 && x == 0,
	      "read-only install of never-written RAM reads zero");

	/* kmem_map_phys of a window pa aliases the window page; lazy maps stay RAM-only */
	{
		uint8_t *vs = ops.kmem_reserve(4 * pg, pg);
		CHECK(ops.kmem_map_phys(vs, spa + 4 * pg, 4 * pg, UM_PROT_READ) == 0, "kmem_map_phys of slide window pa");
		CHECK(try_read((uint64_t *)(vs + pg), &x) == 0 && x == 0x51de, "kernel alias reads the window page");
		CHECK(ops.kmem_map_phys(vs, spa + ssz - pg, 2 * pg, UM_PROT_READ) == -UM_DARWIN_EINVAL,
		      "window overrun refused");
		CHECK(ops.kmem_map_lazy(vs, spa, pg, UM_PROT_READ) == -UM_DARWIN_EINVAL, "map_lazy of a window pa refused");
	}

	/* a freed slide run is given back: the memfd pages are punched and read zero, also through the
	   kernel alias; misaligned, outside or overrunning ranges are refused */
	{
		struct stat st;
		fstat(um_physmem_fd(), &st);
		uint64_t blocks0 = (uint64_t)st.st_blocks;
		CHECK(um_slide_pa_in_window(spa + 5 * pg, pg) && !um_slide_pa_in_window(base, pg) &&
		      !um_slide_pa_in_window(spa + ssz - pg, 2 * pg), "slide window membership");
		CHECK(um_slide_discard(spa + 4 * pg, 4 * pg) == 0, "slide discard of a 4-page run");
		uint64_t back = 1;
		fstat(um_physmem_fd(), &st);   /* before any physmap read: a shmem read fault allocates the page again */
		CHECK((uint64_t)st.st_blocks < blocks0, "slide discard gave the host page back (%llu -> %llu blocks)",
		      (unsigned long long)blocks0, (unsigned long long)st.st_blocks);
		CHECK(pread(um_physmem_fd(), &back, sizeof back, (off_t)(soff + 5 * pg)) == (ssize_t)sizeof back && back == 0 &&
		      *(volatile uint64_t *)um_phys_to_host(spa + 5 * pg) == 0, "the discarded page reads zero (memfd, physmap)");
		CHECK(um_slide_discard(spa + 1, pg) == -UM_DARWIN_EINVAL && um_slide_discard(base, pg) == -UM_DARWIN_EINVAL &&
		      um_slide_discard(spa + ssz - pg, 2 * pg) == -UM_DARWIN_EINVAL && um_slide_discard(spa, 0) == -UM_DARWIN_EINVAL,
		      "slide discard refuses unaligned, RAM, overrunning and empty ranges");
	}

	/* GPU window: own memfd, right after the slide window, linear in the physmap, host part after the kernel
	   part; kmem_map_phys RW; discard punches the GPU memfd only; lazy maps refused */
	{
		uint64_t gpa = 0, gsz = 0, kpa = 0, ksz = 0;
		int gfd = -1;
		CHECK(um_gpu_window(&gpa, &gsz, &gfd) == 1 && um_gpu_kernel_window(&kpa, &ksz) == 1, "gpu window present");
		CHECK(gpa == spa + ssz && kpa == gpa && ksz == (64ull << 20) && gsz == (68ull << 20),
		      "gpu window pa %#llx size %#llx kernel %#llx+%#llx", (unsigned long long)gpa, (unsigned long long)gsz,
		      (unsigned long long)kpa, (unsigned long long)ksz);
		struct stat st, rst;
		CHECK(gfd >= 0 && gfd != um_physmem_fd() && fstat(gfd, &st) == 0 && fstat(um_physmem_fd(), &rst) == 0 &&
		      st.st_ino != rst.st_ino && (uint64_t)st.st_size == gsz, "gpu memfd is its own file, window-sized");
		CHECK(fcntl(gfd, F_GET_SEALS) == F_SEAL_SHRINK, "gpu memfd sealed against shrinking (udmabuf)");
		CHECK(!(fcntl(gfd, F_GETFD) & FD_CLOEXEC), "gpu memfd not CLOEXEC (stubs map it)");
		CHECK(um_gpu_pa_in_window(gpa, pg) && um_gpu_pa_in_window(gpa + gsz - pg, pg) &&
		      !um_gpu_pa_in_window(gpa + gsz - pg, 2 * pg) && !um_gpu_pa_in_window(spa, pg) &&
		      !um_gpu_pa_in_window(base, pg), "window bounds");
		uint64_t h1 = um_gpu_host_alloc(1ull << 20, 0x4000), h2 = um_gpu_host_alloc(2ull << 20, 2ull << 20);
		CHECK(h1 == kpa + ksz && h2 >= h1 + (1ull << 20) && !(h2 & ((2ull << 20) - 1)) && h2 + (2ull << 20) <= gpa + gsz,
		      "host allocs from the host part (%#llx, %#llx)", (unsigned long long)h1, (unsigned long long)h2);
		CHECK(um_gpu_host_alloc(4ull << 20, 0x4000) == 0, "host part full -> 0");
		uint64_t blocks0 = (uint64_t)st.st_blocks, rblocks0 = (uint64_t)rst.st_blocks;
		volatile uint64_t *gp = um_phys_to_host(kpa + 7 * pg);
		*gp = 0x6b0;
		uint64_t back = 0;
		CHECK(pread(gfd, &back, sizeof back, (off_t)(7 * pg)) == (ssize_t)sizeof back && back == 0x6b0,
		      "physmap write lands in the gpu memfd at pa - gpu_pa");
		fstat(gfd, &st);
		fstat(um_physmem_fd(), &rst);
		CHECK((uint64_t)rst.st_blocks == rblocks0, "guest RAM memfd untouched by window writes");
		CHECK((uint64_t)st.st_blocks > blocks0, "gpu memfd allocated the page");
		uint8_t *vg = ops.kmem_reserve(4 * pg, pg);
		CHECK(ops.kmem_map_phys(vg, kpa + 6 * pg, 4 * pg, UM_PROT_READ | UM_PROT_WRITE) == 0, "kmem_map_phys gpu pa RW");
		CHECK(try_read((uint64_t *)(vg + pg), &x) == 0 && x == 0x6b0, "kernel alias reads the gpu page");
		CHECK(try_write((uint64_t *)(vg + 2 * pg), 0x77) == 0 && *(volatile uint64_t *)um_phys_to_host(kpa + 8 * pg) == 0x77,
		      "kernel alias writes through");
		CHECK(ops.kmem_map_phys(vg, h1, pg, UM_PROT_READ) == 0, "kmem_map_phys of the host part (device shm)");
		CHECK(ops.kmem_map_phys(vg, gpa + gsz - pg, 2 * pg, UM_PROT_READ) == -UM_DARWIN_EINVAL, "gpu overrun refused");
		CHECK(ops.kmem_map_lazy(vg, kpa, pg, UM_PROT_READ) == -UM_DARWIN_EINVAL, "map_lazy of gpu pa refused");
		CHECK(um_gpu_discard(kpa + 7 * pg, pg) == 0 && *gp == 0, "discard punches; the page reads zero");
		CHECK(um_gpu_discard(base, pg) == -UM_DARWIN_EINVAL && um_gpu_discard(kpa + 1, pg) == -UM_DARWIN_EINVAL,
		      "discard: RAM pa and misaligned refused");
		um_gpu_window_log();
	}

	/* cost: 4096 single-page installs and zaps over a fresh range */
	const unsigned M = 4096;
	uint8_t *vt = ops.kmem_reserve(M * pg, 2ull << 20);
	uint64_t pat = base + (40ull << 20);
	memset(um_phys_to_host(pat), 1, M * pg);
	CHECK(ops.kmem_map_lazy(vt, pat, M * pg, UM_PROT_READ | UM_PROT_WRITE) == 0, "timing range");
	double t0 = now_us();
	int bad = 0;
	for (unsigned i = 0; i < M; i++)
		bad |= ops.kmem_pte_install(vt + i * pg, pg) != 0;
	double t1 = now_us();
	for (unsigned i = 0; i < M; i++)
		bad |= ops.kmem_pte_zap(vt + i * pg, pg) != 0;
	double t2 = now_us();
	CHECK(!bad, "timing loop ops all succeeded");
	CHECK(vmas_in((uint64_t)(uintptr_t)vt, (uint64_t)(uintptr_t)vt + M * pg) == 1, "timing range is one VMA");
	printf("cost: install %.2f us/page, zap %.2f us/page (%u single-page calls each)\n", (t1 - t0) / M,
	       (t2 - t1) / M, M);
	/* growing stays possible (last: the memfd keeps the larger size) */
	{
		struct stat st;
		fstat(um_physmem_fd(), &st);
		CHECK(ftruncate(um_physmem_fd(), st.st_size + (off_t)pg) == 0, "grow allowed (no F_SEAL_GROW)");
	}
	um_kmem_lazy_log();
	printf("test_kmem_lazy: %d checks, %d failures\n", g_checks, g_fail);
	return g_fail != 0;
}
