/* Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * What an arm64 program is told about the machine: the two commpages and the sysctl answers that differ from the host's.
 * Offsets and bits: osfmk/arm/cpu_capabilities.h. Only features the engine carries out are reported. */
#include "run.h"

#include <string.h>

#define CP 0xFFFFFC000ull
#define CP_RO 0xFFFFF4000ull
#define REGION 0x180000000ull		/* where arm64 programs expect the shared cache */
#define FAMILY 0x1b588bb3u		/* Apple M1 */

enum { SHA3 = 0, FCMA = 1, FLAGM = 8, FLAGM2, DOT, RDM, SB = 13, FRINTTS, RCPC = 16, RCPC2, JSCVT, PAUTH, DPB, LSE2 = 22, CSV2, CSV3, DIT };
#define H(b) (1ull << (32 + (b)))

struct host_facts g_facts;

/* Keep the shared cache's place and the commpages free of anything of ours. Before the engine takes memory. */
void arm_setup(void)
{
	int e = g_started ? 0 : host_claim(REGION, region_size());	/* exec keeps all three places free itself */
	if (e)
		quit("the shared cache's addresses from %#llx are in use (error %d)", REGION, e);
	uint64_t at[2] = { CP, CP_RO };
	for (int i = 0; i < 2; i++) {
		e = g_started ? 0 : host_claim(at[i], GPAGE);
		if (!e)
			e = host_mmap(&at[i], GPAGE, 3, G_MAP_PRIVATE | G_MAP_ANON | G_MAP_FIXED, -1, 0);
		if (e)
			quit("no commpage at %#llx (error %d)", (unsigned long long)at[i], e);
	}
	host_facts(&g_facts);
	const struct host_facts f = g_facts;
	uint8_t *p = (uint8_t *)CP, *ro = (uint8_t *)CP_RO, n = f.ncpu > 255 ? 255 : (uint8_t)f.ncpu;
	/* FP16, 128-byte lines, thread register, AdvSIMD (2), VFP, FMA, FHM, AES/SHA, LSE, CRC32, SHA512 */
	uint64_t cap = 0x8 | 0x40 | 0x80 | 0x100 | 0x200 | 0x400 | 0x2000 | 0x4000 | (n == 1 ? 0x8000 : 0) | (uint64_t)n << 16 | 0x01000000 | 0x02000000
		| 0x04000000 | 0x80000000u | H(SHA3) | H(FCMA) | H(FLAGM) | H(FLAGM2) | H(DOT) | H(RDM) | H(SB) | H(FRINTTS) | H(RCPC) | H(RCPC2)
		| H(JSCVT) | H(PAUTH) | H(DPB);
	uint32_t low = (uint32_t)cap, family = FAMILY;
	uint16_t version = 3, line = 128;
	memcpy(p, "commpage 64-bit", 16);
	memcpy(p + 0x10, &cap, 8);
	memcpy(p + 0x1e, &version, 2);
	memcpy(p + 0x20, &low, 4);
	p[0x24] = p[0x25] = p[0x37] = ro[0x24] = ro[0x25] = ro[0x37] = 14;
	memcpy(p + 0x26, &line, 2);
	p[0x2f] = 1;
	p[0x34] = p[0x35] = p[0x36] = n;
	memcpy(p + 0x38, &f.memsize, 8);
	memcpy(p + 0x80, &family, 4);
	p[0x90] = 1;			/* mach_absolute_time reads CNTVCT_EL0, offset 0 */
	memcpy(p + 0x98, &f.cont_base, 8);
	memcpy(p + 0xa0, &f.boot_usec, 8);
	/* Left at 0, "not there": approximate time, time of day (both have a call behind them), the TPRO register (0x10c). */
	for (int i = 0; i < 2; i++)
		host_protect(at[i], GPAGE, 1);
}

/* The arm64 kernel has a page of code beside the commpage, at the address in the start string "pfz=" (osfmk/arm/commpage/commpage_asm.s). libsystem_platform
 * and libsystem_kernel call three functions there: put into and take from a queue, and set the upper bits of TPIDR_EL0. Here nothing lies there that can
 * run: ARM_PFZ is inside the second commpage, which is only readable, so a call ends as "no code at pc", and this does the work and goes back to x30.
 * The queue: first element, last element, 32-bit lock; the same lock as in the kernel's page. Signals wait until this is done, but not for the lock:
 * while another thread holds it, this returns now and then with pc unchanged, the caller looks for signals, and the call starts again.
 * An address that can not be used is the program's own fault there (*ev) with pc at the function's start. So that a handler can repair the page and go back,
 * nothing of the queue has changed then and the lock is free: both ends are written once with their own value before anything else.
 * Known differences: a program that leaves such a fault by longjmp finds the lock free here and held on a real machine; a thread that the program suspends
 * just here keeps the lock until it is resumed, while the kernel lets it finish first.
 * false = go on with *ev: a fault, or not one of the three addresses. */
