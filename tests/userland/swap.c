/*
 * xnu-um tests/userland: swap. Writes more memory than the guest has, so that the compressor's segments go to swap files,
 * and compares every page when it comes back. Runs as /sbin/launchd of a root made by build.sh that also has the folder
 * /System/Volumes/VM; tools/ci/kernel/boots.sh OUT swap does all that.
 *
 *   write    all pages, ascending
 *   compare  all pages, ascending
 *   rewrite  every second page with new contents: segments on disk get holes, and pages are read before they are written
 *   compare  all pages, descending
 *
 * Seven of eight pages are pseudo-random and do not compress; they are kept as they are, so SWAP_MARK, which starts each of
 * them, can be looked for in the swap files: encrypted files do not have it. Every eighth page compresses.
 * Prints "xnu-um-swap: DONE pass=P fail=F wrong=W swapouts=O swapins=I", then turns the machine off.
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#include "lib/sys.h"

#define PAGE 4096ul
#define WORDS (PAGE / 8)
#define SWAP_MARK "xnu-um-swap-mark"    /* 16 bytes; boots.sh looks for it */

static int g_pass, g_fail;
static u64 g_wrong;
static u64 g_pages;                     /* half as many again as the guest has */

static void check(int ok, const char *what)
{
	um_printf("xnu-um-swap: [%s] %s\n", ok ? "PASS" : "FAIL", what);
	if (ok) g_pass++; else g_fail++;
}

/* HOST_VM_INFO64, revision 1 (osfmk/mach/vm_statistics.h struct vm_statistics64), by host_statistics64 (mach_host.defs,
   msgh_id 219). data[] starts at byte 40 of the reply, so its u64 members are aligned. */
struct stat_req { struct mach_msg_header h; u8 ndr[8]; s32 flavor; u32 count; };
struct stat_rep {
	struct mach_msg_header h; u8 ndr[8]; s32 ret; u32 count;
	u32 free, active, inactive, wired;
	u64 zero_fill, reactivations, pageins, pageouts, faults, cow_faults, lookups, hits, purges;
	u32 purgeable, speculative;
	u64 decompressions, compressions, swapins, swapouts;
	u32 compressor_pages, throttled, external, internal;
	u64 uncompressed_in_compressor;
	u8 trailer[128];
};
#define STAT_COUNT 38
_Static_assert(__builtin_offsetof(struct stat_rep, free) == 40 &&
    __builtin_offsetof(struct stat_rep, trailer) == 40 + STAT_COUNT * 4, "host_statistics64 reply");

static union { struct stat_req q; struct stat_rep r; } g_st;
static mach_port_t g_host, g_reply;

static int vm_stat(const char *when)
{
	static const u8 ndr[8] = { 0, 0, 0, 0, 1, 0, 0, 0 };
	memset(&g_st, 0, sizeof(g_st));
	g_st.q.h.bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, MACH_MSG_TYPE_MAKE_SEND_ONCE);
	g_st.q.h.size = sizeof(g_st.q);
	g_st.q.h.remote_port = g_host;
	g_st.q.h.local_port = g_reply;
	g_st.q.h.id = 219;
	memcpy(g_st.q.ndr, ndr, 8);
	g_st.q.flavor = 4;
	g_st.q.count = STAT_COUNT;
	kern_return_t kr = um_mach_msg_trap(&g_st, MACH_SEND_MSG | MACH_RCV_MSG, sizeof(g_st.q), sizeof(g_st), g_reply, 0, 0);
	if (kr || g_st.r.h.id != 319 || g_st.r.ret || g_st.r.count != STAT_COUNT) {
		um_printf("xnu-um-swap: host_statistics64: msg %x, id %d, ret %d, count %u\n", kr, g_st.r.h.id, g_st.r.ret, g_st.r.count);
		return 0;
	}
	struct { u64 total, avail, used; u32 pagesize; s32 encrypted; } sw = { 0, 0, 0, 0, 0 };
	s32 mib[2] = { 2, 5 };          /* CTL_VM, VM_SWAPUSAGE */
	size_t n = sizeof(sw);
	long e = sys6(SYS_sysctl, mib, 2, &sw, &n, 0, 0);
	um_printf("xnu-um-swap: %s: compressed=%lu decompressed=%lu swapouts=%lu swapins=%lu; pages free=%u active=%u inactive=%u wired=%u throttled=%u compressor=%u; swap files %lu MiB, used %lu MiB, encrypted %d%s\n",
	    when, g_st.r.compressions, g_st.r.decompressions, g_st.r.swapouts, g_st.r.swapins, g_st.r.free, g_st.r.active,
	    g_st.r.inactive, g_st.r.wired, g_st.r.throttled, g_st.r.compressor_pages,
	    sw.total >> 20, sw.used >> 20, sw.encrypted, e ? " (vm.swapusage failed)" : "");
	return 1;
}

