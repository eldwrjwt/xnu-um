/*
 * Host unit test for the thread state functions of generated/um_fpu.c: init_fpu, fpu_set_fxstate,
 * fpu_get_fxstate and fpu_dup_fxstate as the kernel has them (the Makefile cuts them out of that file), with
 * stand-ins for the rest of the kernel. A program sees Apple's layout whatever the host CPU's XSAVE layout is:
 * tested with made-up CPUID values (Intel's, AMD's, refused ones), and on a CPU with AVX-512 also with its own
 * CPUID and its real registers.
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#include <cpuid.h>
#include <setjmp.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <um/hostops.h>
#include "um_fpu_core.h"

static int checks, failures;
static const char *what = "";
#define CHECK(c) do { checks++; if (!(c)) { printf("FAIL %s:%d: %s: %s\n", __FILE__, __LINE__, what, #c); failures++; } } while (0)

/* ---- the host's side of an image: osfmk/mach/i386/fp_reg.h ---- */
struct x86_fx_thread_state {
	uint8_t  fx_a[24];
	uint32_t fx_MXCSR;
	uint8_t  fx_b[468];
	uint32_t fp_valid, fp_save_layout;
	uint8_t  fx_pad[8];
};
struct xsave_header { uint64_t xstate_bv, xcomp_bv; uint8_t xhrsvd[48]; };
typedef struct { uint8_t b[16]; } reg128_t;
typedef struct { uint8_t b[32]; } reg256_t;
typedef struct { uint8_t b[64]; } reg512_t;
struct x86_avx_thread_state {
	struct x86_fx_thread_state fp;
	struct xsave_header _xh;
	reg128_t x_YMM_Hi128[16];
};
struct x86_avx512_thread_state {        /* only its size and the parts up to YMM_Hi128 are used */
	struct x86_fx_thread_state fp;
	struct xsave_header _xh;
	reg128_t x_YMM_Hi128[16];
	uint8_t  rest[2688 - 832];
};
_Static_assert(offsetof(struct x86_fx_thread_state, fp_valid) == 496 && sizeof(struct x86_fx_thread_state) == 512 &&
    offsetof(struct x86_avx512_thread_state, x_YMM_Hi128) == 576 && sizeof(struct x86_avx512_thread_state) == 2688, "fp_reg.h");

/* ---- what a program sees: osfmk/mach/i386/_structs.h ---- */
typedef struct { uint8_t b[8]; } _STRUCT_OPMASK_REG;
typedef struct { uint8_t b[16]; } _STRUCT_XMM_REG;
typedef struct { uint8_t b[32]; } _STRUCT_YMM_REG;
typedef struct { uint8_t b[64]; } _STRUCT_ZMM_REG;
#define FX_PART \
	int      fpu_reserved[2]; \
	uint16_t fpu_fcw, fpu_fsw; \
	uint8_t  fpu_a[20]; \
	uint32_t fpu_mxcsr, fpu_mxcsrmask; \
	uint8_t  fpu_st[128]; \
	_STRUCT_XMM_REG fpu_xmm[16]; \
	uint8_t  fpu_rsrv4[96]; \
	int      fpu_reserved1
typedef struct { FX_PART; } x86_float_state64_t;
typedef struct { FX_PART; char avx_reserved1[64]; _STRUCT_XMM_REG fpu_ymmh0, ymmh_[15]; } x86_avx_state64_t;
typedef struct {
	FX_PART; char avx_reserved1[64];
	_STRUCT_XMM_REG fpu_ymmh0, ymmh_[15];
	_STRUCT_OPMASK_REG fpu_k0, k_[7];
	_STRUCT_YMM_REG fpu_zmmh0, zmmh_[15];
	_STRUCT_ZMM_REG fpu_zmm16, zmm_[15];
} x86_avx512_state64_t;
typedef struct {                        /* xmm8..15 are reserved here */
	FX_PART; char avx_reserved1[64];
	_STRUCT_XMM_REG fpu_ymmh0, ymmh_[7];
	_STRUCT_OPMASK_REG fpu_k0, k_[7];
	_STRUCT_YMM_REG fpu_zmmh0, zmmh_[7];
} x86_avx512_state32_t;
_Static_assert(offsetof(x86_avx512_state64_t, fpu_fcw) == 8 && offsetof(x86_avx512_state64_t, fpu_mxcsr) == 32 &&
    offsetof(x86_avx512_state64_t, fpu_xmm) == 168 && offsetof(x86_avx512_state64_t, fpu_ymmh0) == 588 &&
    offsetof(x86_avx512_state64_t, fpu_k0) == 844 && offsetof(x86_avx512_state64_t, fpu_zmmh0) == 908 &&
    offsetof(x86_avx512_state64_t, fpu_zmm16) == 1420 && sizeof(x86_avx512_state64_t) == 2444, "x86_avx512_state64");
