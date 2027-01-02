/*
 * xnu-um x86_64: pure helpers for the hardware-free FPU layer (x86_64/um_fpu.c).
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 *
 * thread->machine.ifps holds an opaque copy of the user thread's FP state in the host's standard
 * (non-compacted, `xsave`) XSAVE format; the live state is in the host stub thread. These helpers
 * build the initial image, import images coming back from uthread_run without clobbering XNU's
 * software fields, sanitize images before they go to the host, choose the xstate and check the
 * host's XSAVE layout. No XNU types: host-tested by tests/test_trap_fpu.c and tests/test_fpu_state.c.
 */
#ifndef UM_X86_FPU_CORE_H
#define UM_X86_FPU_CORE_H

#include <stdint.h>

/* legacy (FXSAVE) region offsets, Intel SDM vol. 1 table 10-2 */
#define UM_FX_FCW        0u
#define UM_FX_FSW        2u
#define UM_FX_FTW        4u     /* abridged tag byte */
#define UM_FX_MXCSR      24u
#define UM_FX_MXCSR_MASK 28u
/* bytes 464..511 are "available to software": XSAVE/XRSTOR ignore them, Linux fills them with
   struct _fpx_sw_bytes on GETREGSET, XNU keeps fp_valid (496) / fp_save_layout (500) there */
#define UM_FX_SW_START   464u
#define UM_FX_SW_END     512u
#define UM_XSAVE_HDR     512u   /* xstate_bv, xcomp_bv, reserved[48] */
#define UM_XSAVE_LEGACY_AND_HDR 576u

#define UM_FPU_DEFAULT_FCW   0x037fu  /* fninit; macOS default */
#define UM_FPU_DEFAULT_MXCSR 0x1f80u  /* all exceptions masked, round to nearest */

#define UM_XCR0_X87      0x1ull
#define UM_XCR0_SSE      0x2ull
#define UM_XCR0_YMM      0x4ull
#define UM_XCR0_OPMASK   0x20ull
#define UM_XCR0_ZMM_HI256 0x40ull
#define UM_XCR0_HI16_ZMM 0x80ull
#define UM_XCR0_AVX_MASK    (UM_XCR0_X87 | UM_XCR0_SSE | UM_XCR0_YMM)
#define UM_XCR0_AVX512_MASK (UM_XCR0_AVX_MASK | UM_XCR0_OPMASK | UM_XCR0_ZMM_HI256 | UM_XCR0_HI16_ZMM)

static inline void
um_fpu_put16(uint8_t *p, uint32_t off, uint16_t v)
{
	p[off] = (uint8_t)v; p[off + 1] = (uint8_t)(v >> 8);
}

static inline void
um_fpu_put32(uint8_t *p, uint32_t off, uint32_t v)
{
	for (uint32_t i = 0; i < 4; i++) {
		p[off + i] = (uint8_t)(v >> (8 * i));
	}
}

static inline void
um_fpu_put64(uint8_t *p, uint32_t off, uint64_t v)
{
	for (uint32_t i = 0; i < 8; i++) {
		p[off + i] = (uint8_t)(v >> (8 * i));
	}
}

static inline uint64_t
um_fpu_get64(const uint8_t *p, uint32_t off)
{
	uint64_t v = 0;
	for (uint32_t i = 0; i < 8; i++) {
		v |= (uint64_t)p[off + i] << (8 * i);
	}
	return v;
}

static inline uint32_t
um_fpu_get32(const uint8_t *p, uint32_t off)
{
	return (uint32_t)p[off] | (uint32_t)p[off + 1] << 8 | (uint32_t)p[off + 2] << 16 | (uint32_t)p[off + 3] << 24;
}

/*
 * Initial FP state of a new thread (what fninit + ldmxcsr 0x1f80 + vzeroall + xsave produce):
 * fcw 0x37f, everything else 0, mxcsr 0x1f80, mxcsr_mask as probed, XSAVE header xstate_bv =
 * x87|SSE (all other components in init state), xcomp_bv 0 (standard format).
 */
static inline void
um_fpu_default_image(uint8_t *img, uint32_t size, uint32_t mxcsr_mask)
{
	for (uint32_t i = 0; i < size; i++) {
		img[i] = 0;
	}
	um_fpu_put16(img, UM_FX_FCW, UM_FPU_DEFAULT_FCW);
	um_fpu_put32(img, UM_FX_MXCSR, UM_FPU_DEFAULT_MXCSR);
	um_fpu_put32(img, UM_FX_MXCSR_MASK, mxcsr_mask);
	if (size >= UM_XSAVE_LEGACY_AND_HDR) {
		um_fpu_put64(img, UM_XSAVE_HDR, UM_XCR0_X87 | UM_XCR0_SSE);
	}
}

/*
 * Copy an image returned by the host into ifps. The software-available bytes 464..511 of ifps
 * (XNU's fp_valid / fp_save_layout) are kept; the host's copy of that range (Linux sw_bytes) is
 * dropped. Returns the number of bytes now valid (min(n, cap)).
 */
static inline uint32_t
um_fpu_import(uint8_t *dst, uint32_t cap, const uint8_t *src, uint32_t n)
{
	uint32_t m = n < cap ? n : cap;

	/* two block copies around the software bytes: a per-byte loop is too slow on every trap */
	__builtin_memcpy(dst, src, m < UM_FX_SW_START ? m : UM_FX_SW_START);
	if (m > UM_FX_SW_END) {
		__builtin_memcpy(dst + UM_FX_SW_END, src + UM_FX_SW_END, m - UM_FX_SW_END);
	}
	return m;
}