static u64 mix(u64 x)                   /* splitmix64 */
{
	x += 0x9e3779b97f4a7c15ul;
	x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ul;
	x = (x ^ (x >> 27)) * 0x94d049bb133111ebul;
	return x ^ (x >> 31);
}

/* word I of page N in its ROUND */
static inline u64 word(u64 n, u64 round, u64 i, const u64 mark[2])
{
	if (n % 8 == 7) return i % 16 ? n : mix(n << 20 ^ round << 16 ^ i);
	return i < 2 ? mark[i] : mix(n << 20 ^ round << 16 ^ i);
}

static u64 g_mark[2];
static void fill(volatile u64 *p, u64 n, u64 round)
{
	for (u64 i = 0; i < WORDS; i++) p[i] = word(n, round, i, g_mark);
}

static void compare(volatile u64 *p, u64 n, u64 round)
{
	u64 bad = 0, at = 0, got = 0;
	for (u64 i = 0; i < WORDS; i++) {
		u64 v = p[i];
		if (v != word(n, round, i, g_mark) && !bad++) { at = i; got = v; }
	}
	if (bad && g_wrong++ < 16)
		um_printf("xnu-um-swap: WRONG page %lu: %lu words, the first at byte %lu: %lx instead of %lx\n", n, bad, at * 8, got,
		    word(n, round, at, g_mark));
}

static void progress(const char *what, u64 done)
{
	if (done % (g_pages / 12) == 0) um_printf("xnu-um-swap: %s %lu MiB\n", what, done * PAGE >> 20);
}

static void ports(void)
{
	g_host = (mach_port_t)um_mach_trap(MACH_host_self_trap, 0, 0, 0, 0, 0);
	g_reply = (mach_port_t)um_mach_trap(MACH_reply_port, 0, 0, 0, 0, 0);
}

static void test(void)
{
	ports();
	int stats = vm_stat("start");
	check(stats, "the kernel tells its counters");
	u64 mem = 0;
	size_t len = sizeof(mem);
	s32 mib[2] = { 6, 24 };         /* CTL_HW, HW_MEMSIZE */
	sys6(SYS_sysctl, mib, 2, &mem, &len, 0, 0);
	g_pages = mem / PAGE * 3 / 2 / 24 * 24;
	um_printf("xnu-um-swap: memory %lu MiB, test %lu MiB\n", mem >> 20, g_pages * PAGE >> 20);
	if (!g_pages) { check(0, "hw.memsize"); return; }
	u64 *m = um_mmap(0, g_pages * PAGE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
	check(m != MAP_FAILED, "mmap");
	if (!stats || m == MAP_FAILED) return;
	/* on macOS XNU writes nothing to swap until launchd turns it on (compressor_store_stop_compaction) */
	check(um_mach_trap(MACH_macx_triggers, 0, 0, 0x20 /* SWAP_COMPACT_ENABLE */, 0, 0) == 0, "swap turned on");

	/* a process of its own tells the counters, also when this one waits for memory */
	if (um_fork() == 0) for (ports();; um_sleep_ms(5000)) vm_stat("meanwhile");
	/* XNU makes no swap file in its first 15 s (vm_swapfile_creation_delay_ns); memory must not be full before that */
	um_sleep_ms(20000);
	for (u64 n = 0; n < g_pages; n++) { fill(m + n * WORDS, n, 1); progress("written", n + 1); }
	vm_stat("after write");
	u64 out1 = g_st.r.swapouts;
	for (u64 n = 0; n < g_pages; n++) { compare(m + n * WORDS, n, 1); progress("compared", n + 1); }
	vm_stat("after compare");
	check(g_wrong == 0, "every page came back as written");
	u64 wrong1 = g_wrong, in1 = g_st.r.swapins;
	for (u64 n = 1; n < g_pages; n += 2) { fill(m + n * WORDS, n, 2); progress("rewritten up to", n + 1); }
	vm_stat("after rewrite");
	for (u64 n = g_pages; n-- > 0;) { compare(m + n * WORDS, n, 1 + n % 2); progress("compared down to", n); }
	vm_stat("after second compare");
	check(g_wrong == wrong1, "every page came back after every second one was written again");
	check(out1 > 0 && in1 > 0, "pages were swapped out and in before the first comparison ended");
	check(g_st.r.swapouts > out1 && g_st.r.swapins > in1, "and again afterwards");
}

int um_main(int argc, char **argv, char **envp)
{
	(void)argc; (void)argv; (void)envp;
	long fd = sys3(SYS_open, "/dev/console", O_RDWR | O_NOCTTY, 0);
	if (fd >= 0) {
		sys2(SYS_dup2, fd, 1);
		um_out_fd = 1;
	}
	memcpy(g_mark, SWAP_MARK, 16);
	test();
	um_printf("xnu-um-swap: DONE pass=%d fail=%d wrong=%lu swapouts=%lu swapins=%lu\n", g_pass, g_fail, g_wrong,
	    g_st.r.swapouts, g_st.r.swapins);
	sys2(SYS_reboot, RB_HALT, 0);
	return 1;
}
