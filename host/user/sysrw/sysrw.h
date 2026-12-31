/*
 * B5 syscall rewrite, host side (x86_64 ring mode). Off unless XNU_UM_SYSRW=1. See stub.S / sysrw_tramp.S.
 * A trampoline event leaves the registers in the slot's TB_ block (RS_KIND 1) instead of a signal frame; FP state stays
 * live in the thread. Everything read from the slot is task-writable and is copied once and checked. A task can forge
 * any of it (its own slots and, through fs base, a sibling thread's): that only changes what XNU is told about this
 * task's own registers. No decision that frees, narrows or repoints memory may rest on it.
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#ifndef UM_SYSRW_H
#define UM_SYSRW_H

extern const char um_sysrw_entry[], um_sysrw_slow[], um_sysrw_end[];
#define SYSRW_FL_MASK 0x8d5ull          /* CF PF AF ZF SF OF: what the trampoline puts back */
#define SYSRW_MAX     1024u
static struct {
	int on;
	uint32_t n;
	uint64_t lo;                    /* VA of the trampoline range */
	uint64_t sysc[SYSRW_MAX];
	uint32_t nr[SYSRW_MAX];
	_Atomic uint64_t calls, slow, full, sync, sync_slow;
	_Atomic uint32_t *hist;         /* XNU_UM_SYSRW_STATS: calls that trapped, [class][number] */
} RW;

/* the 32-byte trampolines of n sites at VA lo: 32 bytes with the body's address, then one record per site */
int um_skas_sysrw_build(uint8_t *out, size_t len, uint64_t lo, const uint64_t *sysc, const uint32_t *nr,
			const uint8_t *r10set, uint32_t n)
{
	if (!(RW.on || RL.on) || n > SYSRW_MAX || len < 32ull * (n + 1) || (lo & 4095) || RW.n)
		return -EINVAL;
	const uint64_t body = STUB_VA(um_sysrw_entry);
	memset(out, 0xcc, 32ull * (n + 1));
	memcpy(out, &body, 8);
	for (uint32_t i = 0; i < n; i++) {
		uint8_t *p = out + 32ull * (i + 1);
		const int32_t rec = 6, ptr = -(int32_t)(32 * (i + 1) + 16);
		const uint64_t nr64 = nr[i];
		/* r10set: the site ran its `mov %rcx,%r10` before the patched instruction (Mach form): a nop instead */
		memcpy(p, r10set[i] ? "\x0f\x1f\x00" : "\x49\x89\xca", 3);
		memcpy(p + 3, "\x48\x8d\x0d", 3);
		memcpy(p + 6, &rec, 4);
		p[10] = 0xff; p[11] = 0x25;
		memcpy(p + 12, &ptr, 4);
		memcpy(p + 16, &sysc[i], 8);
		memcpy(p + 24, &nr64, 8);
		RW.sysc[i] = sysc[i];
		RW.nr[i] = nr[i];
	}
	RW.lo = lo;
	RW.n = n;               /* before the first uthread: ring_create copies the range into the slot */
	return 0;
}

#include "sysrw_guest.h"
/* XNU_UM_SYSRW_TEST=1: the sites of the stage 2 guest program (it maps and fills its own trampolines; nothing else is patched) */
static void rw_guest_table(void)
{
	static uint8_t page[4096];
	uint64_t sysc[RWG_N];
	static const uint32_t nr[RWG_N] = {
#define X(n, nr, m) nr,
		RWG_LIST(X)
#undef X
	};
	static const uint8_t set[RWG_N] = {
#define X(n, nr, m) m,
		RWG_LIST(X)
#undef X
	};
	for (uint32_t i = 0; i < RWG_N; i++)
		sysc[i] = RWG_SYSC(i);
	const int r = um_skas_sysrw_build(page, sizeof(page), RWG_TRAMP, sysc, nr, set, RWG_N);
	fprintf(stderr, "skas: DIAGNOSTIC: syscall rewrite for the guest test program (%d sites, body %#llx, rc %d)\n", (int)RWG_N,
		(unsigned long long)STUB_VA(um_sysrw_entry), r);
}

/* tell the slot's signal handler where the trampolines are */
static void rw_slot_range(uint8_t *rs)
{
	if (!RW.on || !RW.n)
		return;
	*RS64(rs, RS_SRWHI) = RW.lo + 32ull * (RW.n + 1);
	*RS64(rs, RS_SRWLO) = RW.lo;
	atomic_store(RS32(rs, RS_SRW), 1);
}

