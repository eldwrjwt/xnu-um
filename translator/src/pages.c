/* Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent */
#define _GNU_SOURCE
#include "pages.h"

#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <sys/mman.h>

#ifdef __linux__	/* glibc lets new copies pass a waiting change otherwise */
#define FAIR PTHREAD_RWLOCK_WRITER_NONRECURSIVE_INITIALIZER_NP	/* no thread holds it twice */
#else
#define FAIR PTHREAD_RWLOCK_INITIALIZER
#endif

#define ROOT (1ull << (A64_GUEST_BITS - A64_LEAF_BITS))
#define LEAF ((1ull << A64_LEAF_BITS) / A64_PAGE)

struct entry { _Atomic uint64_t load, store; };
_Static_assert(sizeof(struct entry) == 16, "the translated code counts on it");

struct a64_pages {
	struct entry *_Atomic *root;
	uint64_t leaves;
	pthread_rwlock_t use;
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
	if (p)
		p->use = (pthread_rwlock_t)FAIR;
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
	const uint64_t end = guest + len, away = (uint64_t)host - guest + 1;
	if ((guest | len | (uint64_t)host) & (A64_PAGE - 1) || end < guest || end > 1ull << A64_GUEST_BITS)
		return false;
	for (uint64_t a = guest; host && a < end; a += A64_PAGE) {
		const void *now = a64_pages_at(p, a, false);
		if (now && now != (char *)host + (a - guest))
			return false;
	}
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

void a64_pages_change(struct a64_pages *p) { pthread_rwlock_wrlock(&p->use); }
void a64_pages_changed(struct a64_pages *p) { pthread_rwlock_unlock(&p->use); }
void a64_pages_forked(struct a64_pages *p) { p->use = (pthread_rwlock_t)FAIR; }
void a64_pages_use(struct a64_pages *p) { pthread_rwlock_rdlock(&p->use); }
void a64_pages_used(struct a64_pages *p) { pthread_rwlock_unlock(&p->use); }

void *a64_pages_at(const struct a64_pages *p, uint64_t guest, bool write)
{
	if (guest >> A64_GUEST_BITS)
		return NULL;
	struct entry *leaf = p->root[guest >> A64_LEAF_BITS];
	if (!leaf)
		return NULL;
	struct entry *e = &leaf[guest / A64_PAGE % LEAF];
	const uint64_t away = atomic_load_explicit(write ? &e->store : &e->load, memory_order_acquire);
	return away ? (void *)(guest + away - 1) : NULL;
}

#ifdef A64_PAGES_SAME
struct a64_pages *a64_pages_same(void)
{
	struct a64_pages *p = a64_pages_new();
	struct entry *leaf = p ? zeros(LEAF * sizeof *leaf) : NULL;
	if (!leaf)
		return NULL;
	for (uint64_t i = 0; i < LEAF; i++)
		leaf[i].load = leaf[i].store = 1;
	for (uint64_t i = 0; i < ROOT; i++)
		p->root[i] = leaf;
	return p;
}
#endif

void *a64_pages_root(const struct a64_pages *p) { return (void *)p->root; }
uint64_t a64_pages_bytes(const struct a64_pages *p) { return p->leaves * LEAF * sizeof(struct entry); }
