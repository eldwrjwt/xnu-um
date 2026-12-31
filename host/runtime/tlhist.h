/*
 * xnu-um host: small lock-free latency histograms for the timer-delivery measurement (XNU_UM_TMRLAT=1, off by
 * default). Header only, shared by the runtime (cpu.c) and the SKAS backend. Buckets: 4 per power of two of the value
 * in ns (25 % resolution), so a percentile is reported as the upper edge of its bucket. tlh_add is async-signal-safe
 * (relaxed atomics only). tlh_fmt takes and clears the counts: each line covers the interval since the last one.
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#ifndef UM_TLHIST_H
#define UM_TLHIST_H

#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <unistd.h>

#define TLH_N 176u   /* up to 2^45 ns */

struct tlhist {
	_Atomic uint64_t b[TLH_N];
	_Atomic uint64_t max;
};

static inline unsigned tlh_idx(uint64_t v)
{
	if (v < 4)
		return (unsigned)v;
	const unsigned l = 63u - (unsigned)__builtin_clzll(v);
	const unsigned i = 4u * (l - 1u) + (unsigned)((v >> (l - 2u)) & 3u);
	return i < TLH_N ? i : TLH_N - 1u;
}

/* upper edge of bucket i (exclusive) */
static inline uint64_t tlh_hi(unsigned i)
{
	if (i < 4)
		return i + 1u;
	const unsigned l = i / 4u + 1u, s = i % 4u;
	return (uint64_t)(5u + s) << (l - 2u);
}

static inline void tlh_add(struct tlhist *h, uint64_t v)
{
	atomic_fetch_add_explicit(&h->b[tlh_idx(v)], 1, memory_order_relaxed);
	uint64_t m = atomic_load_explicit(&h->max, memory_order_relaxed);
	while (v > m && !atomic_compare_exchange_weak_explicit(&h->max, &m, v, memory_order_relaxed, memory_order_relaxed))
		;
}

/* " NAME n=N p50=X p90=X p99=X p99.9=X max=X" in us; appends to buf at *off (bounded by cap) */
static inline void tlh_fmt(char *buf, size_t cap, size_t *off, const char *name, struct tlhist *h)
{
	uint64_t c[TLH_N], n = 0;
	for (unsigned i = 0; i < TLH_N; i++)
		n += c[i] = atomic_exchange_explicit(&h->b[i], 0, memory_order_relaxed);
	const uint64_t mx = atomic_exchange_explicit(&h->max, 0, memory_order_relaxed);
	static const unsigned pm[4] = { 500, 900, 990, 999 };
	double p[4] = { 0, 0, 0, 0 };
	for (unsigned k = 0; k < 4 && n; k++) {
		const uint64_t want = (n * pm[k] + 999) / 1000;
		uint64_t s = 0;
		for (unsigned i = 0; i < TLH_N; i++) {
			s += c[i];
			if (s >= want) {
				const uint64_t hi = tlh_hi(i);
				p[k] = (double)(hi < mx ? hi : mx) / 1000.0;
				break;
			}
		}
	}
	if (*off >= cap)
		return;
	const int w = snprintf(buf + *off, cap - *off, " %s n=%llu p50=%.1f p90=%.1f p99=%.1f p99.9=%.1f max=%.1f", name,
			       (unsigned long long)n, p[0], p[1], p[2], p[3], (double)mx / 1000.0);
	if (w > 0)
		*off += (size_t)w;
}

/* run-queue wait (ns) from a schedstat file: "on-cpu-ns wait-ns timeslices". UINT64_MAX on error. AS-safe. */
static inline uint64_t tlh_schedstat_wait(int fd)
{
	char b[96];
	const ssize_t n = fd >= 0 ? pread(fd, b, sizeof(b) - 1, 0) : -1;
	if (n <= 0)
		return UINT64_MAX;
	b[n] = 0;
	const char *q = b;
	while (*q && *q != ' ')
		q++;
	if (*q != ' ')
		return UINT64_MAX;
	q++;
	uint64_t v = 0;
	while (*q >= '0' && *q <= '9')
		v = v * 10u + (uint64_t)(*q++ - '0');
	return v;
}

#endif
