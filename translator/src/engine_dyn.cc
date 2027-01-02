/* Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * The engine interface on top of our copy of dynarmic (0BSD, work/dyn plus patches/). */
#include "engine.h"
#ifdef A64_PAGES
#include "pages.h"
#endif
#include "soft.h"

#include <algorithm>
#include <atomic>
#include <bitset>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <exception>
#include <memory>
#include <mutex>
#include <new>
#include <tuple>
#include <utility>
#include <unordered_set>
#include <vector>

#include <signal.h>
#include <unistd.h>
#ifdef __APPLE__
#include <mach-o/loader.h>
#include <sys/ucontext.h>
#else
#include <ucontext.h>
#endif

#include "dynarmic/backend/x64/a64_saved.h"
#include "dynarmic/common/crypto/qarma.h"
#include "dynarmic/interface/A64/a64.h"
#include "dynarmic/interface/exclusive_monitor.h"

namespace A = Dynarmic::A64;
using Dynarmic::HaltReason;
using u8 = std::uint8_t;
using u16 = std::uint16_t;
using u32 = std::uint32_t;
using u64 = std::uint64_t;

extern "C" {
extern char a64g_begin[], a64g_end[], a64g_fail[], a64g_begin16[], a64g_end16[], a64g_fail16[];
int a64g_ld1(u64, void *), a64g_ld2(u64, void *), a64g_ld4(u64, void *), a64g_ld8(u64, void *), a64g_ld16(u64, void *);
int a64g_st1(u64, const void *), a64g_st2(u64, const void *), a64g_st4(u64, const void *), a64g_st8(u64, const void *),
	a64g_st16(u64, const void *);
int a64g_cas1(u64, void *, const void *), a64g_cas2(u64, void *, const void *), a64g_cas4(u64, void *, const void *),
	a64g_cas8(u64, void *, const void *), a64g_cas16(u64, void *, const void *);
}

static constexpr size_t kMaxCpus = 4096;
static constexpr HaltReason kStop = HaltReason::UserDefined1, kKick = HaltReason::UserDefined2, kOut = HaltReason::UserDefined3;

static constexpr u32 kDIT = 1u << 24, kSSBS = 1u << 12;

struct a64_cpu {
	std::unique_ptr<A::Jit> jit;
	u64 tpidrro = 0, tpidr = 0;
	a64_event ev{};
	u64 ev_pc = 0;
	bool ev_has_pc = false;
	size_t slot = 0;
	u32 pst = 0;			/* PSTATE.DIT and SSBS */
	std::atomic<bool> inside{false};	/* in translated code, or on the way in */
	std::atomic<u64> entry{0};		/* how often it went in */
	std::atomic<bool> awaited{false};	/* somebody waits for it to come out: see g_leaving */
};

static a64_config g_conf;
static std::shared_ptr<A::Jit::SharedCode> g_shared;
static std::mutex g_slots_mu;
static std::bitset<kMaxCpus> g_slots;
static a64_cpu *g_cpus[kMaxCpus];	/* under g_slots_mu */
/* The code cache is nearly full. The thread that sees it first outside takes g_clear_mu, closes the door, asks all others out, clears once and
 * opens. A thread asked out has exact registers and goes on by a new translation. Order: g_clear_mu, g_slots_mu, the engine's lock. A thread
 * that the program itself has suspended inside translated code holds this up until it is resumed. */
static std::mutex g_clear_mu;
static std::atomic<bool> g_low{false}, g_clearing{false};
static std::atomic<u64> g_cleared{0};
/* Closed files of saved translations: their code goes when every thread that was inside when they were closed has come out once. Nobody waits
 * for that: the last of them does it on its way out. Under g_slots_mu, oldest first; a thread that is awaited in one is in all later ones, too. */
struct leaving {
	u64 closes;
	std::vector<std::pair<a64_cpu *, u64>> who;	/* and which time it was inside */
};
static std::deque<leaving> &g_leaving = *new std::deque<leaving>;	/* never destroyed: threads still run while the process ends */
static A::UserConfig g_uc;
static thread_local a64_cpu *t_cpu;
static thread_local int t_sig, t_code;
static thread_local u64 t_addr;

static void stop(enum a64_stop why, u32 arg, u64 addr)
{
	a64_cpu *c = t_cpu;
	if (c->ev.why == A64_NONE)
		c->ev = a64_event{why, arg, addr, 0, 0};
	c->jit->HaltExecution(kStop);
}

/* Loads and stores ignore the top byte. Anything else above 47 bits is refused here: it can only be a bad pointer. */
static bool data_address(u64 &a)
{
	a = a << 8 >> 8;
	return a >> 47 == 0;
}

/* size: of the access. One that crosses into a bad page is reported with that page's first byte, as the host does. */
static void refused(u64 addr, bool write, bool tried, size_t size)
{
	a64_cpu *c = t_cpu;
	if (tried && t_addr - addr < size)
		addr = t_addr;
	if (c->ev.why == A64_NONE)
		c->ev = a64_event{A64_FAULT, write, addr, tried ? t_sig : 0, tried ? t_code : 0};
	c->jit->HaltExecution(HaltReason::MemoryAbort);
}

#if defined(A64_PAGES) && !defined(A64_PAGES_SAME)
static constexpr u64 kPage = A64_PAGE;

