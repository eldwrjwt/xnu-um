/*
 * as_batch of a VM whose libsystem_kernel is patched. XNU maps its own validated page as always; for a
 * read + execute mapping of a known page from the file window, the op's pa is replaced by the patched copy's. Rules:
 *  - the page's current bytes must match the generated table at every site, and the copy must equal the page elsewhere
 *  - a task that gets any other page there (private copy, write access, something else mapped over it), that maps over the
 *    trampolines, that XNU marks UM_AS_OP_ORIG, or that is about to run with the trace flag set (single step) goes back to
 *    the original pages, for good
 * Every intermediate state is runnable: the patch leaves all other instruction boundaries as they were, and the trampolines
 * stay mapped after a return to the originals. rw_lk orders the decisions of one task; as->lock is taken inside it.
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#ifndef UM_SYSRW_LIBLINK_H
#define UM_SYSRW_LIBLINK_H
#define RX (UM_PROT_READ | UM_PROT_EXEC)

static int rwl_init(void)
{
	uint32_t k = 0;
	for (uint32_t i = 0; i < RWL_N; i++)
		for (; k <= rwl_site[i].off >> 12; k++)
			RL.first[k] = i;
	for (; k <= RWL_PAGES; k++)
		RL.first[k] = RWL_N;
	RL.fd = memfd_create("um-sysrw", MFD_CLOEXEC | MFD_ALLOW_SEALING);
	if (RL.fd < 0 || ftruncate(RL.fd, RWL_WIN) < 0)
		return -errno;
	RL.mfd = RL.fd;
	if (um_ip_on) {                          /* no seal: the pages are written by whichever process needs one first */
		char p[40];
		snprintf(p, sizeof(p), "/proc/self/fd/%d", RL.fd);
		RL.mfd = open(p, O_RDONLY | O_CLOEXEC);
		if (RL.mfd < 0)
			return -errno;
		RL.mem = rwl_buf;
		um_ip_rw = 1;
		RL.on = 1;
		return 0;
	}
	RL.mem = mmap(NULL, RWL_WIN, PROT_READ | PROT_WRITE, MAP_SHARED, RL.fd, 0);
	if (RL.mem == MAP_FAILED || fcntl(RL.fd, F_ADD_SEALS, F_SEAL_FUTURE_WRITE | F_SEAL_GROW | F_SEAL_SHRINK) < 0)
		return -errno;                   /* no other writable mapping of it can be made from here on */
	RL.on = 1;
	return 0;
}

/* in-process: what was written to RL.mem goes to the file that the tasks map. 0 or -1 */
static int rwl_put_file(uint64_t off, uint64_t len)
{
	return !um_ip_on || pwrite(RL.fd, RL.mem + off, len, (off_t)off) == (ssize_t)len ? 0 : -1;
}

/* pg (a copy of the original page k) matches the table at every site: patch the copy and return 1 */
static int rwl_patch(uint8_t *pg, uint32_t k)
{
	for (uint32_t i = RL.first[k]; i < RL.first[k + 1]; i++) {
		uint8_t want[10], *p = pg + (rwl_site[i].off & 4095) - (rwl_site[i].mach ? 3 : 0);
		const int n = rwl_site[i].mach ? 3 : 0;
		want[n] = 0xb8;
		memcpy(want + n + 1, &rwl_site[i].nr, 4);
		memcpy(want + (n ? 0 : 5), "\x49\x89\xca", 3);
		memcpy(want + 8, "\x0f\x05", 2);
		if (memcmp(p, want, 10))
			return 0;
	}
	for (uint32_t i = RL.first[k]; i < RL.first[k + 1]; i++) {
		/* both ends move with the slide of this boot, except the trampolines */
		const uint64_t va = atomic_load(&RL.base) + rwl_site[i].off;
		const int32_t rel = (int32_t)((int64_t)(RWL_TRAMP + 32ull * (i + 1)) - (int64_t)(va + 5));
		uint8_t *p = pg + (rwl_site[i].off & 4095);
		p[0] = 0xe9;
		memcpy(p + 1, &rel, 4);
	}
	return 1;
}

static int rwl_read(uint64_t pa, uint8_t *pg)
{
	int fd;
	uint64_t off, id, left;
	memset(pg, 0, 4096);                     /* in-process: Linux must find the kernel stack's pages mapped here */
	return !DX.lookup || DX.lookup(pa, 4096, &fd, &off, &id, &left) || left < 4096 || pread(fd, pg, 4096, (off_t)off) != 4096 ? -1 : 0;
}

