/* Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * loops: small compute loops, each with the time it took and a result that must be the same everywhere. One source: a static arm64 program for
 * host.c or a64run, and a static x86_64 Linux program to compare with. */
#pragma clang diagnostic ignored "-Wunused-function"
#include "rt.h"

#define BIG (64u << 20)
static uint64_t big[BIG / 8] __attribute__((aligned(4096)));
static uint64_t a[4096] __attribute__((aligned(64))), b[4096] __attribute__((aligned(64)));
static double ma[64][64], mb[64][64], mc[64][64];
static uint32_t table[256], keys[1 << 15];
struct node { struct node *left, *right; uint64_t key; };
static struct node nodes[1 << 14];

static uint64_t rnd(uint64_t *s) { *s ^= *s << 13; *s ^= *s >> 7; *s ^= *s << 17; return *s; }

static uint64_t registers(void)	/* no memory at all */
{
	uint64_t x = 88172645463325252ull, h = 0;
	for (int i = 0; i < 30000000; i++)
		h = (h ^ rnd(&x)) * 0x100000001b3ull;
	return h;
}
static uint64_t sum(void)
{
	uint64_t s = 0;
	for (int r = 0; r < 30000; r++) {
		for (int i = 0; i < 4096; i++)
			s += a[i] ^ (uint64_t)r;
		__asm__ volatile("" : : : "memory");
	}
	return s;
}
static uint64_t sum_plain(void)	/* one load of 8 bytes for each step, no vectors */
{
	uint64_t s = 0;
#pragma clang loop vectorize(disable) interleave(disable) unroll(disable)
	for (int i = 0; i < 40000 * 4096; i++)
		s += ((volatile uint64_t *)a)[i & 4095];
	return s;
}
static uint64_t copy(void)
{
	for (int r = 0; r < 40000; r++) {
		for (int i = 0; i < 4096; i++)
			b[i] = a[i];
		__asm__ volatile("" : : : "memory");
	}
	return b[77];
}
static uint64_t bytes(void)	/* CRC-32 by table: a byte load and a table load */
{
	uint32_t c = ~0u;
	for (int r = 0; r < 1500; r++)
		for (size_t i = 0; i < sizeof a; i++)
			c = c >> 8 ^ table[(c ^ ((uint8_t *)a)[i]) & 255];
	return c;
}
static uint64_t chase(uint32_t words, int n)
{
	uint64_t at = 0;
	for (int i = 0; i < n; i++)
		at = big[at];
	return at + words;
}
static uint64_t chase_small(void) { return chase(1 << 12, 80000000); }
static uint64_t chase_big(void) { return chase(BIG / 8, 4000000); }
static void ring(uint32_t words)	/* one cycle through all of them */
{
	uint64_t s = 12345;
	for (uint32_t i = 0; i < words; i++)
		big[i] = i;
	for (uint32_t i = words - 1; i; i--) {
		const uint32_t j = (uint32_t)(rnd(&s) % i);
		const uint64_t t = big[i];
		big[i] = big[j];
		big[j] = t;
	}
}
static uint64_t matrix(void)
{
	for (int r = 0; r < 200; r++)
		for (int i = 0; i < 64; i++)
			for (int j = 0; j < 64; j++) {
				double s = 0;
				for (int k = 0; k < 64; k++)
					s += ma[i][k] * mb[k][j];
				mc[i][j] = s + r;
			}
	return (uint64_t)mc[5][7];
}
static void sort(uint32_t *v, long n)
{
	while (n > 12) {
		const uint32_t p = v[n / 2];
		long i = 0, j = n - 1;
		while (i <= j) {
			while (v[i] < p) i++;
			while (v[j] > p) j--;
			if (i <= j) { const uint32_t t = v[i]; v[i++] = v[j]; v[j--] = t; }
		}
		sort(v, j + 1);
		v += i;
		n -= i;
	}
	for (long i = 1; i < n; i++)
		for (long j = i; j && v[j - 1] > v[j]; j--) { const uint32_t t = v[j]; v[j] = v[j - 1]; v[j - 1] = t; }
}
static uint64_t sorting(void)
{
	uint64_t h = 0, s = 99;
	for (int r = 0; r < 60; r++) {
		for (size_t i = 0; i < sizeof keys / 4; i++)
			keys[i] = (uint32_t)rnd(&s);
		sort(keys, sizeof keys / 4);
		for (size_t i = 0; i < sizeof keys / 4; i += 97)
			h = h * 31 + keys[i];
	}
	return h;
}
static uint64_t tree(void)	/* a binary tree is built and searched */
{
	uint64_t s = 7, found = 0;
	for (int r = 0; r < 20; r++) {
		struct node *root = NULL;
		for (size_t i = 0; i < sizeof nodes / sizeof *nodes; i++) {
			nodes[i] = (struct node){ NULL, NULL, rnd(&s) };
			struct node **p = &root;
			while (*p)
				p = nodes[i].key < (*p)->key ? &(*p)->left : &(*p)->right;
			*p = &nodes[i];
		}
		for (size_t i = 0; i < sizeof nodes / sizeof *nodes; i++) {
			struct node *p = root;
			while (p && p->key != nodes[i].key)
				p = nodes[i].key < p->key ? p->left : p->right;
			found += p->key & 0xff;
		}
	}
	return found;
}
__attribute__((noinline)) static uint64_t fib(uint64_t n) { return n < 2 ? n : fib(n - 1) + fib(n - 2); }
static uint64_t calls(void) { return fib(36); }	/* stores and loads of the stack */
static uint64_t atomic(void)
{
	volatile uint64_t *c = &b[1];
	*c = 0;
	for (int i = 0; i < 20000000; i++)
		__atomic_fetch_add(c, 3, __ATOMIC_SEQ_CST);
	return *c;
}

static void time_it(const char *name, uint64_t (*fn)(void))
{
	const uint64_t t = rt_ns(), r = fn(), d = rt_ns() - t;
	rt_puts(name); rt_puts(" "); rt_putu(d); rt_puts(" "); rt_puthex(r); rt_puts("\n");
}

__attribute__((noreturn, used)) void cmain(uint64_t *sp)
{
	(void)sp;
	uint64_t s = 1;
	for (int i = 0; i < 4096; i++)
		a[i] = rnd(&s);
	for (uint32_t i = 0; i < 256; i++) {
		uint32_t c = i;
		for (int k = 0; k < 8; k++)
			c = c & 1 ? c >> 1 ^ 0xedb88320u : c >> 1;
		table[i] = c;
	}
	for (int i = 0; i < 64; i++)
		for (int j = 0; j < 64; j++)
			ma[i][j] = i + j, mb[i][j] = i - j;
	time_it("registers", registers);
	time_it("sum", sum);
	time_it("sum_plain", sum_plain);
	time_it("copy", copy);
	time_it("bytes", bytes);
	ring(1 << 12);
	time_it("chase_32k", chase_small);
	ring(BIG / 8);
	time_it("chase_64m", chase_big);
	time_it("matrix", matrix);
	time_it("sort", sorting);
	time_it("tree", tree);
	time_it("calls", calls);
	time_it("atomic", atomic);
	rt_exit(0);
}
RT_START;