static int missing(u64 a)	/* as guard.S reports a refused access; no signal stands behind it */
{
	t_sig = t_code = 0;
	t_addr = a;
	return 1;
}

/* An access over the end of a page: both pages are looked up before a byte is moved. Byte by byte, as such an access need not be atomic. */
static int across(u64 a, size_t n, bool write, void *v)
{
	const size_t first = kPage - (a & (kPage - 1));
	char *p[2] = {static_cast<char *>(a64_pages_at(g_conf.pages, a, write)), static_cast<char *>(a64_pages_at(g_conf.pages, a + first, write))};
	if (!p[0] || !p[1])
		return missing(p[0] ? a + first : a);
	for (size_t i = 0; i < n; i++) {
		const u64 at = reinterpret_cast<u64>(i < first ? p[0] + i : p[1] + (i - first));
		char *b = static_cast<char *>(v) + i;
		if (write ? a64g_st1(at, b) : a64g_ld1(at, b))
			return 1;
	}
	return 0;
}
#endif

/* One of guard.S's functions at a guest address of n bytes. */
template<auto fn, typename... P> static int guest(u64 a, [[maybe_unused]] size_t n, [[maybe_unused]] bool write, P... p)
{
#if defined(A64_PAGES) && !defined(A64_PAGES_SAME)
	if (g_conf.pages) {
		if ((a & (kPage - 1)) + n > kPage) {
			if constexpr (sizeof...(P) == 1)
				return across(a, n, write, const_cast<void *>(static_cast<const void *>(p))...);
			else
				return missing(a);	/* an exchange must be atomic: the architecture wants an alignment fault */
		}
		void *h = a64_pages_at(g_conf.pages, a, write);
		if (!h)
			return missing(a);
		a = reinterpret_cast<u64>(h);
	}
#endif
	return fn(a, p...);
}

template<typename T, auto fn> static T load(u64 a)
{
	T v{};
	bool ok = data_address(a);
	if (!ok || guest<fn>(a, sizeof v, false, &v))
		refused(a, false, ok, sizeof v);
	return v;
}
template<typename T, auto fn> static void store(u64 a, T v)
{
	bool ok = data_address(a);
	if (!ok || guest<fn>(a, sizeof v, true, &v))
		refused(a, true, ok, sizeof v);
}
template<typename T, auto fn> static bool cas(u64 a, T v, T expected)
{
	bool ok = data_address(a);
	int r = ok ? guest<fn>(a, sizeof v, true, &expected, &v) : 1;
	if (r == 1)
		refused(a, true, ok, sizeof v);
	return r == 0;
}

struct Callbacks final : A::UserCallbacks {
	std::optional<u32> MemoryReadCode(u64 a) override
	{
		u32 w;
		if (a >> 47 || (a & 3) || !g_conf.may_exec(a) || (g_conf.read_code ? !g_conf.read_code(a, &w, 4) : guest<a64g_ld4>(a, 4, false, &w)))
			return std::nullopt;
		return w;
	}
	u8 MemoryRead8(u64 a) override { return load<u8, a64g_ld1>(a); }
	u16 MemoryRead16(u64 a) override { return load<u16, a64g_ld2>(a); }
	u32 MemoryRead32(u64 a) override { return load<u32, a64g_ld4>(a); }
	u64 MemoryRead64(u64 a) override { return load<u64, a64g_ld8>(a); }
	A::Vector MemoryRead128(u64 a) override { return load<A::Vector, a64g_ld16>(a); }
	void MemoryWrite8(u64 a, u8 v) override { store<u8, a64g_st1>(a, v); }
	void MemoryWrite16(u64 a, u16 v) override { store<u16, a64g_st2>(a, v); }
	void MemoryWrite32(u64 a, u32 v) override { store<u32, a64g_st4>(a, v); }
	void MemoryWrite64(u64 a, u64 v) override { store<u64, a64g_st8>(a, v); }
	void MemoryWrite128(u64 a, A::Vector v) override { store<A::Vector, a64g_st16>(a, v); }
	bool MemoryWriteExclusive8(u64 a, u8 v, u8 e) override { return cas<u8, a64g_cas1>(a, v, e); }
	bool MemoryWriteExclusive16(u64 a, u16 v, u16 e) override { return cas<u16, a64g_cas2>(a, v, e); }
	bool MemoryWriteExclusive32(u64 a, u32 v, u32 e) override { return cas<u32, a64g_cas4>(a, v, e); }
	bool MemoryWriteExclusive64(u64 a, u64 v, u64 e) override { return cas<u64, a64g_cas8>(a, v, e); }
	bool MemoryWriteExclusive128(u64 a, A::Vector v, A::Vector e) override
	{
		if (a & 15) {	/* the architecture wants an alignment fault */
			refused(a, true, false, 16);
			return false;
		}
		return cas<A::Vector, a64g_cas16>(a, v, e);
	}
	A::AtomicCompareExchangeResult MemoryAtomicCompareExchange(u64 a, size_t n, void *expected, const void *desired) override
	{
		using R = A::AtomicCompareExchangeResult;
		bool ok = data_address(a) && (n < 16 || !(a & 15));
		int r = 1;
		if (ok)
			r = n == 1 ? guest<a64g_cas1>(a, n, true, expected, desired) : n == 2 ? guest<a64g_cas2>(a, n, true, expected, desired)
				: n == 4 ? guest<a64g_cas4>(a, n, true, expected, desired) : n == 8 ? guest<a64g_cas8>(a, n, true, expected, desired)
				: guest<a64g_cas16>(a, n, true, expected, desired);
		if (r == 1) {
			refused(a, true, ok, n);
			return R::Abort;
		}
		return r ? R::Mismatch : R::Exchanged;
	}