/* the first library page of the boot tells where the shared region slid to; then the trampolines are written */
static int rwl_learn(uint64_t va, uint64_t pa)
{
	uint8_t pg[4096], cp[4096];
	if (rwl_read(pa, pg))
		return 0;
	pthread_mutex_lock(&RL.lk);
	for (uint32_t k = 0; k < RWL_PAGES && !atomic_load(&RL.base); k++) {
		const uint64_t base = va - 4096ull * k;
		if (RL.first[k + 1] - RL.first[k] < 8 || base < RWL_VA || base - RWL_VA >= 0x60000000ull)
			continue;
		memcpy(cp, pg, 4096);
		if (!rwl_patch(cp, k))
			continue;
		static uint64_t sysc[RWL_N];
		static uint32_t nr[RWL_N];
		static uint8_t set[RWL_N];
		for (uint32_t i = 0; i < RWL_N; i++) {
			sysc[i] = base + rwl_site[i].off + (rwl_site[i].mach ? 5 : 8);
			nr[i] = rwl_site[i].nr;
			set[i] = rwl_site[i].mach;
		}
		int r = um_skas_sysrw_build(RL.mem, 4096ull * RWL_TPG, RWL_TRAMP, sysc, nr, set, RWL_N);
		if (!r && um_ip_on) {
			const uint64_t body = (uint64_t)(uintptr_t)(um_ip_upkru ? um_ip_tramp_pk : um_ip_tramp);
			memcpy(RL.mem + RWL_IPTR, RL.mem, 4096ull * RWL_TPG);
			memcpy(RL.mem + RWL_IPTR, &body, 8);
			r = rwl_put_file(0, 4096ull * RWL_TPG) | rwl_put_file(RWL_IPTR, 4096ull * RWL_TPG);
		}
		if (r) {
			fprintf(stderr, "skas: syscall rewrite: trampolines: error %d, off\n", r);
			RL.tries = UINT32_MAX / 2;
			break;
		}
		atomic_store(&RL.base, base);
		fprintf(stderr, "skas: syscall rewrite: libsystem_kernel found, %u sites in %u pages; %u KiB for the VM\n", RWL_N,
			RWL_PAGES, (unsigned)(RWL_WIN >> 10));
	}
	if (!atomic_load(&RL.base) && ++RL.tries == 200000)
		fprintf(stderr, "skas: syscall rewrite: no known libsystem_kernel page in 200000 mappings, no longer looking\n");
	pthread_mutex_unlock(&RL.lk);
	return atomic_load(&RL.base) != 0;
}

/* may this mapping use the patched copy of page k? */
static int rwl_page_ok(uint32_t k, uint64_t pa)
{
	uint8_t pg[4096], *c = RL.mem + 4096ull * (RWL_TPG + k);
	if (RL.first[k] == RL.first[k + 1] || rwl_read(pa, pg) || !rwl_patch(pg, k))
		return 0;
	pthread_mutex_lock(&RL.lk);
	if (!(RL.have & 1u << k)) {
		memcpy(c, pg, 4096);             /* before its first mapping; never written again */
		if (rwl_put_file(4096ull * (RWL_TPG + k), 4096)) {
			pthread_mutex_unlock(&RL.lk);
			return 0;
		}
		RL.have |= 1u << k;
	}
	pthread_mutex_unlock(&RL.lk);
	return !memcmp(c, pg, 4096);
}

struct rwl_out { struct um_as_op *v; uint32_t n; };
static inline void rwl_put(struct rwl_out *o, uint32_t op, uint32_t prot, uint64_t va, uint64_t pa, uint64_t size)
{
	if (size)
		o->v[o->n++] = (struct um_as_op){ op, prot, va, pa, size };
}

/* back to the original pages, for good; before the op that caused it */
static void rwl_off(struct skas_as *as, struct rwl_out *o, _Atomic uint64_t *why)
{
	if (as->rw_off)
		return;
	as->rw_off = 1;
	atomic_fetch_add_explicit(why, 1, memory_order_relaxed);
	const uint64_t base = atomic_load(&RL.base);
	for (uint32_t k = 0; k < RWL_PAGES; k++)
		if (as->rw_map & 1u << k) {
			rwl_put(o, 1, as->rw_pg[k].prot, base + 4096ull * k, as->rw_pg[k].pa, 4096);
			atomic_fetch_add_explicit(&RL.reverts, 1, memory_order_relaxed);
		}
	as->rw_map = 0;
}