static inline uint64_t rw_fs_out(const struct skas_ut *t, uint64_t fsb) { return RW.on && fsb == ring_sva(t->slot) ? 0 : fsb; }
static inline uint64_t rw_fs_in(const struct skas_ut *t, uint64_t fsb) { return RW.on && fsb == 0 ? ring_sva(t->slot) : fsb; }
#define TBQ(rs, o) (*(volatile uint64_t *)((uint8_t *)(uintptr_t)(rs) + (o)))

/* the block of a trampoline event -> u; -1: not a record of ours */
static int rw_get(struct skas_ut *t, struct um_uregs *u, struct um_uevent *ev)
{
	const uint8_t *rs = t->rs;
	const uint64_t rec = TBQ(rs, TB_REC), off = rec - (RW.lo + 48);
	if (off & 31 || off >> 5 >= RW.n)
		return -1;
	const uint32_t i = (uint32_t)(off >> 5);
	const uint64_t fl = TBQ(rs, TB_FL);
	t->rw_ret = RW.sysc[i] + 2;
	t->rw_full = 0;
	u->r8 = TBQ(rs, TB_R8); u->r9 = TBQ(rs, TB_R9); u->r10 = TBQ(rs, TB_R10);
	u->r12 = TBQ(rs, TB_R12); u->r13 = TBQ(rs, TB_R13); u->r14 = TBQ(rs, TB_R14); u->r15 = TBQ(rs, TB_R15);
	u->rdi = TBQ(rs, TB_RDI); u->rsi = TBQ(rs, TB_RSI); u->rbp = TBQ(rs, TB_RBP); u->rbx = TBQ(rs, TB_RBX);
	u->rdx = TBQ(rs, TB_RDX); u->rsp = TBQ(rs, TB_RSP);
	u->rax = RW.nr[i];
	u->rflags = 0x202 | (fl >> 8 & 0xd5) | (fl & 1) << 11;
	u->r11 = t->rw_r11 = u->rflags;
	u->rcx = u->rip = t->rw_ret;
	u->cs = 0x2b; u->fs = 0; u->gs = 0;
	u->fs_base = 0;
	u->gs_base = t->rw_gs = TBQ(rs, RS_GSB);
	u->xsave_size = 0;              /* live in the thread: "keep" */
	ev->kind = UM_UEV_SYSCALL;
	ev->addr = t->rw_ret - 2;
	atomic_fetch_add_explicit(&RW.calls, 1, memory_order_relaxed);
	return 0;
}

/* a parked trampoline -> a parked signal frame (one extra round trip): 0, or -1 (task gone / broken) */
static int rw_force_frame(struct skas_ut *t)
{
	uint8_t *rs = t->rs;
	uint32_t sig;
	siginfo_t si;
	const uint32_t seen = atomic_load(RS32(rs, RS_EV));
	atomic_store(RS32(rs, RS_CMD), 0);
	atomic_store(RS32(rs, RS_KPEND), 0);
	atomic_store(RS32(rs, RS_SLOW), 1);
	atomic_fetch_add(RS32(rs, RS_RUN), 1);
	if (atomic_load(RS32(rs, RS_SSLEEP)))
		sys_futex((void *)RS32(rs, RS_RUN), FUTEX_WAKE, 1, NULL);
	if (ring_wait_ev(t, seen, G.spin_ns) < 0)
		return -1;
	atomic_store(RS32(rs, RS_SLOW), 0);
	atomic_fetch_add_explicit(&RW.slow, 1, memory_order_relaxed);
	if (atomic_load(RS32(rs, RS_KIND)) || ring_frame(t, &sig, &si) < 0 || sig != SIGILL ||
	    ((const struct k_ucontext *)(rs + t->uc_off))->gregs[REG_RIP] != STUB_VA(um_sysrw_slow))
		return -1;
	if (t->rw_full & 2) {           /* rw_apply_full's vector state, not loaded yet: the frame is below it in no case (RW_XMAX) */
		memcpy(t->rs + t->fp_off, rs + RS_ALT, 464);
		memcpy(t->rs + t->fp_off + 512, rs + RS_ALT + 512, atomic_load(&G.xsave_size) - 512);
	}
	t->rw_full = 0;
	t->rw_kind = 0;
	t->as->ring_rwk[t->slot] = 0;
	return 0;
}