	/* PSTATE.DIT (timing must not depend on data; dyld and libcorecrypto of macOS 27 set it) and SSBS (speculation): two bits per thread that are stored and read
	 * back, with no effect. x86_64 has no such switch for user programs, so the promise behind DIT is not kept. They start as 0, also in a signal handler. */
	static bool pstate_bit(u32 w, u64 *x)
	{
		const u32 reg = w & 0xffdfffe0, imm = w & 0xfffffeff, t = w & 31;
		const u32 bit = reg == 0xd51b42a0 || imm == 0xd503405f ? kDIT : reg == 0xd51b42c0 || imm == 0xd503403f ? kSSBS : 0;
		u32 &pst = t_cpu->pst;
		if (!bit)
			return false;
		if (imm == 0xd503405f || imm == 0xd503403f) {		/* msr DIT, #0 or #1 */
			pst = w & 0x100 ? pst | bit : pst & ~bit;
		} else if (w & 0x200000) {				/* mrs */
			if (t != 31)
				x[t] = pst & bit;
		} else {
			pst = (pst & ~bit) | (t != 31 ? static_cast<u32>(x[t]) & bit : 0);
		}
		return true;
	}

	/* n instructions in a row that the engine does not know. The registers are in the state; pc must move on. */
	void InterpreterFallback(u64 pc, size_t n) override
	{
		A::Jit &j = *t_cpu->jit;
		auto s = j.GetStatePointers();
		for (; n; n--, pc += 4) {
			const u32 before = j.GetFpsr();
			u32 fpsr = before;
			const u32 w = word(pc);
			if (!pstate_bit(w, s.reg) && !a64_soft(w, s.reg, s.vec, j.GetFpcr(), &fpsr)) {
				unknown(pc);
				return;
			}
			if (fpsr != before)
				j.SetFpsr(fpsr);
			*s.pc = pc + 4;
		}
	}
	void CallSVC(u32 imm) override { stop(A64_SVC, imm, 0); }
	void ExceptionRaised(u64 pc, A::Exception e) override
	{
		if (e == A::Exception::NoExecuteFault) {
			stop(A64_FETCH, 0, pc);
			at(pc);
		} else if (e == A::Exception::Breakpoint) {
			stop(A64_BRK, word(pc) >> 5 & 0xffff, pc);
			at(pc);
		} else {
			unknown(pc);
		}
	}
	void InstructionCacheOperationRaised(A::InstructionCacheOperation op, u64 a) override
	{
		if (op == A::InstructionCacheOperation::InvalidateByVAToPoU)
			a64_invalidate(a << 8 >> 8 & ~63ull, 64);
		else
			t_cpu->jit->ClearCache();
	}
	void AddTicks(u64) override {}
	u64 GetTicksRemaining() override { return 1ull << 40; }
	u64 GetCNTPCT() override { return g_conf.counter(); }

private:
	static u32 word(u64 pc)
	{
		u32 w = 0;
		guest<a64g_ld4>(pc, 4, false, &w);
		return w;
	}
	static void at(u64 pc)
	{
		t_cpu->ev_pc = pc;
		t_cpu->ev_has_pc = true;
	}
	static void unknown(u64 pc)
	{
		stop(A64_UNDEF, word(pc), pc);
		at(pc);
	}
};
static Callbacks g_cb;

uint64_t a64_sign(uint64_t ptr, enum a64_key key, uint64_t modifier)
{
	return g_conf.pac_off ? ptr : Dynarmic::Common::Crypto::PointerSign(ptr, modifier, &(*g_uc.ptrauth_address_keys)[key], key >= A64_DA);
}

uint64_t a64_auth(uint64_t ptr, enum a64_key key, uint64_t modifier)
{
	return g_conf.pac_off ? ptr : Dynarmic::Common::Crypto::PointerAuthenticate(ptr, modifier, &(*g_uc.ptrauth_address_keys)[key], key >= A64_DA);
}

static void cache_low()		/* from the engine, with its lock held */
{
	g_low = true;
	if (t_cpu)
		t_cpu->jit->HaltExecution(kOut);
}

static void all_out()		/* g_clear_mu is held; until g_clearing is taken back nobody goes in */
{
	g_clearing = true;
	const u64 t0 = g_conf.counter();
	unsigned told = 0;
	for (;;) {			/* a thread that was just coming in sees g_clearing or gets the halt */
		bool in = false;
		u64 who = 0;
		{
			std::lock_guard<std::mutex> s(g_slots_mu);
			for (a64_cpu *c : g_cpus)
				if (c && c->inside) {
					c->jit->HaltExecution(kOut);
					in = true;
					who = c->tpidrro;
				}
		}
		if (!in)
			break;
		const unsigned s = static_cast<unsigned>((g_conf.counter() - t0) / g_conf.counter_hz);
		if (s != told)
			g_conf.stuck(told = s, who);
		usleep(20);
	}
}