_Static_assert(offsetof(x86_avx512_state32_t, fpu_k0) == 716 && offsetof(x86_avx512_state32_t, fpu_zmmh0) == 780 &&
    sizeof(x86_avx512_state32_t) == 1036, "x86_avx512_state32");

/* ---- the kernel around it ---- */
typedef int boolean_t, kern_return_t, thread_flavor_t;
typedef uint32_t *thread_state_t;
#define TRUE 1
#define FALSE 0
#define KERN_SUCCESS 0
#define KERN_FAILURE 5
enum { x86_AVX_STATE32 = 16, x86_AVX_STATE64, x86_AVX512_STATE32 = 19, x86_AVX512_STATE64 };
enum { FXSAVE32 = 1, FXSAVE64, XSAVE32, XSAVE64 };
typedef enum {
	UNDEFINED, FP, AVX, AVX512, UNDEFINED_FULL = 16, FP_FULL, AVX_FULL, AVX512_FULL
} xstate_t;
#define XFEM_X87 1u
#define XFEM_SSE 2u
#define XFEM_YMM 4u
#define XFEM_OPMASK 0x20u
#define XFEM_ZMM_HI256 0x40u
#define XFEM_HI16_ZMM 0x80u
#define AVX_XMASK 7u
#define AVX512_XMASK 0xe7u
typedef struct { void *ifps; xstate_t xstate; int lock; } *pcb_t;
typedef struct thread { __typeof__(*(pcb_t)0) machine; } *thread_t;
#define THREAD_NULL ((thread_t)0)
#define THREAD_TO_PCB(t) (&(t)->machine)
#define LCK_GRP_NULL 0
#define simple_lock(l, g) ((void)(l))
#define simple_unlock(l) ((void)(l))
#define assert(c) do { if (!(c)) { panic("assert %s", #c); } } while (0)
#define assertf(c, ...) assert(c)
#define VERIFY_SAVEAREA_ALIGNED(p, a) assert(((uintptr_t)(p) & ((a) - 1)) == 0)
#define __nochk_bcopy(s, d, n) memmove(d, s, n)
#define bzero(p, n) memset(p, 0, n)
#define DBG_AVX512_STATE(x) ((void)(x))
#define kprintf(...) ((void)snprintf(kline, sizeof(kline), __VA_ARGS__))
#define ml_set_interrupts_enabled(x) ((void)(x), 0)
#define clear_ts() ((void)0)
#define clear_fpu() ((void)0)
#define fp_save(t) ((void)(t))
#define um_trap_fp_changed(t) ((void)(t))
#define um_trap_fp_sync(t) ((void)(t))
#define fpu_thread_promote_avx512(t) ((void)(t), FALSE)
#define thread_is_64bit_addr(t) ((void)(t), TRUE)
#define CPUID_FEATURE_FXSR 1u
#define CPUID_FEATURE_XSAVE 2u
#define CPUID_LEAF7_FEATURE_AVX512F 4u
#define XCR0 0

static struct {                         /* the CPU that the kernel sees */
	uint64_t xcr0;
	uint32_t off[32], sz[32];
	int cpu, bootarg;               /* bootarg: avx512=N, -1 if not given */
} H;
static char kline[512], pline[512];
static jmp_buf on_panic;
static struct thread *me;
static struct { int cpu_xstate; } cpudata;
static const int boot_cpu_id = 0;
static xstate_t fpu_capability, fpu_default;
static uint32_t mxcsr_capability_mask = 0xffff;
static struct x86_avx512_thread_state initial_fp_state;
static uint32_t um_fpu_area, um_fpu_xsave_host;
static unsigned long long um_fpu_xcr0;
static uint8_t um_fpu_default_img[UM_XSAVE_MAX];
static const char *const xstate_name[] = { "UNDEFINED", "FP", "AVX", "AVX512" };

