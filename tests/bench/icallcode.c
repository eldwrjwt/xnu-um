/*
 * icallcode: Linux only. Closes the icall-0.06 question (P-PERF29 addenda B-D: 1.26x slower in the guest; placement,
 * SMT sibling and speculation controls ruled out). The darwin and Linux builds of natspeed have the same timed loop
 * instructions but different registers, encodings and alignment:
 *   darwin (Mach-O vmaddr = file offset + 0x100000000): prologue 0x1000010de, loop 0x1000010f0-0x10000110d (29 bytes,
 *          starts at line offset 48, crosses a 64-byte line); call *(%r14,%r15,8) (4 bytes)
 *   Linux  (PIE, vaddr = file offset): prologue 0x1bb6, loop 0x1bc0-0x1bde (30 bytes, inside one 64-byte line);
 *          call *0x0(%rbp,%r13,8) (5 bytes)
 * This program copies each build's exact machine code (prologue + loop, read from the binary files) into an RWX mapping,
 * appends a ret, and runs it on the same 16 callees (natspeed's layout and order) in four arms, code x placement:
 *   D@D darwin bytes at the darwin address (0x1000010de)        L@L Linux bytes at the Linux page offset (0x...bb6)
 *   D@L darwin bytes, loop start at the Linux page offset 0xbc0  L@D Linux bytes, loop start at the darwin offset 0x0f0
 * plus "cc", this file's own compiled loop (as icallvar's base). Rounds alternate the arms (ROUNDS, default 7); each
 * value is best of 3 runs of 20M calls. Prints per round and the minimum:
 *   "@@PERF icc ARM entry 0x... loop 0x... round R ns_per_op X" and "@@PERF icc ARM best X ratio_to_LL Y"
 * Usage: icallcode MACHO ELF [ROUNDS]   (the natspeed binaries: darwin 59659cc7fb612341, Linux acb7283972ad10ce)
 * Build: clang-19 -O2 -Wall -Wextra -Werror -ffreestanding -fno-builtin -fno-stack-protector icallcode.c
 *        icallcode_tramp.S
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#define _GNU_SOURCE
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#define NPAGES 16
#define LEN (NPAGES * 4096)

typedef int (*fn_t)(void);
uint64_t icc_run_darwin(fn_t *seq, size_t n, void *entry);
uint64_t icc_run_linux(fn_t *seq, size_t n, void *entry);
static volatile uint64_t sink;

static uint64_t now_ns(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return (uint64_t)t.tv_sec * 1000000000ULL + (uint64_t)t.tv_nsec;
}

static uint64_t rs;
static uint64_t rnd(void)
{
	rs ^= rs << 13; rs ^= rs >> 7; rs ^= rs << 17;
	return rs;
}

/* the code ranges: file offset of the prologue, its length up to the loop's end, the loop start's offset within it */
#define D_OFF 0x10de
#define D_LEN (0x110d - 0x10de)
#define D_LOOP (0x10f0 - 0x10de)
#define L_OFF 0x1bb6
#define L_LEN (0x1bde - 0x1bb6)
#define L_LOOP (0x1bc0 - 0x1bb6)
static const unsigned char d_head[] = { 0x41, 0xbc, 0x00, 0x2d, 0x31, 0x01 };   /* mov $20000000, %r12d */
static const unsigned char l_head[] = { 0x41, 0xbf, 0x00, 0x2d, 0x31, 0x01 };   /* mov $20000000, %r15d */

static int readcode(const char *path, long off, unsigned char *buf, size_t len, const unsigned char *head)
{
	int fd = open(path, O_RDONLY);
	if (fd < 0)
		return -1;
	ssize_t r = pread(fd, buf, len, off);
	close(fd);
	if (r != (ssize_t)len || memcmp(buf, head, sizeof d_head) != 0 || buf[len - 2] != 0x75)   /* ends in jne rel8 */
		return -1;
	return 0;
}

/* map 2 pages RWX at PAGE (MAP_FIXED_NOREPLACE), copy CODE so that it starts at page offset OFF, append ret */
static unsigned char *put(uintptr_t page, unsigned off, const unsigned char *code, size_t len)
{
	void *p = mmap((void *)page, 8192, PROT_READ | PROT_WRITE | PROT_EXEC,
	    MAP_ANONYMOUS | MAP_PRIVATE | MAP_FIXED_NOREPLACE, -1, 0);
	if (p == MAP_FAILED || (uintptr_t)p != page)
		return NULL;
	memset(p, 0xcc, 8192);
	memcpy((unsigned char *)p + off, code, len);
	((unsigned char *)p)[off + len] = 0xc3;
	return (unsigned char *)p + off;
}

/* natspeed's case_icall timed loop compiled here (the "cc" arm), out of line */
__attribute__((noinline)) static uint64_t ccloop(fn_t *seq, size_t n)
{
	uint64_t s = 0;
	size_t j = 0;
	for (uint64_t i = 0; i < 20000000ULL; i++) {
		s += (uint64_t)seq[j]();
		if (++j == n)
			j = 0;
	}
	return s;
}