static void clear_code()		/* this thread is outside and holds nothing */
{
	std::lock_guard<std::mutex> l(g_clear_mu);
	if (!g_low)
		return;			/* another thread did it while this one waited */
	all_out();
	A::Jit::ClearSharedCode(*g_shared);
	{
		std::lock_guard<std::mutex> s(g_slots_mu);
		for (a64_cpu *c : g_cpus)
			if (c)
				c->jit->ForgetReturns();
	}
	g_cleared++;
	g_low = false;
	g_clearing = false;
}

void a64_visit(void (*fn)(uint64_t *pc))
{
	std::lock_guard<std::mutex> l(g_clear_mu);
	all_out();
	{
		std::lock_guard<std::mutex> s(g_slots_mu);
		for (a64_cpu *c : g_cpus)
			if (c)
				fn(c->jit->GetStatePointers().pc);
	}
	g_clearing = false;
}

void a64_code_memory(uint64_t *at, size_t *len)
{
	auto m = A::Jit::CodeMemory(*g_shared);
	*at = m.first;
	*len = m.second;
}

static u64 all_left()		/* g_slots_mu is held. Up to which one every closed file is without a thread; 0: nothing new */
{
	u64 closes = 0;
	while (!g_leaving.empty()) {
		auto &who = g_leaving.front().who;
		std::erase_if(who, [](const auto &w) { return !w.first->inside || w.first->entry != w.second; });
		if (!who.empty())
			break;
		closes = std::max(closes, g_leaving.front().closes);	/* two closers may come here in the other order */
		g_leaving.pop_front();
	}
	return closes;
}

/* Without g_slots_mu, so that other threads come and go meanwhile. A mutex that is taken again at once leaves nobody else a chance: hence the sleep. */
static void free_left(u64 closes)
{
	while (closes && A::Jit::FreeSaved(*g_shared, closes))
		usleep(20);
}

/* Nothing leads into these files' code any more, as the engine's lock was held for that. A thread that goes in from here on can not get there. */
static void let_leave(u64 closes)
{
	std::unique_lock<std::mutex> s(g_slots_mu);
	leaving l{closes, {}};
	for (a64_cpu *c : g_cpus) {
		if (!c)
			continue;
		c->awaited = true;	/* before the look: it comes out before that, or it sees this */
		const u64 entry = c->entry;
		if (c->inside) {
			l.who.emplace_back(c, entry);
			c->jit->HaltExecution(kOut);
		} else
			c->awaited = false;	/* and no older note of it holds any more */
	}
	g_leaving.push_back(std::move(l));
	const u64 left = all_left();
	s.unlock();
	free_left(left);
}

static void come_out(a64_cpu *c)
{
#ifdef TEST_DOOR	/* the first TEST_DOORS threads that are awaited stay at the door until this many closed files wait for them, then go on at the same time; for our own tests */
	static std::atomic<int> door{0};
	if (c->awaited && door.fetch_add(1) < TEST_DOORS) {
		size_t n = 0;
		for (; n < TEST_DOOR; usleep(1000)) {
			std::lock_guard<std::mutex> s(g_slots_mu);
			n = g_leaving.size();
		}
		std::fprintf(stderr, "test door: a thread leaves it, %zu closed files waited\n", n);
	}
#endif
	c->inside = false;		/* its pc is final: a64_visit may change it from here on */
	if (c->awaited && c->awaited.exchange(false)) {
		std::unique_lock<std::mutex> s(g_slots_mu);
		const u64 left = all_left();
		s.unlock();
		free_left(left);
	}
}

static void go_in(a64_cpu *c)
{
	for (;;) {
		c->entry.store(c->entry.load(std::memory_order_relaxed) + 1, std::memory_order_release);	/* a new number each time: no older note fits */
		c->inside = true;
		if (!g_low && !g_clearing)
			return;
		c->inside = false;
		clear_code();		/* does it, or waits at the lock until it is done */
	}
}

const char *a64_refused = "mmap";