#define panic(...) do { snprintf(pline, sizeof(pline), __VA_ARGS__); longjmp(on_panic, 1); } while (0)
static uint32_t cpuid_features(void) { return CPUID_FEATURE_FXSR | CPUID_FEATURE_XSAVE; }
static uint32_t cpuid_leaf7_features(void) { return H.xcr0 & XFEM_OPMASK ? CPUID_LEAF7_FEATURE_AVX512F : 0; }
static int cpu_number(void) { return H.cpu; }
static uint64_t xgetbv(uint32_t r) { (void)r; return H.xcr0; }
static void um_x86_cpuid(uint32_t l, uint32_t i, uint32_t r[4]) { (void)l; r[0] = H.sz[i]; r[1] = H.off[i]; r[2] = r[3] = 0; }
static void PE_parse_boot_argn(const char *n, void *p, int s) { (void)n; if (H.bootarg >= 0) { memcpy(p, &H.bootarg, (size_t)s); } }
#define current_cpu_datap() (&cpudata)
static struct thread *current_thread(void) { return me; }
static xstate_t thread_xstate(struct thread *t) { return t->machine.xstate ? t->machine.xstate : fpu_default; }
static uint32_t fp_state_size(xstate_t state);
static void *
fp_state_alloc(xstate_t xs)             /* exactly as large as the kernel's zone: the sanitizer sees a write past it */
{
	size_t n = fp_state_size(xs);
	void *p = aligned_alloc(64, n);
	return p ? memset(p, 0, n) : NULL;
}
static void fp_state_free(void *p, xstate_t xs) { (void)xs; free(p); }

#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-but-set-variable"      /* read in DEBUG kernels only */
#include "um_fpu_cut.inc"
#pragma GCC diagnostic pop

/* ---- layouts ---- */
enum { PKRU = 9 };
static void
part(int i, uint32_t off, uint32_t sz)
{
	H.xcr0 |= 1ull << i;
	H.off[i] = off;
	H.sz[i] = sz;
}
static void
intel(void)
{
	memset(&H, 0, sizeof(H));
	H.xcr0 = 3; H.bootarg = -1;
	part(2, 576, 256); part(5, 1088, 64); part(6, 1152, 512); part(7, 1664, 1024); part(PKRU, 2688, 8);
}
static void
amd(void)
{
	intel();
	part(5, 832, 64); part(6, 896, 512); part(7, 1408, 1024); part(PKRU, 2432, 8);
}
static int
init_ok(void)
{
	pline[0] = 0;
	if (setjmp(on_panic)) {
		return 0;
	}
	init_fpu();
	return 1;
}

/* ---- values: a byte tells its register and its place in it ---- */
static uint8_t zval(int reg, int i) { return (uint8_t)(1 + (reg * 64 + i) * 167 % 255); }
static uint8_t kval(int reg, int i) { return (uint8_t)(1 + (reg * 8 + i + 77) * 91 % 255); }
#define BYTES(p) ((uint8_t *)(p))

static void
fill64(x86_avx512_state64_t *s)
{
	memset(s, 0, sizeof(*s));
	s->fpu_fcw = 0x37f;
	s->fpu_mxcsr = 0x1f80;
	s->fpu_mxcsrmask = 0xffff;
	for (int r = 0; r < 32; r++) {
		for (int i = 0; i < 64; i++) {
			uint8_t *d = r >= 16 ? BYTES(s) + 1420 + (r - 16) * 64 + i : i < 16 ? BYTES(s) + 168 + r * 16 + i :
			    i < 32 ? BYTES(s) + 588 + r * 16 + i - 16 : BYTES(s) + 908 + r * 32 + i - 32;
			*d = zval(r, i);
		}
	}
	for (int r = 0; r < 8; r++) {
		for (int i = 0; i < 8; i++) {
			BYTES(s)[844 + r * 8 + i] = kval(r, i);
		}
	}
}
/* how many bytes of the registers in Apple's layout are not fill64's */
static int
wrong64(const x86_avx512_state64_t *s)
{
	static x86_avx512_state64_t w;
	int n = 0;

	fill64(&w);
	for (size_t i = 168; i < sizeof(w); i++) {
		n += (i < 168 + 256 || i >= 588) && BYTES(s)[i] != BYTES(&w)[i];
	}
	return n;
}
/* the same for an image in the host's layout */
static int
wrong_img(const uint8_t *m)
{
	int n = 0;

	for (int r = 0; r < 32; r++) {
		for (int i = 0; i < 64; i++) {
			const uint8_t *p = r >= 16 ? m + H.off[7] + (r - 16) * 64 + i : i < 16 ? m + 160 + r * 16 + i :
			    i < 32 ? m + 576 + r * 16 + i - 16 : m + H.off[6] + r * 32 + i - 32;
			n += *p != zval(r, i);
		}
	}
	for (int r = 0; r < 8; r++) {
		for (int i = 0; i < 8; i++) {
			n += m[H.off[5] + (uint32_t)(r * 8 + i)] != kval(r, i);
		}
	}
	return n;
}
#define SET(t, s, f) fpu_set_fxstate(t, (thread_state_t)(void *)(s), f)
#define GET(t, s, f) fpu_get_fxstate(t, (thread_state_t)(void *)(s), f)
static uint64_t bv(struct thread *t) { return um_fpu_get64(t->machine.ifps, 512); }