/* u -> the block, as a whole new state. The image lies at the low end of the altstack, which is unused while the thread is parked in
   the trampoline; a kick's frame at the high end does not reach it. rw_full stays set until the thread has run: the block
   is then no longer what the thread's registers hold. 1: done; 0: needs a frame */
#define RW_XMAX 0xd00u
static int ring_xsave_ok(const uint8_t *x);
static int ring_put_xsave_padded(uint8_t *fp, const struct um_uregs *u, uint32_t hs);
static int rw_apply_full(struct skas_ut *t, const struct um_uregs *u)
{
	uint8_t *rs = t->rs;
	const uint32_t hs = atomic_load(&G.xsave_size);
	if (u->fs_base || u->rip >> 47 || u->rsp >> 47 || (u->rflags & ~(SYSRW_FL_MASK | 0x240400ull)) != 0x202 || hs > RW_XMAX ||
	    (u->xsave_size == hs && ring_xsave_ok(u->xsave)))
		return 0;
	uint32_t f = 1 | (t->rw_full & 2);
	if (u->xsave_size) {
		if (u->xsave_size == hs)
			memcpy(rs + RS_ALT, u->xsave, hs);
		else if (ring_put_xsave_padded(rs + RS_ALT, u, hs))
			return 0;
		TBQ(rs, RS_XMASK) = G.xfeatures & ~0x200ull;
		f |= 2;
	}
	TBQ(rs, TB_R8) = u->r8; TBQ(rs, TB_R9) = u->r9; TBQ(rs, TB_R10) = u->r10; TBQ(rs, TB_R11) = u->r11;
	TBQ(rs, TB_R12) = u->r12; TBQ(rs, TB_R13) = u->r13; TBQ(rs, TB_R14) = u->r14; TBQ(rs, TB_R15) = u->r15;
	TBQ(rs, TB_RDI) = u->rdi; TBQ(rs, TB_RSI) = u->rsi; TBQ(rs, TB_RBP) = u->rbp; TBQ(rs, TB_RBX) = u->rbx;
	TBQ(rs, TB_RDX) = u->rdx; TBQ(rs, TB_RAX) = u->rax; TBQ(rs, TB_RCX) = u->rcx; TBQ(rs, TB_RSP) = u->rsp;
	TBQ(rs, TB_RET) = u->rip; TBQ(rs, TB_EFL) = u->rflags; TBQ(rs, RS_GSB) = u->gs_base;
	TBQ(rs, RS_IRET) = u->rip; TBQ(rs, RS_IRET + 8) = 0x33; TBQ(rs, RS_IRET + 16) = u->rflags;
	TBQ(rs, RS_IRET + 24) = u->rsp; TBQ(rs, RS_IRET + 32) = 0x2b;
	t->rw_full = f;
	atomic_store(RS32(rs, RS_FULL), f);
	atomic_fetch_add_explicit(&RW.full, 1, memory_order_relaxed);
	atomic_store(RS32(rs, RS_KPEND), 0);
	atomic_store(RS32(rs, RS_CMD), 0);
	atomic_store_explicit(RS32(rs, RS_NAP), 0, memory_order_relaxed);  /* as in ring_apply */
	return 1;
}

/* the parked trampoline saves its live vector state to RS_ALT and parks again: 0; -1: not done, take a frame */
static int rw_xsave(struct skas_ut *t, uint32_t hs)
{
	uint8_t *rs = t->rs;
	if (hs > RW_XMAX)
		return -1;
	const uint32_t seen = atomic_load(RS32(rs, RS_EV));
	memset(rs + RS_ALT + 512, 0, 64);       /* XSAVE writes only the first word of the header */
	TBQ(rs, RS_XMASK) = G.xfeatures & ~0x200ull;
	atomic_store(RS32(rs, RS_CMD), 0);
	atomic_store(RS32(rs, RS_SLOW), 2);
	atomic_fetch_add(RS32(rs, RS_RUN), 1);
	if (atomic_load(RS32(rs, RS_SSLEEP)))
		sys_futex((void *)RS32(rs, RS_RUN), FUTEX_WAKE, 1, NULL);
	if (ring_wait_ev(t, seen, G.spin_ns) < 0)
		return -1;
	return atomic_exchange(RS32(rs, RS_SLOW), 0) == 3 && atomic_load(RS32(rs, RS_KIND)) == 1 ? 0 : -1;
}