int a64_engine_init(const a64_config *cfg)
{
#if defined(A64_PAGES) && !defined(A64_PAGES_SAME)
	if (cfg->pages && (cfg->keep || cfg->saved_wanted || cfg->saved_space)) {	/* their code is read inside a64_run and at host addresses */
		a64_refused = "saved translations with a table of pages";
		return EINVAL;
	}
#endif
	g_conf = *cfg;
#ifdef A64_PAGES_SAME
	if (!(g_conf.pages = a64_pages_same()))
		return ENOMEM;
	cfg = &g_conf;
#endif
	A::UserConfig &u = g_uc;
	u.callbacks = &g_cb;
	u.global_monitor = new Dynarmic::ExclusiveMonitor(kMaxCpus);
	u.ptrauth_address_layout = A::PAuthAddressLayout{47, false, true};
	auto &k = cfg->keys.k;
	u.ptrauth_address_keys = {{{k[0][1], k[0][0]}, {k[1][1], k[1][0]}, {k[2][1], k[2][0]}, {k[3][1], k[3][0]}}};
	u.ptrauth_generic_key = {k[4][1], k[4][0]};
	u.ptrauth_address_keys_disabled = cfg->pac_off;
	u.cntfrq_el0 = cfg->counter_hz;
	u.wall_clock_cntpct = true;
	u.enable_cycle_counting = false;
	u.check_halt_on_memory_access = true;	/* exact registers and pc at a refused access */
	u.flags_undefined_across_calls = false;
	u.shared_translations = true;
	u.record_blocks = cfg->count_blocks;
	u.keep_places = cfg->keep;
	u.code_cache_size = cfg->code_cache_bytes;
	u.code_cache_low = cache_low;
	u.saved_wanted = cfg->saved_wanted;
	u.saved_made = cfg->saved_made;
	/* The engine starts a block only with 1 MiB left, more than its longest block takes: nothing is written past the end. From 6 MiB on, every
	 * thread that has made a block is told to leave at once; one that finds less than 1 MiB leaves without a block. Then all is cleared. */
	u.code_cache_low_bytes = 6 << 20;
	/* Generated code uses guest addresses directly. An access that faults, or has bits above 47 set (tags), goes to the
	 * callbacks above, which decide. No retranslation from inside a signal handler. */
	u.fastmem_pointer = 0;
	u.fastmem_address_space_bits = 47;
	u.silently_mirror_fastmem = false;
	u.recompile_on_fastmem_failure = false;
	u.fastmem_exclusive_access = true;
	u.recompile_on_exclusive_fastmem_failure = false;
#ifdef A64_PAGES
	if (cfg->pages) {	/* the same way through the engine, with a lookup in place of the address itself */
		u.fastmem_table = true;
		u.fastmem_pointer = reinterpret_cast<uintptr_t>(a64_pages_root(cfg->pages));
		u.detect_misaligned_access_via_page_table = 16 | 32 | 64 | 128;
		u.only_detect_misalignment_via_page_table_on_page_boundary = true;
	}
#endif
	/* Each thread keeps its own reservation (address and value); the store is a compare-and-swap of the value that was
	 * loaded. The engine's global monitor would take one lock for the whole process and scan every thread's slot. A store
	 * of the same value in between is not noticed, as in QEMU's user mode.
	 * Without this setting the engine's lock needs a fork repair. */
	u.unsafe_optimizations = true;
	u.optimizations = Dynarmic::all_safe_optimizations | Dynarmic::OptimizationFlag::Unsafe_IgnoreGlobalMonitor;
	if (cfg->code_at)
		A::Jit::SetCodeRegion(cfg->code_at, cfg->code_size);
	if (cfg->saved_space && !cfg->code_at)
		A::Jit::ReserveForSaved(cfg->saved_space);
	errno = 0;
	try {
		g_shared = A::Jit::MakeSharedCode(u);
	} catch (const std::exception &e) {	/* mmap or mprotect said no */
		if (strstr(e.what(), "can't protect"))
			a64_refused = "mprotect";
		return errno ? errno : ENOMEM;
	}
	a64_invalidate(0, 0);	/* makes its Jit now, so that no thread is doing it while another one forks */
	return 0;
}

a64_cpu *a64_cpu_new(void)
{
	auto *c = new a64_cpu;
	{
		std::lock_guard<std::mutex> l(g_slots_mu);
		while (c->slot < kMaxCpus && g_slots[c->slot])
			c->slot++;
		if (c->slot == kMaxCpus) {
			delete c;
			return nullptr;
		}
		g_slots[c->slot] = true;
	}
	A::UserConfig u = g_uc;
	u.processor_id = c->slot;
	u.tpidrro_el0 = &c->tpidrro;
	u.tpidr_el0 = &c->tpidr;
	c->jit = std::make_unique<A::Jit>(u, g_shared);
	std::lock_guard<std::mutex> l(g_slots_mu);
	g_cpus[c->slot] = c;
	return c;
}

void a64_cpu_free(a64_cpu *c)
{
	std::unique_lock<std::mutex> l(g_slots_mu);
	for (auto &w : g_leaving)	/* it is outside */
		std::erase_if(w.who, [&](const auto &x) { return x.first == c; });
	const u64 left = all_left();
	g_cpus[c->slot] = nullptr;
	c->jit.reset();
	g_slots[c->slot] = false;
	if (t_cpu == c)
		t_cpu = nullptr;
	delete c;
	l.unlock();
	free_left(left);
}

void a64_run(a64_cpu *c, a64_event *ev)
{
	t_cpu = c;
	c->ev = a64_event{};
	c->ev_has_pc = false;
	for (;;) {
		go_in(c);
#ifdef A64_PAGES
		if (g_conf.pages)
			c->jit->ForgetPages();
#endif
		HaltReason hr = c->jit->Run();
		const bool event = c->ev.why != A64_NONE;
		if (event && c->ev_has_pc)
			c->jit->SetPC(c->ev_pc);
		come_out(c);
		if (event)
			break;
		if (Dynarmic::Has(hr, kKick)) {
			c->ev.why = A64_KICK;
			break;
		}
	}
	*ev = c->ev;
}

void a64_get_regs(a64_cpu *c, a64_regs *r)
{
	auto s = c->jit->GetStatePointers();
	memcpy(r->x, s.reg, sizeof r->x);
	r->sp = *s.sp;
	r->pc = *s.pc;
	r->nzcv = (c->jit->GetPstate() & 0xf0000000) | c->pst;
	r->fpcr = c->jit->GetFpcr();
	r->fpsr = c->jit->GetFpsr();
	r->pad = 0;
	memcpy(r->v, s.vec, sizeof r->v);
}