bool arm_pfz(struct a64_cpu *cpu, struct a64_event *ev)
{
	uint64_t *x = a64_x(cpu), at = 0, last, first, next, zero = 0;
	const uint64_t what = ev->addr - ARM_PFZ, q = x[0], elem = x[1], link = what ? x[1] : x[2];
	bool write = true, held = false;
	int r, n = 0;
#define RD(a, v) (write = false, a64_copy_in((v), at = (a), 8))
#define WR(a, v) (write = true, a64_copy_out(at = (a), (v), 8))
	if (what == 8) {
		uint64_t *t = a64_tpidr(cpu);
		*t = (*t & 0xfff) | (q & ~0xfffull);
	} else if (what == 0 || what == 4) {
		if (!what && !WR(elem + link, &zero))
			goto fault;
		at = q + 16;
		while ((r = a64_cas4(at, 0, 1)) == 2)
			if (++n > 1000)		/* usually held for a few instructions only */
				return true;
			else
				__builtin_ia32_pause();
		if (r)
			goto fault;
		held = true;
		if (!what) {
			if (!RD(q + 8, &last) || !WR(q + 8, &last) || !WR(last ? last + link : q, &elem) || !WR(q + 8, &elem))
				goto fault;
		} else {
			if (!RD(q, &first) || !WR(q, &first))
				goto fault;
			if (first && (!RD(first + link, &next) || !WR(first + link, &zero) || (!next && !WR(q + 8, &zero)) || !WR(q, &next)))
				goto fault;
			x[0] = first;
		}
		a64_cas4(q + 16, 1, 0);
	} else {
		return false;
	}
#undef RD
#undef WR
	*a64_pc(cpu) = x[30];
	return true;
fault:
	a64_refused_event(ev, at, write);
	if (held)
		a64_cas4(q + 16, 1, 0);
	return false;
}

static const struct { const char *name; int mib1, width; uint64_t v; const char *s; } g_ctl[] = {
	{ "hw.machine", 1, 0, 0, "arm64" },
	{ "hw.pagesize", 7, 8, 0x4000, 0 },
	{ "hw.pagesize32", -1, 8, 0x4000, 0 },
	{ "hw.cputype", -1, 4, 0x0100000c, 0 },
	{ "hw.cpusubtype", -1, 4, 2, 0 },
	{ "hw.cpufamily", -1, 4, FAMILY, 0 },
	{ "hw.cpusubfamily", -1, 4, 2, 0 },
	{ "hw.cachelinesize", 16, 8, 128, 0 },
	{ "hw.optional.arm64", -1, 4, 1, 0 },
	{ "hw.optional.floatingpoint", -1, 4, 1, 0 },
	{ "hw.optional.neon", -1, 4, 1, 0 },
	{ "hw.optional.AdvSIMD", -1, 4, 1, 0 },
	{ "hw.optional.arm.AdvSIMD", -1, 4, 1, 0 },
	{ "hw.optional.armv8_crc32", -1, 4, 1, 0 },
};
static const char g_feat[] = " CRC32 FlagM FlagM2 FHM DotProd SHA3 RDM LSE SHA256 SHA512 SHA1 AES PMULL SB FRINTTS LRCPC LRCPC2 FCMA JSCVT PAuth PAuth2"
	" DPB FP16 ";

/* true = answered here, *e = error */
static bool answer(const char *name, int mib1, const uint64_t *old, bool set, int *e)
{
	uint64_t v = 0, have, n;
	const void *from = &v;
	size_t i = 0, k = sizeof g_ctl / sizeof g_ctl[0];
	if (name && !strncmp(name, "hw.optional.arm.FEAT_", 21)) {
		char w[40] = " ";
		size_t l = strlen(name + 21);
		if (l > 30)
			return false;
		memcpy(w + 1, name + 21, l);
		memcpy(w + 1 + l, " ", 2);
		v = strstr(g_feat, w) != NULL;
		n = 4;
	} else {
		while (i < k && (name ? strcmp(name, g_ctl[i].name) != 0 : g_ctl[i].mib1 != mib1))
			i++;
		if (i == k)
			return false;
		v = g_ctl[i].v;
		n = (uint64_t)g_ctl[i].width;
		if (!n) {
			from = g_ctl[i].s;
			n = strlen(g_ctl[i].s) + 1;
		}
	}
	*e = 0;
	if (set) {
		*e = G_EPERM;
		return true;
	}
	if (!old[1])
		return true;
	if (!a64_copy_in(&have, old[1], 8)) {
		*e = G_EFAULT;
		return true;
	}
	if (old[0]) {
		if (n == 8 && have == 4)
			n = 4;	/* the kernel shortens a small number for a 32-bit buffer */
		if (have < n)
			*e = G_ENOMEM;
		else if (!a64_copy_out(old[0], from, n))
			*e = G_EFAULT;
	}
	if (!*e && !a64_copy_out(old[1], &n, 8))
		*e = G_EFAULT;
	return true;
}

bool arm_sysctl(int nr, const uint64_t *a, int *e)
{
	if (nr == 274) {	/* sysctlbyname(name, length, old, &oldlen, new, newlen) */
		char name[64];
		size_t n = a[1] < sizeof name - 1 ? a[1] : 0;
		if (!n || !a64_copy_in(name, a[0], n))
			return false;
		name[n] = 0;
		return answer(name, 0, a + 2, a[4] != 0, e);
	}
	int mib[2];		/* sysctl(mib, count, old, &oldlen, new, newlen) */
	if (a[1] != 2 || !a64_copy_in(mib, a[0], sizeof mib) || mib[0] != 6 || mib[1] < 1)
		return false;
	return answer(NULL, mib[1], a + 2, a[4] != 0, e);
}
