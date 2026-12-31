/*
 * xnu-um x86_64: the kernel's virtual CPUID view (pure logic, compiled into the kernel and the
 * host unit tests).
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 *
 * osfmk/i386/cpuid.c panics on anything but GenuineIntel with a family/model in its table, reads
 * thermal/PMU/topology leaves that describe the bare-metal machine, and enables features (MCA,
 * MTRR, monitor/mwait, x2APIC, VMX) that need privileged instructions. The kernel therefore sees
 * the host's cpuid filtered through um_x86_cpuid_filter():
 *   - vendor "GenuineIntel", family 6, model 0x55 (CPUFAMILY_INTEL_SKYLAKE: Skylake-SP / Cascade
 *     Lake, the Mac Pro 2019 part) when the host has AVX-512F, else 0x9E (Coffee Lake,
 *     CPUFAMILY_INTEL_KABYLAKE);
 *   - hypervisor bit set, leaf 0x40000000 = "XnuUmVirtCPU" with the generic timing leaf 0x40000010;
 *   - features needing CPL0 or an emulated device are cleared (list in the masks below); x2APIC is
 *     set: its MSR interface is emulated by um_cpuregs.c (timer -> timer_arm, ICR -> cpu_kick);
 *   - topology: ncpus cores, one thread per core, one package (leaves 1, 4, 0xB);
 *   - XSAVE leaf 0xD is passed through unchanged except AMX components (Darwin has no AMX), so
 *     the XSAVE layout the kernel computes matches the host (coordinator decision: um threads always
 *     carry the full XSAVE state, no #UD-driven AVX-512 promotion).
 * On an AMD host leaf 4 is synthesised from 0x8000001D (same format) and leaf 2 says "use leaf 4".
 */
#ifndef _UM_CPUID_CORE_H_
#define _UM_CPUID_CORE_H_

#include <stdint.h>
#include <stdbool.h>

struct um_cpuid_cfg {
	uint32_t ncpus;          /* vCPUs */
	uint32_t cpu;            /* calling vCPU: initial APIC id */
	uint32_t tsc_khz;        /* for leaf 0x40000010 (0 = unknown) */
	uint32_t bus_khz;
	bool     host_amd;       /* host vendor is AuthenticAMD / HygonGenuine */
	bool     host_avx512f;   /* host leaf 7.0 ebx bit 16 */
	uint32_t host_max_basic; /* host leaf 0 eax */
	uint32_t host_max_ext;   /* host leaf 0x80000000 eax */
};

/* host cpuid callback: regs[0..3] = eax,ebx,ecx,edx for (leaf, subleaf) */
typedef void (*um_cpuid_host_fn)(uint32_t leaf, uint32_t subleaf, uint32_t regs[4]);

#define UM_CPUID_MAX_BASIC   0x16u
#define UM_CPUID_MAX_EXT     0x80000008u
#define UM_CPUID_HV_BASE     0x40000000u
#define UM_CPUID_HV_MAX      0x40000010u

/* leaf 1 ecx: cleared bits */
#define UM_CPUID1_ECX_CLEAR  ((1u << 2) /* DTES64 */ | (1u << 3) /* MONITOR */ | (1u << 4) /* DS-CPL */ | \
	                      (1u << 5) /* VMX */ | (1u << 6) /* SMX */ | (1u << 7) /* EST */ | (1u << 8) /* TM2 */ | \
	                      (1u << 10) /* CNXT-ID */ | (1u << 11) /* SDBG */ | (1u << 14) /* xTPR */ | \
	                      (1u << 15) /* PDCM */ | (1u << 18) /* DCA */ | \
	                      (1u << 24) /* TSC-deadline */)
#define UM_CPUID1_ECX_SET    ((1u << 31) /* hypervisor */ | (1u << 21) /* x2APIC: emulated in um_cpuregs.c */)
/* leaf 1 edx: cleared bits */
#define UM_CPUID1_EDX_CLEAR  ((1u << 7) /* MCE */ | (1u << 12) /* MTRR */ | (1u << 14) /* MCA */ | \
	                      (1u << 18) /* PSN */ | (1u << 21) /* DS */ | (1u << 22) /* ACPI */ | \
	                      (1u << 29) /* TM */ | (1u << 31) /* PBE */)
