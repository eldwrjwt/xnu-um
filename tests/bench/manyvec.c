/*
 * manyvec work THREADS ROUNDS: one process with THREADS threads that all live at once and keep their own numbers in the
 * vector registers. In the normal mode the ring engine has room for 124 threads of a process, the others are traced
 * with ptrace: both kinds must get their registers back. Each round fills all registers, then runs on (it can lose its
 * CPU), makes a system call, or writes to a new page (a page fault), and looks at all registers again. Even threads use
 * ymm0-15, odd ones zmm0-31 if the CPU and the system have them.
 * Lines: "@@MV ..."; the last one has PASS or FAIL.
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#include "darwin.h"
#define MOST 1000ul
#define REGS 32ul
#define WORDS 8ul                       /* of 64 bits in a zmm */
static volatile uint64_t started, go, bad[2], rounds_done[2];
static size_t threads, rounds;
static int zmm;

static uint64_t xcr0(void)
{
	uint32_t a, b, c = 0, d;

	__asm__ volatile("cpuid" : "=a"(a), "=b"(b), "+c"(c), "=d"(d) : "a"(1));
	if (!(c >> 27 & 1))
		return 0;
	__asm__ volatile("xgetbv" : "=a"(a), "=d"(d) : "c"(0));
	return (uint64_t)d << 32 | a;
}

static int cpu_has(uint32_t bit)        /* of leaf 7, ebx */
{
	uint32_t a, b, c = 0, d;

	__asm__ volatile("cpuid" : "=a"(a), "=b"(b), "+c"(c), "=d"(d) : "a"(7));
	return b >> bit & 1;
}

/* between loading and storing the registers: 0 run on, 1 getppid, 2 write to page */
#define BETWEEN \
	"	cmpl $1, %k[kind]\n" \
	"	je 1f\n" \
	"	ja 2f\n" \
	"	movl $20000, %%ecx\n" \
	"3:	pause\n" \
	"	decl %%ecx\n" \
	"	jnz 3b\n" \
	"	jmp 4f\n" \
	"1:	movl $0x2000027, %%eax\n" \
	"	syscall\n" \
	"	jmp 4f\n" \
	"2:	movb $1, (%[page])\n" \
	"4:\n"
#define CLOBBERS "rax", "rcx", "rdx", "r11", "cc", "memory", "xmm0", "xmm1", "xmm2", "xmm3", "xmm4", "xmm5", "xmm6", \
	"xmm7", "xmm8", "xmm9", "xmm10", "xmm11", "xmm12", "xmm13", "xmm14", "xmm15"
#define ALL16(f) f(0) f(1) f(2) f(3) f(4) f(5) f(6) f(7) f(8) f(9) f(10) f(11) f(12) f(13) f(14) f(15)
#define ALL32(f) ALL16(f) \
	f(16) f(17) f(18) f(19) f(20) f(21) f(22) f(23) f(24) f(25) f(26) f(27) f(28) f(29) f(30) f(31)
#define LD_Y(n) "	vmovdqu " #n "*64(%[in]), %%ymm" #n "\n"
#define ST_Y(n) "	vmovdqu %%ymm" #n ", " #n "*64(%[out])\n"
#define LD_Z(n) "	vmovdqu64 " #n "*64(%[in]), %%zmm" #n "\n"
#define ST_Z(n) "	vmovdqu64 %%zmm" #n ", " #n "*64(%[out])\n"

static void hold_ymm(const uint64_t *in, uint64_t *out, uint32_t kind, char *page)
{
	__asm__ volatile(ALL16(LD_Y) BETWEEN ALL16(ST_Y) "	vzeroupper\n"
	    : : [in] "r"(in), [out] "r"(out), [kind] "r"(kind), [page] "r"(page) : CLOBBERS);
}

static void hold_zmm(const uint64_t *in, uint64_t *out, uint32_t kind, char *page)
{
	__asm__ volatile(ALL32(LD_Z) BETWEEN ALL32(ST_Z) "	vzeroupper\n"
	    : : [in] "r"(in), [out] "r"(out), [kind] "r"(kind), [page] "r"(page) : CLOBBERS);
}

static void *work(void *arg)
{
	const uint64_t id = (uint64_t)arg;
	const int wide = zmm && id % 2 == 1;
	const size_t regs = wide ? 32 : 16, words = wide ? 8 : 4;
	uint64_t in[REGS * WORDS], out[REGS * WORDS], wrong = 0;

	__atomic_fetch_add(&started, 1, __ATOMIC_RELAXED);
	while (go == 0)
		usleep(1000);
	for (uint64_t r = 0; go == 1 && r < rounds; r++) {
		char *page = NULL;

		for (size_t i = 0; i < REGS * WORDS; i++) {
			in[i] = id << 48 | r << 16 | i | 1ull << 63;
			out[i] = 0;
		}
		if (r % 3 == 2) {
			page = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
			if (page == MAP_FAILED) {
				wrong++;
				break;
			}
		}
		(wide ? hold_zmm : hold_ymm)(in, out, (uint32_t)(r % 3), page);
		for (size_t n = 0; n < regs; n++)
			for (size_t w = 0; w < words; w++)
				wrong += out[n * WORDS + w] != in[n * WORDS + w];
		if (page != NULL)
			(void)munmap(page, 4096);
		__atomic_fetch_add(&rounds_done[wide], 1, __ATOMIC_RELAXED);
	}
	__atomic_fetch_add(&bad[wide], wrong, __ATOMIC_RELAXED);
	return NULL;
}

int main(int argc, char **argv)
{
	static pthread_t th[MOST];
	const uint64_t x = xcr0();
	size_t made = 0;

	threads = argc == 4 ? (size_t)strtol(argv[2], NULL, 10) : 0;
	rounds = argc == 4 ? (size_t)strtol(argv[3], NULL, 10) : 0;
	if (threads < 1 || threads > MOST || rounds < 3 || rounds > 1u << 24 || strcmp(argv[1], "work") != 0) {
		dprintf(2, "usage: manyvec work THREADS ROUNDS\n");
		return 2;
	}
	if ((x & 6) != 6) {
		dprintf(1, "@@MV no AVX\n@@MV work %lu %lu: FAIL\n", threads, rounds);
		return 1;
	}
	zmm = (x & 0xe6) == 0xe6 && cpu_has(16);
	while (made < threads && pthread_create(&th[made], NULL, work, (void *)made) == 0)
		made++;
	for (int i = 0; i < 20000 && started < made; i++)
		usleep(1000);
	const uint64_t alive = started;         /* none has ended: all wait for go */
	dprintf(1, "@@MV %lu threads at once\n", alive);
	go = made == threads && alive == made ? 1 : 2;
	for (size_t i = 0; i < made; i++)
		(void)pthread_join(th[i], NULL);
	const int fail = go != 1 || bad[0] != 0 || bad[1] != 0 || rounds_done[0] + rounds_done[1] != threads * rounds;
	dprintf(1, "@@MV ymm: %lu rounds, %lu wrong; zmm: %lu rounds, %lu wrong%s\n", rounds_done[0], bad[0],
	    rounds_done[1], bad[1], zmm ? "" : " (not on this machine)");
	dprintf(1, "@@MV work %lu %lu: %s\n", threads, rounds, fail ? "FAIL" : "PASS");
	return fail;
}