enum { DD, DL, LL, LD, CC, NARM };
static const char *const armname[NARM] = { "D@D", "D@L", "L@L", "L@D", "cc" };

int main(int argc, char **argv)
{
	if (argc < 3) {
		dprintf(2, "usage: icallcode MACHO ELF [ROUNDS]\n");
		return 2;
	}
	const int rounds = argc > 3 ? atoi(argv[3]) : 7;
	unsigned char dc[D_LEN], lc[L_LEN];
	if (readcode(argv[1], D_OFF, dc, D_LEN, d_head) != 0 || readcode(argv[2], L_OFF, lc, L_LEN, l_head) != 0) {
		dprintf(1, "@@PERF icc code bytes not found (wrong binaries?)\n");
		return 1;
	}
	unsigned char *entry[NARM] = { 0 };
	entry[DD] = put(0x100001000UL, 0x0de, dc, D_LEN);                    /* loop at 0x1000010f0, as in the guest file */
	entry[DL] = put(0x100011000UL, 0xbc0 - D_LOOP, dc, D_LEN);           /* loop at 0x100011bc0 */
	entry[LL] = put(0x100021000UL, 0xbb6, lc, L_LEN);                    /* loop at 0x100021bc0 */
	entry[LD] = put(0x100031000UL, 0x0f0 - L_LOOP, lc, L_LEN);           /* loop at 0x1000310f0 */
	for (int a = 0; a < CC; a++)
		if (entry[a] == NULL) {
			dprintf(1, "@@PERF icc %s mmap failed\n", armname[a]);
			return 1;
		}
	/* natspeed's callees: private anonymous RWX, kernel-chosen address, (i * 64) % 4096 within page i, fixed order */
	unsigned char *p = mmap(NULL, LEN, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_ANONYMOUS | MAP_PRIVATE, -1, 0);
	if (p == MAP_FAILED)
		return 1;
	static fn_t seq[NPAGES];
	fn_t tab[NPAGES];
	uint32_t ord[NPAGES];
	for (size_t i = 0; i < NPAGES; i++) {
		unsigned char *f = p + i * 4096 + (i * 64) % 4096;
		f[0] = 0xb8;
		f[1] = (unsigned char)i; f[2] = 0; f[3] = 0; f[4] = 0;
		f[5] = 0xc3;
		tab[i] = (fn_t)(void *)f;
		ord[i] = (uint32_t)i;
	}
	rs = 0x9e3779b97f4a7c15ULL;
	for (size_t i = NPAGES - 1; i > 0; i--) {
		size_t j = (size_t)(rnd() % (i + 1));
		uint32_t t = ord[i]; ord[i] = ord[j]; ord[j] = t;
	}
	for (size_t i = 0; i < NPAGES; i++)
		seq[i] = tab[ord[i]];
	/* check: every arm returns the same sum */
	uint64_t want = ccloop(seq, NPAGES);
	for (int a = 0; a < CC; a++) {
		uint64_t got = a <= DL ? icc_run_darwin(seq, NPAGES, entry[a]) : icc_run_linux(seq, NPAGES, entry[a]);
		if (got != want) {
			dprintf(1, "@@PERF icc %s sum %lu want %lu\n", armname[a], (unsigned long)got, (unsigned long)want);
			return 1;
		}
	}
	double best[NARM];
	for (int a = 0; a < NARM; a++)
		best[a] = 1e30;
	for (int r = 1; r <= rounds; r++) {
		for (int a = 0; a < NARM; a++) {
			double b = 1e30;
			uint64_t s = 0;
			for (int k = 0; k < 3; k++) {
				uint64_t t0 = now_ns();
				if (a == CC)
					s += ccloop(seq, NPAGES);
				else if (a <= DL)
					s += icc_run_darwin(seq, NPAGES, entry[a]);
				else
					s += icc_run_linux(seq, NPAGES, entry[a]);
				double d = (double)(now_ns() - t0) / 20000000.0;
				if (d < b)
					b = d;
			}
			sink = s;
			uintptr_t e = a == CC ? (uintptr_t)(void *)ccloop : (uintptr_t)entry[a];
			uintptr_t l = a == CC ? 0 : e + (uintptr_t)(a <= DL ? D_LOOP : L_LOOP);
			dprintf(1, "@@PERF icc %s entry 0x%lx loop 0x%lx round %d ns_per_op %.3f\n", armname[a],
			    (unsigned long)e, (unsigned long)l, r, b);
			if (b < best[a])
				best[a] = b;
		}
	}
	for (int a = 0; a < NARM; a++)
		dprintf(1, "@@PERF icc %s best %.3f ratio_to_LL %.3f\n", armname[a], best[a], best[a] / best[LL]);
	return 0;
}