void a64_set_regs(a64_cpu *c, const a64_regs *r)
{
	auto s = c->jit->GetStatePointers();
	memcpy(s.reg, r->x, sizeof r->x);
	*s.sp = r->sp;
	*s.pc = r->pc;
	c->jit->SetPstate(r->nzcv & 0xf0000000);
	c->pst = r->nzcv & (kDIT | kSSBS);
	c->jit->SetFpcr(r->fpcr);
	c->jit->SetFpsr(r->fpsr);
	memcpy(s.vec, r->v, sizeof r->v);
}

uint64_t *a64_x(a64_cpu *c) { return c->jit->GetStatePointers().reg; }
uint64_t *a64_pc(a64_cpu *c) { return c->jit->GetStatePointers().pc; }

void a64_set_carry(a64_cpu *c, bool carry)
{
	u32 p = c->jit->GetPstate() & 0xf0000000;
	c->jit->SetPstate(carry ? p | 0x20000000 : p & ~0x20000000u);
}

void a64_set_tpidrro(a64_cpu *c, uint64_t v) { c->tpidrro = v; }
uint64_t *a64_tpidr(a64_cpu *c) { return &c->tpidr; }
void a64_clear_exclusive(a64_cpu *c) { c->jit->ClearExclusiveState(); }
void a64_kick(a64_cpu *c) { c->jit->HaltExecution(kKick); }

/* Saved units were taken away: their links can not be undone, so a thread inside may go round in them. It is told to come out; it goes in again at
 * once, and nothing leads there any more. Nobody waits for it: until its next test it runs the old code, as a processor does that has not
 * seen the change yet. The engine's lock is released. A thread that goes in after this one looked finds the unit gone. */
static void leave_dropped()
{
	if (!A::Jit::SavedDropped(*g_shared))
		return;
	std::lock_guard<std::mutex> s(g_slots_mu);
	for (a64_cpu *c : g_cpus)
		if (c && c->inside)
			c->jit->HaltExecution(kOut);
}

/* InvalidateCacheRange only needs the shared code; a Jit that never runs stands for "nobody in particular". */
void a64_invalidate(uint64_t addr, size_t len)
{
	static A::Jit *any = new A::Jit([] {
		static u64 zero;
		A::UserConfig u = g_uc;
		u.processor_id = kMaxCpus - 1;
		u.tpidrro_el0 = &zero;
		u.tpidr_el0 = &zero;
		std::lock_guard<std::mutex> l(g_slots_mu);
		g_slots[kMaxCpus - 1] = true;
		return u;
	}(), g_shared);
	if (len) {
		any->InvalidateCacheRange(addr, len);
		leave_dropped();
	}
}

void a64_get_stats(a64_stats *s)
{
	auto t = A::Jit::GetSharedStats(*g_shared);
	*s = a64_stats{t.blocks, t.guest_instructions, t.code_bytes, t.translate_ns, g_cleared, t.largest_block};
}

void a64_count_parts(a64_part *p, size_t n)
{
	struct Args { a64_part *p; size_t n; std::vector<std::unordered_set<u64>> pages; } args{p, n, std::vector<std::unordered_set<u64>>(n)};
	A::Jit::EachBlock(*g_shared, [](void *v, const A::Jit::BlockRecord &b) {
		auto &a = *static_cast<Args *>(v);
		for (size_t i = 0; i < a.n; i++) {
			a64_part &q = a.p[i];
			if (b.pc < q.lo || b.pc >= q.hi)
				continue;
			q.blocks++;
			q.insns += b.instructions;
			q.bytes += b.bytes;
			q.ns += b.ns;
			q.host += b.host_call;
			q.cross += b.instructions && (b.pc ^ (b.pc + b.instructions * 4ull - 1)) >> 14;
			q.links_in += b.links_in;
			q.links_out += b.links_out;
			if (a.pages[i].insert(b.pc >> 14).second)
				q.pages++;
			return;
		}
	}, &args);
}

/* ---- saved translations ---- */

#ifdef __APPLE__
extern "C" const struct mach_header_64 _mh_execute_header;
#else
extern "C" const char __ehdr_start[];
#endif

/* Our own image, for the functions that translated code calls. Its data is not part of it: nothing there is called. end: with the data. */
static std::pair<u64, u64> own(u64 *end = nullptr)
{
#ifdef __APPLE__
	const auto *h = &_mh_execute_header;
	const char *p = reinterpret_cast<const char *>(h + 1);
	u64 size = 0, last = 0, base = 0;
	for (u32 i = 0; i < h->ncmds; i++, p += reinterpret_cast<const load_command *>(p)->cmdsize) {
		const auto *s = reinterpret_cast<const segment_command_64 *>(p);
		if (s->cmd == LC_SEGMENT_64 && !strcmp(s->segname, "__TEXT"))
			base = s->vmaddr, size = s->vmsize;
		if (s->cmd == LC_SEGMENT_64)
			last = std::max<u64>(last, s->vmaddr + s->vmsize);
	}
	if (end)
		*end = reinterpret_cast<u64>(h) + last - base;
	return {reinterpret_cast<u64>(h), reinterpret_cast<u64>(h) + size};
#else
	extern const char etext[], _end[];
	if (end)
		*end = reinterpret_cast<u64>(_end);
	return {reinterpret_cast<u64>(__ehdr_start), reinterpret_cast<u64>(etext)};
#endif
}