/* UM_UREGS_FPSYNC: the vector state of a stopped thread, wherever it is parked. The registers stay with the caller */
static int64_t rw_fp_sync(struct skas_ut *t, struct um_uregs *u)
{
	const uint32_t hs = atomic_load(&G.xsave_size);
	if (atomic_load(&t->as->dead))
		return -5;
	atomic_fetch_add_explicit(&RW.sync, 1, memory_order_relaxed);
	if (t->rw_kind && ((t->rw_full & 2) || rw_xsave(t, hs) == 0)) {
		u->xsave_size = hs;
		memcpy(u->xsave, t->rs + RS_ALT, hs);
		if (G.xfeatures & 0x200) {      /* PKRU is not part of it: init state */
			static _Atomic uint32_t off;
			uint32_t a = 0xd, b = 0, c = 9, d = 0;
			if (!atomic_load(&off)) {
				__asm__ volatile("cpuid" : "+a"(a), "=b"(b), "+c"(c), "=d"(d));
				atomic_store(&off, b);
			}
			if (atomic_load(&off) && atomic_load(&off) + 8 <= hs)
				memset((uint8_t *)u->xsave + atomic_load(&off), 0, 8);
		}
		return 0;
	}
	if (t->rw_kind) {
		atomic_fetch_add_explicit(&RW.sync_slow, 1, memory_order_relaxed);
		if (rw_force_frame(t))
			return -5;
	}
	u->xsave_size = hs;
	memcpy(u->xsave, t->rs + t->fp_off, u->xsave_size);
	return 0;
}

/* for the tests: calls, new states without / with a frame, vector state fetched, of those by a frame */
void um_skas_sysrw_counts(uint64_t c[5]);
void um_skas_sysrw_counts(uint64_t c[5])
{
	c[0] = atomic_load(&RW.calls); c[1] = atomic_load(&RW.full); c[2] = atomic_load(&RW.slow);
	c[3] = atomic_load(&RW.sync); c[4] = atomic_load(&RW.sync_slow);
}

/* u -> the block, when only what a plain syscall return changes differs from it. 1: done; 0: needs a frame */
static int rw_apply(struct skas_ut *t, const struct um_uregs *u)
{
	uint8_t *rs = t->rs;
	if (t->rw_full || u->rip != t->rw_ret || u->rcx != t->rw_ret || u->r11 != t->rw_r11 || u->xsave_size || u->fs_base ||
	    u->gs_base != t->rw_gs || (u->rflags & ~SYSRW_FL_MASK) != 0x202 ||
	    u->r8 != TBQ(rs, TB_R8) || u->r9 != TBQ(rs, TB_R9) || u->r10 != TBQ(rs, TB_R10) || u->r12 != TBQ(rs, TB_R12) ||
	    u->r13 != TBQ(rs, TB_R13) || u->r14 != TBQ(rs, TB_R14) || u->r15 != TBQ(rs, TB_R15) || u->rdi != TBQ(rs, TB_RDI) ||
	    u->rsi != TBQ(rs, TB_RSI) || u->rbp != TBQ(rs, TB_RBP) || u->rbx != TBQ(rs, TB_RBX) || u->rsp != TBQ(rs, TB_RSP))
		return rw_apply_full(t, u);
	atomic_store_explicit(RS32(rs, RS_FULL), 0, memory_order_relaxed);
	TBQ(rs, TB_RCX) = t->rw_ret;
	TBQ(rs, TB_RAX) = u->rax;
	TBQ(rs, TB_RDX) = u->rdx;
	TBQ(rs, TB_RET) = t->rw_ret;
	TBQ(rs, TB_R11) = t->rw_r11;
	TBQ(rs, TB_EFL) = u->rflags;
	TBQ(rs, TB_FL) = (u->rflags & 0xd7) << 8 | (u->rflags >> 11 & 1);
	atomic_store(RS32(rs, RS_KPEND), 0);  /* seq_cst: before run_enter's store, so a kick sent after it counts */
	atomic_store(RS32(rs, RS_CMD), 0);
	atomic_store_explicit(RS32(rs, RS_NAP), 0, memory_order_relaxed);  /* as in ring_apply */
	return 1;
}
#endif
