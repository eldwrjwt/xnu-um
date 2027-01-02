/* Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "pages.h"

#include <stdatomic.h>
#include <stdlib.h>
#include <sys/mman.h>

#define ROOT (1ull << (A64_GUEST_BITS - A64_LEAF_BITS))
#define LEAF ((1ull << A64_LEAF_BITS) / A64_PAGE)

struct entry { _Atomic uint64_t load, store; };
_Static_assert(sizeof(struct entry) == 16, "the translated code counts on it");

struct a64_pages {
	struct entry *_Atomic *root;
	uint64_t leaves;
};

/* Zeros that take memory only where they are written. */
static void *zeros(size_t n)
{
	void *m = mmap(NULL, n, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
	return m == MAP_FAILED ? NULL : m;
}

struct a64_pages *a64_pages_new(void)
{
	struct a64_pages *p = calloc(1, sizeof *p);
	if (p && !(p->root = zeros(ROOT * sizeof *p->root))) {
		free(p);
		p = NULL;
	}
	return p;
}

void a64_pages_free(struct a64_pages *p)
{
	for (uint64_t i = 0; i < ROOT && p->leaves; i++)
		if (p->root[i]) {
			munmap(p->root[i], LEAF * sizeof(struct entry));
			p->leaves--;
		}
	munmap(p->root, ROOT * sizeof *p->root);
	free(p);
}

bool a64_pages_set(struct a64_pages *p, uint64_t guest, void *host, uint64_t len, bool write)
{
	const uint64_t end = guest + len, away = (uint64_t)host - guest;
	if ((guest | len | (uint64_t)host) & (A64_PAGE - 1) || end < guest || end > 1ull << A64_GUEST_BITS || (host && !away))
		return false;
	if (host && len)
		for (uint64_t i = guest >> A64_LEAF_BITS; i <= (end - 1) >> A64_LEAF_BITS; i++)
			if (!p->root[i]) {
				struct entry *leaf = zeros(LEAF * sizeof *leaf);
				if (!leaf)
					return false;
				p->root[i] = leaf;
				p->leaves++;
			}
	for (uint64_t a = guest; a < end; a += A64_PAGE) {
		struct entry *leaf = p->root[a >> A64_LEAF_BITS];
		if (!leaf) {	/* only when taking away: the whole stretch is empty */
			a |= (1ull << A64_LEAF_BITS) - A64_PAGE;
			continue;
		}
		struct entry *e = &leaf[a / A64_PAGE % LEAF];
		atomic_store_explicit(&e->store, host && write ? away : 0, memory_order_release);
		atomic_store_explicit(&e->load, host ? away : 0, memory_order_release);
	}
	return true;
}

void *a64_pages_at(const struct a64_pages *p, uint64_t guest, bool write)
{
	if (guest >> A64_GUEST_BITS)
		return NULL;
	struct entry *leaf = p->root[guest >> A64_LEAF_BITS];
	if (!leaf)
		return NULL;
	struct entry *e = &leaf[guest / A64_PAGE % LEAF];
	const uint64_t away = atomic_load_explicit(write ? &e->store : &e->load, memory_order_acquire);
	return away ? (void *)(guest + away) : NULL;
}

void *a64_pages_root(const struct a64_pages *p) { return (void *)p->root; }
uint64_t a64_pages_bytes(const struct a64_pages *p) { return p->leaves * LEAF * sizeof(struct entry); }