void a64_hash(const void *p, size_t n, uint8_t hash[32])
{
	const auto h = Dynarmic::Backend::X64::Saved::Hash(p, n);
	memcpy(hash, h.data(), 32);
}

/* The rest of the configuration is the same for one build. */
void a64_translate(a64_cpu *c, uint64_t pc) { c->jit->Pretranslate(pc); }

void a64_saved_config_for(bool pac_off, uint32_t hz, uint8_t hash[32])
{
	const u64 v[] = {Dynarmic::Backend::X64::Saved::kVersion, A::Jit::HostFeatures(), pac_off, hz};
	a64_hash(v, sizeof v, hash);
}

void a64_saved_config(uint8_t hash[32])
{
	const u64 v[] = {Dynarmic::Backend::X64::Saved::kVersion, A::Jit::HostFeatures(), g_uc.ptrauth_address_keys_disabled, g_uc.cntfrq_el0};
	a64_hash(v, sizeof v, hash);
}

static bool copy(void *to, u64 from, size_t n) { return a64_copy_in(to, from, n); }

const char *a64_saved_attach(const a64_saved_image *im, const void *file, size_t size, void (*done)(const uint8_t *, size_t), const a64_saved_map *map)
{
	A::AttachRequest r{};
	r.base = im->base, r.lo = im->lo, r.hi = im->hi;
	std::tie(r.program_lo, r.program_hi) = own();
	memcpy(r.key, im->key, sizeof r.key);
	r.file = static_cast<const u8 *>(file);
	r.size = size;
	r.page_ok = g_conf.page_ok;
	r.sum_known = g_conf.sum_known;
	r.sum_keep = g_conf.sum_keep;
	r.copy = copy;
	r.done = done;
	if (map)
		r.map = map->map, r.map_arg = map->arg, r.unmap = map->unmap, r.fine = map->fine;
	return A::Jit::AttachSaved(*g_shared, r);
}

void a64_saved_keep(const a64_saved_image *im) { A::Jit::KeepIn(*g_shared, im->lo, im->hi); }
void a64_saved_detach(uint64_t lo, uint64_t hi)
{
	const u64 closes = A::Jit::DetachSaved(*g_shared, lo, hi);
	leave_dropped();
	if (closes)
		let_leave(closes);
}
void a64_saved_space(uint64_t *at, size_t *len)
{
	const auto [from, size] = A::Jit::SavedStretch(*g_shared);
	*at = from;
	*len = size;
}

static uint8_t *make(const a64_saved_image *im, const a64_saved_file *old, size_t n, uint64_t least, bool join, bool must, size_t *size, a64_saved_made *made)
{
	A::SaveRequest r{};
	A::SaveCounts c;
	r.base = im->base;
	r.lo = im->lo, r.hi = im->hi;
	r.image_lo = im->all_lo, r.image_hi = im->all_hi;
	std::tie(r.program_lo, r.program_hi) = own(&r.program_end);
	r.page_ok = [](void *, u64 page) { return g_conf.page_ok(page); };
	r.read = [](void *, u64 a, void *to, size_t n) { return g_conf.read_code ? g_conf.read_code(a, to, n) : a64_copy_in(to, a, n); };
	memcpy(r.key, im->key, sizeof r.key);
	std::vector<std::pair<const u8 *, size_t>> files;
	for (size_t i = 0; i < n; i++)
		files.emplace_back(static_cast<const u8 *>(old[i].at), old[i].size);
	r.copy = copy;
	r.old = files.data();
	r.n_old = n;
	r.least = least;
	r.join = join;
	r.must = must;
	const auto [file, bytes] = A::Jit::Save(*g_shared, r, c);
	static const char *const why[] = {"gone", "mode", "page", "crosses a page", "address read", "not decoded", "jump", "memory", "number", "object", "function", "fault", "link without a test"};
	static_assert(sizeof why / sizeof *why == A::SaveCounts::kWhy);
	*made = a64_saved_made{c.blocks, 0, c.units, c.too_large, c.damaged, ""};
	std::string text;
	for (size_t i = 0; i < A::SaveCounts::kWhy; i++)
		if (const u64 n = c.left_out[i]) {
			made->kept_out += n;
			text += (text.empty() ? "" : ", ") + std::string(why[i]) + " " + std::to_string(n);
		}
	snprintf(made->why, sizeof made->why, "%s", text.c_str());
	*size = bytes;
	return file;
}

uint8_t *a64_saved_make(const a64_saved_image *im, const a64_saved_file *old, size_t n, uint64_t least, size_t *size, a64_saved_made *made)
{
	return make(im, old, n, least, false, false, size, made);
}

uint8_t *a64_saved_join(const a64_saved_image *im, const a64_saved_file *old, size_t n, bool must, size_t *size, a64_saved_made *made)
{
	return make(im, old, n, 0, true, must, size, made);
}

bool a64_saved_here(uint64_t lo, uint64_t hi, struct a64_saved_list *l)
{
	std::vector<A::NewBlock> v;
	std::vector<u64> bad;
	*l = {};
	if (!A::Jit::TranslatedHere(*g_shared, lo, hi, v, bad))
		return false;
	l->block = static_cast<a64_saved_new *>(malloc(v.size() * sizeof *l->block + 1));
	l->damaged = static_cast<uint64_t *>(malloc(bad.size() * 8 + 1));
	for (; l->block && l->n < v.size(); l->n++)
		l->block[l->n] = {v[l->n].pc, v[l->n].bytes};
	for (; l->damaged && l->n_damaged < bad.size(); l->n_damaged++)
		l->damaged[l->n_damaged] = bad[l->n_damaged];
	return true;
}