/* the trampolines and, for slots made before the library was seen, their range (stub.S sysrw_hook) */
static void rwl_tramp(struct skas_as *as, struct rwl_out *o)
{
	if (as->rw_tr)
		return;
	as->rw_tr = 1;
	atomic_fetch_add_explicit(&RL.tasks, 1, memory_order_relaxed);
	pthread_mutex_lock(&as->lock);
	for (uint32_t i = 0; i < RING_NSLOTS; i++)
		if (as->ring_used[i >> 6] & 1ull << (i & 63))
			rw_slot_range(ring_hva(as, i));
	pthread_mutex_unlock(&as->lock);
	rwl_put(o, 1, RX, RWL_TRAMP, RWL_PA + (as->ip ? RWL_IPTR : 0), 4096ull * RWL_TPG);
}

static void rwl_op(struct skas_as *as, struct rwl_out *o, const struct um_as_op *p)
{
	const uint64_t base = atomic_load(&RL.base), lend = base + 4096ull * RWL_PAGES, end = p->va + p->size;
	const uint32_t op = p->op & UM_AS_OP_MASK, fl = p->op & (UM_AS_OP_ADDITIVE | UM_AS_OP_COPY);
	const int lib = p->va < lend && end > base;
	if (p->op & UM_AS_OP_ORIG)
		rwl_off(as, o, &RL.off_ask);
	if (!base || ((p->va | p->size) & 4095) || end < p->va) {
		rwl_put(o, op | fl, p->prot, p->va, p->pa, p->size);
		return;
	}
	if (lib && op != 3)
		for (uint32_t k = 0; k < RWL_PAGES; k++)       /* what this op replaces needs no return to the original */
			if (base + 4096ull * k >= p->va && base + 4096ull * k < end)
				as->rw_map &= ~(1u << k);
	if (as->rw_tr && p->va < RWL_TRAMP + 4096ull * RWL_TPG && end > RWL_TRAMP)
		rwl_off(as, o, &RL.off_tramp);
	if (lib && op != 2 && (p->prot & UM_PROT_WRITE))
		rwl_off(as, o, &RL.off_write);
	else if (lib && op == 1 && !dax_pa(p->pa))
		rwl_off(as, o, &RL.off_copy);
	if (lib && op == 3)
		for (uint32_t k = 0; k < RWL_PAGES; k++)
			if (base + 4096ull * k >= p->va && base + 4096ull * k < end)
				as->rw_pg[k].prot = (uint8_t)p->prot;
	if (!lib || op != 1 || p->prot != RX || as->rw_off) {
		rwl_put(o, op | fl, p->prot, p->va, p->pa, p->size);
		return;
	}
	const uint64_t a = p->va > base ? p->va : base, b = end < lend ? end : lend;
	rwl_put(o, op | fl, RX, p->va, p->pa, a - p->va);
	for (uint64_t va = a; va < b; va += 4096) {
		const uint32_t k = (uint32_t)((va - base) >> 12);
		const uint64_t pa = p->pa + (va - p->va);
		if (rwl_page_ok(k, pa)) {
			rwl_tramp(as, o);
			as->rw_map |= 1u << k;
			as->rw_pg[k].pa = pa;
			as->rw_pg[k].prot = RX;
			atomic_fetch_add_explicit(&RL.maps, 1, memory_order_relaxed);
			rwl_put(o, op | fl, RX, va, RWL_PA + 4096ull * (RWL_TPG + k), 4096);
		} else {
			atomic_fetch_add_explicit(&RL.plain, 1, memory_order_relaxed);
			rwl_put(o, op | fl, RX, va, pa, 4096);
		}
	}
	rwl_put(o, op | fl, RX, b, p->pa + (b - p->va), end - b);
}