/* leaf 7.0 */
#define UM_CPUID7_EBX_CLEAR  ((1u << 2) /* SGX */ | (1u << 12) /* PQM/RDT-M */ | (1u << 14) /* MPX */ | \
	                      (1u << 15) /* PQE/RDT-A */ | (1u << 25) /* Intel PT */)
#define UM_CPUID7_ECX_CLEAR  ((1u << 3) /* PKU */ | (1u << 4) /* OSPKE */ | (1u << 5) /* WAITPKG */ | \
	                      (1u << 30) /* SGX_LC */)
#define UM_CPUID7_EDX_CLEAR  ((1u << 15) /* hybrid */ | (1u << 22) /* AMX-BF16 */ | (1u << 24) /* AMX-TILE */ | \
	                      (1u << 25) /* AMX-INT8 */)
/* leaf 0xD.0 eax: AMX XTILECFG/XTILEDATA components */
#define UM_CPUIDD_XCR0_CLEAR ((1u << 17) | (1u << 18))
/* 0x80000001 ecx: SVM */
#define UM_CPUIDX1_ECX_CLEAR (1u << 2)

static inline uint32_t
um_cpuid_log2_ceil(uint32_t n)
{
	uint32_t s = 0;
	while ((1u << s) < n) {
		s++;
	}
	return s;
}

static inline uint32_t
um_cpuid_model_eax(bool avx512)
{
	/* (ext model << 16) | (family 6 << 8) | (model << 4) | stepping */
	return avx512 ? 0x00050657u /* 06_55H stepping 7 */ : 0x000906EAu /* 06_9EH stepping A */;
}