const char *a64_saved_check(const void *file, size_t size, const uint8_t key[32])
{
	return Dynarmic::Backend::X64::Saved::CheckFile(static_cast<const u8 *>(file), size, key);
}

bool a64_saved_figures(a64_saved_use *u)
{
	A::SavedUse s{};
	if (!A::Jit::GetSavedUse(*g_shared, s))
		return false;
	*u = a64_saved_use{s.units, s.blocks, s.bytes, s.dropped, s.ns, s.no_page, s.other_page, s.bad, s.no_room, s.hashed, s.known, s.freed, s.waiting, s.waiting_bytes, s.again,
		s.close.n, s.close.ns, s.close.most, s.give_back.n, s.give_back.ns, s.give_back.most, s.links,
		s.open.n, s.open.ns, s.open.most, s.open.over, s.load.most, s.load.over, s.close.over, s.give_back.over, s.asked, s.give_own.most, s.give_own.over, {s.part[0], s.part[1], s.part[2], s.part[3]}, s.own, s.faults};
	return true;
}

bool a64_code_at(uint64_t host, uint64_t *pc)
{
	auto b = t_cpu->jit->GuestBlockAtHostAddress(host);
	*pc = b.value_or(0);
	return b.has_value();
}

void a64_fork_before(void)
{
#if defined(A64_PAGES) && !defined(A64_PAGES_SAME)
	if (g_conf.pages)
		a64_pages_change(g_conf.pages);	/* no page is half moved in the child, and no copy of another thread holds the lock there */
#endif
	g_clear_mu.lock();		/* not while another thread clears */
	g_slots_mu.lock();
	A::Jit::LockShared(*g_shared);
}

void a64_fork_after(bool child)
{
	if (child) {
		A::Jit::ResetSharedLockInChild(*g_shared);
		new (&g_slots_mu) std::mutex;	/* locked by a thread of the parent */
		new (&g_clear_mu) std::mutex;
		for (a64_cpu *&c : g_cpus)	/* the other threads are not here */
			if (c && c != t_cpu)
				c = nullptr;
		g_leaving.clear();
		free_left(~u64{0});	/* also a file whose closer had not made its note yet */
	} else {
		A::Jit::UnlockShared(*g_shared);
		g_slots_mu.unlock();
		g_clear_mu.unlock();
	}
#if defined(A64_PAGES) && !defined(A64_PAGES_SAME)
	if (g_conf.pages)
		(child ? a64_pages_forked : a64_pages_changed)(g_conf.pages);
#endif
}

bool a64_host_fault(int sig, int code, uint64_t addr, void *uc)
{
#ifdef __APPLE__
	auto &rip = static_cast<ucontext_t *>(uc)->uc_mcontext->__ss.__rip;
#else
	auto &rip = static_cast<ucontext_t *>(uc)->uc_mcontext.gregs[REG_RIP];
#endif
	char *at = reinterpret_cast<char *>(rip);
	if (at >= a64g_begin && at < a64g_end)
		rip = reinterpret_cast<u64>(a64g_fail);
	else if (at >= a64g_begin16 && at < a64g_end16)
		rip = reinterpret_cast<u64>(a64g_fail16);
	else
		return false;
	t_sig = sig;
	t_code = code;
	t_addr = addr;
	return true;
}

/* While one of the three functions below uses the table, no page is moved or taken away. */
struct Copy {
#if defined(A64_PAGES) && !defined(A64_PAGES_SAME)
	Copy() { if (g_conf.pages) a64_pages_use(g_conf.pages); }
	~Copy() { if (g_conf.pages) a64_pages_used(g_conf.pages); }
#else
	Copy() {}
#endif
};

bool a64_copy_in(void *to, uint64_t a, size_t n)
{
	const Copy c;
	char *p = static_cast<char *>(to);
	if (!data_address(a) || (a + n) >> 47)
		return false;
	for (; n >= 8; n -= 8, a += 8, p += 8)
		if (guest<a64g_ld8>(a, 8, false, p))
			return false;
	for (; n; n--, a++, p++)
		if (guest<a64g_ld1>(a, 1, false, p))
			return false;
	return true;
}

void a64_refused_event(struct a64_event *ev, uint64_t a, bool write)
{
	const bool tried = data_address(a);
	*ev = a64_event{A64_FAULT, write, a, tried ? t_sig : 0, tried ? t_code : 0};
}

int a64_cas4(uint64_t a, uint32_t expected, uint32_t desired)
{
	const Copy c;
	return data_address(a) && !(a & 3) ? guest<a64g_cas4>(a, 4, true, &expected, &desired) : 1;
}

bool a64_copy_out(uint64_t a, const void *from, size_t n)
{
	const Copy c;
	const char *p = static_cast<const char *>(from);
	if (!data_address(a) || (a + n) >> 47)
		return false;
	for (; n >= 8; n -= 8, a += 8, p += 8)
		if (guest<a64g_st8>(a, 8, true, p))
			return false;
	for (; n; n--, a++, p++)
		if (guest<a64g_st1>(a, 1, true, p))
			return false;
	return true;
}