static void
round_trip(const char *name)
{
	static x86_avx512_state64_t a, b;
	static x86_avx512_state32_t c, d;
	static x86_avx_state64_t v;
	struct thread t = {0}, child = {0}, t32 = {0};

	what = name;
	CHECK(init_ok());
	if (pline[0]) {
		printf("%s: panic: %s\n", name, pline);
		return;
	}
	if (setjmp(on_panic)) {
		printf("FAIL %s: panic: %s\n", name, pline);
		failures++;
		return;
	}
	CHECK(fpu_capability == AVX512 && fpu_default == AVX512 && um_fpu_area >= um_fpu_xsave_host);
	me = NULL;
	fill64(&a);
	CHECK(SET(&t, &a, x86_AVX512_STATE64) == 0 && bv(&t) == AVX512_XMASK);
	CHECK(wrong_img(t.machine.ifps) == 0);
	CHECK(GET(&t, &b, x86_AVX512_STATE64) == 0 && wrong64(&b) == 0);

	/* fork: the child has the whole image */
	fpu_dup_fxstate(&t, &child);
	memset(&b, 0, sizeof(b));
	CHECK(child.machine.ifps && GET(&child, &b, x86_AVX512_STATE64) == 0 && wrong64(&b) == 0);

	/* the AVX flavor changes the lower halves only */
	memset(&v, 0, sizeof(v));
	CHECK(GET(&t, &v, x86_AVX_STATE64) == 0 && memcmp(&v.fpu_ymmh0, &a.fpu_ymmh0, 256) == 0);
	CHECK(SET(&t, &v, x86_AVX_STATE64) == 0 && wrong_img(t.machine.ifps) == 0);

	/* a part that is all zero is marked as in its initial state, and no other part */
	memset(&a.fpu_k0, 0, 64);
	CHECK(SET(&t, &a, x86_AVX512_STATE64) == 0 && bv(&t) == (AVX512_XMASK & ~XFEM_OPMASK));
	fill64(&a);
	memset(&a.fpu_zmmh0, 0, 512);
	CHECK(SET(&t, &a, x86_AVX512_STATE64) == 0 && bv(&t) == AVX512_XMASK);
	memset(&a.fpu_zmm16, 0, 1024);
	CHECK(SET(&t, &a, x86_AVX512_STATE64) == 0 && bv(&t) == (AVX_XMASK | XFEM_OPMASK));
	memset(&a.fpu_ymmh0, 0, 256);
	CHECK(SET(&t, &a, x86_AVX512_STATE64) == 0 && bv(&t) == (3 | XFEM_OPMASK));

	/* 32-bit flavor: zmm0..7 and the masks */
	fill64(&a);
	memset(&c, 0, sizeof(c));
	memcpy(&c, &a, 168 + 128);
	memcpy(&c.fpu_ymmh0, &a.fpu_ymmh0, 128);
	memcpy(&c.fpu_k0, &a.fpu_k0, 64);
	memcpy(&c.fpu_zmmh0, &a.fpu_zmmh0, 256);
	CHECK(SET(&t32, &c, x86_AVX512_STATE32) == 0 && GET(&t32, &d, x86_AVX512_STATE32) == 0);
	CHECK(memcmp(BYTES(&c) + 168, BYTES(&d) + 168, 128) == 0 && memcmp(&c.fpu_ymmh0, &d.fpu_ymmh0, 128 + 64 + 256) == 0);
	const uint8_t *m = t32.machine.ifps;
	CHECK(memcmp(m + H.off[5], &a.fpu_k0, 64) == 0 && memcmp(m + H.off[6], &a.fpu_zmmh0, 256) == 0);

	free(t.machine.ifps); free(child.machine.ifps); free(t32.machine.ifps);
}