static int64_t UM_HCALL skas_as_batch(um_as_t h, const struct um_as_op *ops, uint32_t n)
{
	if (!RL.on || !ops || !n || atomic_load_explicit(&RL.kok, memory_order_relaxed) <= 0)
		return as_batch_host(h, ops, n);
	uint64_t base = atomic_load(&RL.base);
	uint32_t hit = 0;
	for (uint32_t i = 0; i < n; i++) {
		const struct um_as_op *p = &ops[i];
		const uint64_t end = p->va + p->size;
		if (!base && (p->op & UM_AS_OP_MASK) == 1 && p->prot == RX && p->va >= RWL_CACHE && dax_pa(p->pa) && RL.tries < 200000)
			for (uint64_t va = p->va; va < end && !base; va += 4096)
				if (rwl_learn(va, p->pa + (va - p->va)))
					base = atomic_load(&RL.base);
		hit += (p->op & UM_AS_OP_ORIG) || (base && ((p->va < base + 4096ull * RWL_PAGES && end > base) ||
							   (p->va < RWL_TRAMP + 4096ull * RWL_TPG && end > RWL_TRAMP)));
	}
	struct skas_as *as = hit ? as_get(h) : NULL;
	if (!as || !(as->ip ? RL.ip : RL.ring))
		return as_batch_host(h, ops, n);
	struct rwl_out o = { malloc((n + (size_t)hit * (RWL_PAGES + 2) + RWL_PAGES + 1) * sizeof(*o.v)), 0 };
	if (!o.v)
		return -12;
	pthread_mutex_lock(&as->rw_lk);
	for (uint32_t i = 0; i < n; i++)
		rwl_op(as, &o, &ops[i]);
	const int64_t r = as_batch_host(h, o.v, o.n);
	pthread_mutex_unlock(&as->rw_lk);
	free(o.v);
	return r;
}

/* before a thread runs with the trace flag: a trap inside a trampoline would show XNU host code addresses, and one between
   RS_KIND = 1 and the post would lose the call. Always through rw_lk: rw_off is set before the originals are queued, so a
   second stepping thread must wait for the first one's as_batch, not just see the flag. Set also in a task without library
   pages yet: a map on another vCPU then uses the originals. 0, or as_batch's error */
static int64_t rwl_step(struct skas_as *as)
{
	struct um_as_op v[RWL_PAGES];
	struct rwl_out o = { v, 0 };
	pthread_mutex_lock(&as->rw_lk);
	rwl_off(as, &o, &RL.off_step);
	const int64_t r = o.n ? as_batch_host(as->h, v, o.n) : 0;
	pthread_mutex_unlock(&as->rw_lk);
	return r;
}

static void rwl_stats(void)
{
	if (RL.on)
		fprintf(stderr, "skas: syscall rewrite: %llu calls through trampolines (%llu new states without a signal frame, %llu with one; vector state fetched %llu times, %llu by a frame); library pages: "
			"%llu tasks, %llu patched maps, %llu left original, %u of %u pages built; back to original: %llu asked, %llu private "
			"copy, %llu write, %llu trampoline range, %llu single step (%llu pages)\n",
#define V(x) (unsigned long long)atomic_load(&(x))
			V(RW.calls), V(RW.full), V(RW.slow), V(RW.sync), V(RW.sync_slow), V(RL.tasks), V(RL.maps), V(RL.plain), __builtin_popcount(RL.have), RWL_PAGES, V(RL.off_ask),
			V(RL.off_copy), V(RL.off_write), V(RL.off_tramp), V(RL.off_step), V(RL.reverts));
#undef V
	/* the calls that trapped: total, then the most frequent (class:number=count; class 1 Mach, 2 Unix, 3 machine-dependent) */
	if (!RL.on || !RW.hist)
		return;
	static uint32_t h[4096];
	uint64_t all = 0;
	char l[600];
	int n = 0;
	for (int i = 0; i < 4096; i++)
		all += h[i] = atomic_load_explicit(&RW.hist[i], memory_order_relaxed);
	for (int k = 0; k < 24; k++) {
		int b = 0;
		for (int i = 1; i < 4096; i++)
			if (h[i] > h[b])
				b = i;
		if (!h[b])
			break;
		n += snprintf(l + n, sizeof(l) - (size_t)n, " %d:%d=%u", b >> 10, b & 1023, h[b]);
		h[b] = 0;
	}
	fprintf(stderr, "skas: syscall rewrite: %llu calls trapped:%.*s\n", (unsigned long long)all, n, l);
}
/* XNU_UM_SYSRW_STATS=<seconds> (diagnostics): the host leaves with _exit(), so the counters are printed as it runs */
static void *rwl_stats_thread(void *a)
{
	for (;;) {
		sleep((unsigned)(uintptr_t)a);
		rwl_stats();
	}
	return NULL;
}
#undef RX
#endif