/*
 * Make an XNU-side image acceptable to the host's XRSTOR/ptrace path before sending it:
 * reserved MXCSR bits cleared (Linux rejects them with -EINVAL), xstate_bv limited to the host's
 * XCR0, standard format (xcomp_bv = 0), reserved header bytes zero.
 */
static inline void
um_fpu_sanitize_for_host(uint8_t *img, uint32_t size, uint64_t xcr0, uint32_t mxcsr_mask)
{
	um_fpu_put32(img, UM_FX_MXCSR, um_fpu_get32(img, UM_FX_MXCSR) & mxcsr_mask);
	if (size >= UM_XSAVE_LEGACY_AND_HDR) {
		um_fpu_put64(img, UM_XSAVE_HDR, um_fpu_get64(img, UM_XSAVE_HDR) & xcr0);
		for (uint32_t i = UM_XSAVE_HDR + 8; i < UM_XSAVE_LEGACY_AND_HDR; i++) {
			img[i] = 0;
		}
	}
}

/* xstate choice, values == osfmk/i386/fpu.h xstate_t (FP = 1, AVX = 2, AVX512 = 3) */
#define UM_XSTATE_NONE   0
#define UM_XSTATE_FP     1
#define UM_XSTATE_AVX    2
#define UM_XSTATE_AVX512 3

/*
 * Every um thread uses the widest state the HOST enabled (XCR0 as Linux set it, read with xgetbv),
 * never on-demand AVX-512 promotion: XNU's x86_AVX512_STATE flavors then work
 * on every thread of an AVX-512 host.
 */
static inline int
um_fpu_select_xstate(int have_xsave, int have_avx512f, uint64_t xcr0)
{
	if (!have_xsave) {
		return UM_XSTATE_FP;
	}
	if (have_avx512f && (xcr0 & UM_XCR0_AVX512_MASK) == UM_XCR0_AVX512_MASK) {
		return UM_XSTATE_AVX512;
	}
	if ((xcr0 & UM_XCR0_AVX_MASK) == UM_XCR0_AVX_MASK) {
		return UM_XSTATE_AVX;
	}
	return UM_XSTATE_FP;
}

/*
 * Where the AVX-512 components lie in the image differs between CPUs: Opmask, ZMM_Hi256 and Hi16_ZMM are
 * at 1088, 1152 and 1664 on Intel's (the numbers in XNU's struct x86_avx512_thread_state, fp_reg.h) and at
 * 832, 896 and 1408 on AMD's. So they are always taken from CPUID.
 */
struct um_fpu_avx512_off {
	uint32_t opmask, zmm_hi256, hi16_zmm;
};

/*
 * off[i]/sz[i] = CPUID.(EAX=0xD, ECX=i).EBX/EAX for the components enabled in XCR0, else 0. Returns 1 if the
 * kernel can use the host's layout for the chosen xstate: YMM_Hi128 @576 as in fp_reg.h; each component that
 * XNU reads or writes has the size of its registers, is aligned to 8, lies behind the header and within cap
 * bytes, and overlaps no other enabled component.
 */
static inline int
um_fpu_layout_ok(int xstate, const uint32_t off[32], const uint32_t sz[32], uint32_t cap)
{
	static const uint32_t want[8] = { [2] = 256, [5] = 64, [6] = 512, [7] = 1024 };

	if (xstate >= UM_XSTATE_AVX && off[2] != UM_XSAVE_LEGACY_AND_HDR) {
		return 0;
	}
	for (uint32_t i = 2; i < 8; i++) {
		if (want[i] == 0 || xstate < (i == 2 ? UM_XSTATE_AVX : UM_XSTATE_AVX512)) {
			continue;
		}
		if (sz[i] != want[i] || (off[i] & 7) != 0 || off[i] < UM_XSAVE_LEGACY_AND_HDR ||
		    (uint64_t)off[i] + sz[i] > cap) {
			return 0;
		}
		for (uint32_t j = 2; j < 32; j++) {
			if (j != i && sz[j] != 0 && off[i] < (uint64_t)off[j] + sz[j] && off[j] < (uint64_t)off[i] + sz[i]) {
				return 0;
			}
		}
	}
	return 1;
}

/*
 * Standard-format XSAVE image size for the components enabled in xcr0, AMX (17, 18) excluded
 * (Darwin has none; Linux leaves AMX out of the ptrace image unless the process asked for it).
 * off[i]/sz[i] as above, for i < 32. Equals CPUID.(0xD,0).EBX on hosts without AMX.
 */
static inline uint32_t
um_fpu_std_size(uint64_t xcr0, const uint32_t off[32], const uint32_t sz[32])
{
	uint32_t end = UM_XSAVE_LEGACY_AND_HDR;

	for (uint32_t i = 2; i < 32; i++) {
		if (i == 17 || i == 18 || !(xcr0 & (1ull << i)) || sz[i] == 0) {
			continue;
		}
		if (off[i] + sz[i] > end) {
			end = off[i] + sz[i];
		}
	}
	return end;
}

/* save-area size: at least XNU's struct for the state, the host image size, rounded up to 64 */
static inline uint32_t
um_fpu_area_size(uint32_t xnu_struct_size, uint32_t host_xsave_size)
{
	uint32_t s = xnu_struct_size > host_xsave_size ? xnu_struct_size : host_xsave_size;
	return (s + 63u) & ~63u;
}

#endif /* UM_X86_FPU_CORE_H */