static void
refused(const char *name)
{
	what = name;
	CHECK(!init_ok() && strstr(pline, "layout not usable"));
}

static void
test_refused(void)
{
	amd(); H.off[6] = 832 + 56; refused("zmm_hi256 begins in opmask");
	amd(); H.off[7] = 1400; refused("hi16_zmm begins in zmm_hi256");
	amd(); H.off[5] = 768; refused("opmask in ymm_hi128");
	amd(); H.off[PKRU] = 2424; refused("pkru in hi16_zmm");
	amd(); H.off[5] = H.off[7]; refused("opmask at hi16_zmm's place");
	amd(); H.off[5] = 512; refused("opmask in the header");
	amd(); H.off[7] = UM_XSAVE_MAX - 1016; refused("hi16_zmm ends 8 bytes too late");
	amd(); H.off[7] = 0xfffffe00u; refused("offset + size does not fit in 32 bits");
	amd(); H.off[5] = 2444; refused("opmask not aligned to 8");
	amd(); H.sz[5] = 32; refused("opmask too small");
	amd(); H.sz[6] = 1024; refused("zmm_hi256 too large");
	amd(); H.sz[7] = 0; refused("no size for hi16_zmm");
	intel(); H.off[2] = 832; refused("ymm_hi128 not at 576");
	intel(); H.sz[2] = 128; refused("ymm_hi128 too small");
	/* the last place that fits */
	amd(); H.off[7] = UM_XSAVE_MAX - 1024;
	round_trip("hi16_zmm at the end of the room");
}

/* ---- this machine: its CPUID, its registers ---- */
static uint8_t zr[32][64] __attribute__((aligned(64))), kr[8][8], area[UM_XSAVE_MAX] __attribute__((aligned(64)));
#define Z4(op, a, b, c, d) op(a) op(b) op(c) op(d)
#define Z32(op) Z4(op, 0, 1, 2, 3) Z4(op, 4, 5, 6, 7) Z4(op, 8, 9, 10, 11) Z4(op, 12, 13, 14, 15) \
	Z4(op, 16, 17, 18, 19) Z4(op, 20, 21, 22, 23) Z4(op, 24, 25, 26, 27) Z4(op, 28, 29, 30, 31)
#define K8(op) Z4(op, 0, 1, 2, 3) Z4(op, 4, 5, 6, 7)
#define ZLOAD(n) "vmovdqu64 " #n "*64(%[z]), %%zmm" #n "\n\t"
#define ZSTORE(n) "vmovdqu64 %%zmm" #n ", " #n "*64(%[z])\n\t"
#define KLOAD(n) "kmovq " #n "*8(%[k]), %%k" #n "\n\t"
#define KSTORE(n) "kmovq %%k" #n ", " #n "*8(%[k])\n\t"
#define CLOBBERS "memory", "xmm0", "xmm1", "xmm2", "xmm3", "xmm4", "xmm5", "xmm6", "xmm7", "xmm8", "xmm9", "xmm10", \
	"xmm11", "xmm12", "xmm13", "xmm14", "xmm15", "xmm16", "xmm17", "xmm18", "xmm19", "xmm20", "xmm21", "xmm22", \
	"xmm23", "xmm24", "xmm25", "xmm26", "xmm27", "xmm28", "xmm29", "xmm30", "xmm31", "k1", "k2", "k3", "k4", "k5", \
	"k6", "k7"
__attribute__((target("avx512f,avx512bw"), noinline)) static void
regs_to_area(void)
{
	__asm__ volatile (Z32(ZLOAD) K8(KLOAD) "xsave64 (%[m])\n\tvzeroupper"
	    :: [z] "r"(zr), [k] "r"(kr), [m] "r"(area), "a"(AVX512_XMASK), "d"(0) : CLOBBERS);
}
__attribute__((target("avx512f,avx512bw"), noinline)) static void
area_to_regs(void)
{
	__asm__ volatile ("xrstor64 (%[m])\n\t" Z32(ZSTORE) K8(KSTORE) "vzeroupper"
	    :: [z] "r"(zr), [k] "r"(kr), [m] "r"(area), "a"(AVX512_XMASK), "d"(0) : CLOBBERS);
}