static inline void
um_cpuid_filter(const struct um_cpuid_cfg *c, um_cpuid_host_fn host, uint32_t leaf, uint32_t subleaf,
    uint32_t r[4])
{
	uint32_t n = c->ncpus ? c->ncpus : 1;

	r[0] = r[1] = r[2] = r[3] = 0;

	if (leaf >= UM_CPUID_HV_BASE && leaf < 0x80000000u) {
		if (leaf == UM_CPUID_HV_BASE) {
			r[0] = UM_CPUID_HV_MAX;
			r[1] = 'X' | ('n' << 8) | ('u' << 16) | ((uint32_t)'U' << 24);
			r[2] = 'm' | ('V' << 8) | ('i' << 16) | ((uint32_t)'r' << 24);
			r[3] = 't' | ('C' << 8) | ('P' << 16) | ((uint32_t)'U' << 24);
		} else if (leaf == UM_CPUID_HV_MAX) {
			r[0] = c->tsc_khz;
			r[1] = c->bus_khz;
		}
		return;
	}
	if (leaf >= 0x80000000u) {
		uint32_t maxe = c->host_max_ext < UM_CPUID_MAX_EXT ? c->host_max_ext : UM_CPUID_MAX_EXT;
		if (leaf > maxe) {
			return;
		}
		host(leaf, subleaf, r);
		switch (leaf) {
		case 0x80000000u:
			r[0] = maxe;
			r[1] = r[2] = r[3] = 0;
			break;
		case 0x80000001u:
			r[2] &= ~UM_CPUIDX1_ECX_CLEAR;
			if (c->host_amd) {
				/* keep only bits Intel defines: LAHF, LZCNT, PREFETCHW / SYSCALL, NX, 1GB, RDTSCP, LM */
				r[2] &= (1u << 0) | (1u << 5) | (1u << 8);
				r[3] &= (1u << 11) | (1u << 20) | (1u << 26) | (1u << 27) | (1u << 29);
			}
			r[0] = r[1] = 0;
			break;
		case 0x80000007u:
			r[0] = r[1] = r[2] = 0;
			r[3] &= (1u << 8);  /* invariant TSC only */
			break;
		case 0x80000008u:
			r[1] = 0;
			r[2] = 0;
			break;
		default:
			break;
		}
		return;
	}

	/* basic leaves */
	uint32_t maxb = c->host_max_basic < UM_CPUID_MAX_BASIC ? c->host_max_basic : UM_CPUID_MAX_BASIC;
	if (leaf > maxb) {
		/* Intel: out-of-range basic leaf returns the highest basic leaf */
		um_cpuid_filter(c, host, maxb, subleaf, r);
		return;
	}
	switch (leaf) {
	case 0:
		r[0] = maxb;
		r[1] = 'G' | ('e' << 8) | ('n' << 16) | ((uint32_t)'u' << 24);
		r[3] = 'i' | ('n' << 8) | ('e' << 16) | ((uint32_t)'I' << 24);
		r[2] = 'n' | ('t' << 8) | ('e' << 16) | ((uint32_t)'l' << 24);
		return;
	case 1:
		host(1, 0, r);
		r[0] = um_cpuid_model_eax(c->host_avx512f);
		r[1] = (c->cpu << 24) | ((n > 255 ? 255 : n) << 16) | (r[1] & 0xff00u);
		r[2] = (r[2] & ~UM_CPUID1_ECX_CLEAR) | UM_CPUID1_ECX_SET;
		r[3] = (r[3] & ~UM_CPUID1_EDX_CLEAR) | (1u << 28) /* HTT: ebx[23:16] valid */;
		return;
	case 2:
		if (c->host_amd) {
			r[0] = 0x0000FF01u;  /* one iteration; descriptor 0xFF: "use leaf 4" */
			return;
		}
		host(2, 0, r);
		return;
	case 4:
		if (c->host_amd) {
			host(0x8000001Du, subleaf, r);
		} else {
			host(4, subleaf, r);
		}
		if ((r[0] & 0x1f) != 0) {
			uint32_t level = (r[0] >> 5) & 7;
			uint32_t sharing = level >= 3 ? n - 1 : 0;
			r[0] = (r[0] & 0x3ffu) | ((sharing & 0xfffu) << 14) | (((n - 1) & 0x3fu) << 26);
		}
		return;
	case 6:   /* thermal/power: none (no turbo/HWP/thermal MSRs) */
	case 5:   /* monitor/mwait: cleared with leaf 1 MONITOR */
	case 0xA: /* architectural PMU: none */
	case 0x14:/* Intel PT */
	case 0x12:/* SGX */
	case 0xF: case 0x10: /* RDT */
		return;
	case 7:
		host(7, subleaf, r);
		if (subleaf == 0) {
			r[1] &= ~UM_CPUID7_EBX_CLEAR;
			r[2] &= ~UM_CPUID7_ECX_CLEAR;
			r[3] &= ~UM_CPUID7_EDX_CLEAR;
		} else {
			r[0] = r[1] = r[2] = r[3] = 0;
		}
		return;
	case 0xB: {
		uint32_t shift = um_cpuid_log2_ceil(n);
		r[3] = c->cpu;
		if (subleaf == 0) {
			r[0] = 0;
			r[1] = 1;
			r[2] = (1u << 8) | 0;     /* SMT level */
		} else if (subleaf == 1) {
			r[0] = shift;
			r[1] = n;
			r[2] = (2u << 8) | 1;     /* core level */
		} else {
			r[2] = subleaf & 0xff;    /* invalid level */
		}
		return;
	}
	case 0xD:
		host(0xD, subleaf, r);
		if (subleaf == 0) {
			r[0] &= ~UM_CPUIDD_XCR0_CLEAR;
		} else if (subleaf == 17 || subleaf == 18) {
			r[0] = r[1] = r[2] = r[3] = 0;
		}
		return;
	default:
		host(leaf, subleaf, r);
		return;
	}
}

static inline void
um_cpuid_cfg_from_host(struct um_cpuid_cfg *c, um_cpuid_host_fn host)
{
	uint32_t r[4];

	host(0, 0, r);
	c->host_max_basic = r[0];
	/* "AuthenticAMD" ebx = "Auth", "HygonGenuine" ebx = "Hygo" */
	c->host_amd = (r[1] == 0x68747541u) || (r[1] == 0x6f677948u);
	c->host_avx512f = false;
	if (r[0] >= 7) {
		host(7, 0, r);
		c->host_avx512f = (r[1] >> 16) & 1;
	}
	host(0x80000000u, 0, r);
	c->host_max_ext = r[0] >= 0x80000000u ? r[0] : 0x80000000u;
}

#endif /* _UM_CPUID_CORE_H_ */