static void
test_this_cpu(void)
{
	unsigned a, b, c, d;
	static x86_avx512_state64_t s;
	struct thread t = {0};

	memset(&H, 0, sizeof(H));
	H.bootarg = -1;
	__cpuid(1, a, b, c, d);
	if (c & (1u << 27)) {
		__asm__ volatile ("xgetbv" : "=a"(a), "=d"(d) : "c"(0));
		H.xcr0 = (uint64_t)d << 32 | a;
	}
	b = 0;
	__get_cpuid_count(7, 0, &a, &b, &c, &d);
	if ((H.xcr0 & AVX512_XMASK) != AVX512_XMASK || !(b & 1u << 16) || !(b & 1u << 30)) {
		printf("test_fpu_state: no AVX-512 on this CPU: the part with real registers was not run\n");
		return;
	}
	for (uint32_t i = 2; i < 32; i++) {
		if (H.xcr0 & 1ull << i) {
			__cpuid_count(0xd, i, H.sz[i], H.off[i], c, d);
		}
	}
	round_trip("this CPU's layout");
	if (pline[0]) {
		return;
	}
	what = "real registers";

	/* registers -> XSAVE -> as from the host -> what a program sees */
	for (int r = 0; r < 32; r++) {
		for (int i = 0; i < 64; i++) {
			zr[r][i] = zval(r, i);
		}
	}
	for (int r = 0; r < 8; r++) {
		for (int i = 0; i < 8; i++) {
			kr[r][i] = kval(r, i);
		}
	}
	regs_to_area();
	CHECK(wrong_img(area) == 0);
	t.machine.ifps = fp_state_alloc(AVX512);
	t.machine.xstate = AVX512;
	um_fpu_import(t.machine.ifps, um_fpu_area, area, um_fpu_xsave_host);
	((struct x86_fx_thread_state *)t.machine.ifps)->fp_valid = TRUE;
	CHECK(GET(&t, &s, x86_AVX512_STATE64) == 0 && wrong64(&s) == 0);

	/* what a program sets -> as to the host -> XRSTOR -> registers */
	memset(t.machine.ifps, 0, um_fpu_area);
	fill64(&s);
	CHECK(SET(&t, &s, x86_AVX512_STATE64) == 0);
	memset(area, 0, sizeof(area));
	memcpy(area, t.machine.ifps, um_fpu_xsave_host);
	um_fpu_sanitize_for_host(area, um_fpu_xsave_host, um_fpu_xcr0, 0xffff);
	memset(zr, 0, sizeof(zr));
	memset(kr, 0, sizeof(kr));
	area_to_regs();
	int n = 0;
	for (int r = 0; r < 32; r++) {
		for (int i = 0; i < 64; i++) {
			n += zr[r][i] != zval(r, i);
		}
	}
	for (int r = 0; r < 8; r++) {
		for (int i = 0; i < 8; i++) {
			n += kr[r][i] != kval(r, i);
		}
	}
	CHECK(n == 0);
	free(t.machine.ifps);
	printf("test_fpu_state: real registers zmm0-31 and k0-7 with this CPU's layout: AVX-512 parts at %u, %u, %u\n",
	    H.off[5], H.off[6], H.off[7]);
}

/* boot-arg avx512=0 is read by the first CPU and holds for all. Last: init_fpu keeps it */
static void
test_bootarg(void)
{
	what = "avx512=0";
	intel(); H.bootarg = 0;
	CHECK(init_ok() && fpu_capability == AVX && fpu_default == AVX);
	CHECK(strstr(kline, "CPU0: AVX,"));
	H.cpu = 1;
	CHECK(init_ok() && fpu_capability == AVX && fpu_default == AVX);
	CHECK(strstr(kline, "CPU1: AVX,"));
}

int
main(void)
{
	intel(); round_trip("Intel's layout");
	amd(); round_trip("AMD's layout");
	amd(); H.xcr0 &= ~(1ull << PKRU); H.sz[PKRU] = 0; round_trip("AMD's layout without PKRU");
	CHECK(um_fpu_xsave_host == 2432);
	intel(); part(17, 2752, 64); part(18, 2816, 8192); round_trip("Intel's layout with AMX");
	CHECK(um_fpu_xsave_host == 2696);
	test_refused();
	test_this_cpu();
	test_bootarg();
	printf("test_fpu_state: %d checks, %d failures\n", checks, failures);
	return failures != 0;
}
