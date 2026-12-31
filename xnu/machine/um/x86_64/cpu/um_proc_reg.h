/*
 * Copyright (c) 2000-2024 Apple Inc. All rights reserved.
 * Copyright (c) 2026 xnu-um contributors.
 *
 * @APPLE_OSREFERENCE_LICENSE_HEADER_START@
 *
 * This file contains Original Code and/or Modifications of Original Code
 * as defined in and that are subject to the Apple Public Source License
 * Version 2.0 (the 'License'). You may not use this file except in
 * compliance with the License. The rights granted to you under the License
 * may not be used to create, or enable the creation or redistribution of,
 * unlawful or unlicensed copies of an Apple operating system, or to
 * circumvent, violate, or enable the circumvention or violation of, any
 * terms of an Apple operating system software license agreement.
 *
 * Please obtain a copy of the License at
 * http://www.opensource.apple.com/apsl/ and read it before using this file.
 *
 * The Original Code and all software distributed under the License are
 * distributed on an 'AS IS' basis, WITHOUT WARRANTY OF ANY KIND, EITHER
 * EXPRESS OR IMPLIED, AND APPLE HEREBY DISCLAIMS ALL SUCH WARRANTIES,
 * INCLUDING WITHOUT LIMITATION, ANY WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE, QUIET ENJOYMENT OR NON-INFRINGEMENT.
 * Please see the License for the specific language governing rights and
 * limitations under the License.
 *
 * @APPLE_OSREFERENCE_LICENSE_HEADER_END@
 */
/*
 * xnu-um x86_64: paravirtual replacement for the privileged-instruction inlines of
 * osfmk/i386/proc_reg.h (the block between "#ifndef ASSEMBLER" and "#endif ASSEMBLER").
 *
 * The XNU kernel runs at CPL3 inside a Linux process, so mov %crN, rdmsr/wrmsr, lgdt/lidt/ltr,
 * swapgs, invlpg, wbinvd, clts, cli/sti/hlt would #GP. Instead of rewriting every i386 file that
 * uses these helpers, proc_reg.h includes this header under CONFIG_UM and the helpers become
 * calls into a per-vCPU *virtual* register file (x86_64/um_cpuregs.c):
 *   - CR0/CR2/CR3/CR4: software copies (CR3 is just the "current pmap" token for pmap_um);
 *   - MSRs: GS_BASE/FS_BASE map to the real bases (wrgsbase/rdgsbase, Linux enables FSGSBASE),
 *           KERNEL_GS_BASE/STAR/LSTAR/... are software, TSC_DEADLINE arms the host timer,
 *           x2APIC MSRs (0x800-0x8ff) drive the emulated local APIC (IPIs -> cpu_kick);
 *   - RFLAGS.IF reflects the soft interrupt mask (um_cpu_shared.irq_enabled);
 *   - descriptor-table loads, TLB and cache maintenance are no-ops (the host owns them).
 * Unprivileged instructions (rdtsc, rdtscp, segment register reads, cpuid) stay native.
 *
 * Function names and signatures are identical to proc_reg.h so the remaining osfmk/i386 code
 * compiles unmodified.
 */
#ifndef _UM_X86_PROC_REG_H_
#define _UM_X86_PROC_REG_H_

#ifndef ASSEMBLER

#include <sys/cdefs.h>
#include <stdint.h>

__BEGIN_DECLS

/* ---- virtual register file (um_cpuregs.c) ---- */
extern uint64_t um_x86_get_cr(int n);
extern void     um_x86_set_cr(int n, uint64_t v);
extern uint64_t um_x86_rdmsr64(uint32_t msr);
extern void     um_x86_wrmsr64(uint32_t msr, uint64_t val);
extern int      um_x86_rdmsr64_carefully(uint32_t msr, uint64_t *val);
extern int      um_x86_wrmsr64_carefully(uint32_t msr, uint64_t val);
extern uint64_t um_x86_get_rflags(void);
extern void     um_x86_hlt(void);
extern uint16_t um_x86_get_tr(void);
extern void     um_x86_set_tr(uint16_t);
extern uint16_t um_x86_get_ldt(void);
extern void     um_x86_set_ldt(uint16_t);

#define set_ts() set_cr0(get_cr0() | CR0_TS)

/* segment registers: reads are unprivileged; writes are ignored (the host owns selectors and a
 * null-selector load into %gs/%fs could clobber the per-cpu base on some CPUs) */
static inline uint16_t
get_es(void)
{
	uint16_t es;
	__asm__ volatile ("mov %%es, %0" : "=r" (es));
	return es;
}
static inline void set_es(uint16_t es) { (void)es; }

static inline uint16_t
get_ds(void)
{
	uint16_t ds;
	__asm__ volatile ("mov %%ds, %0" : "=r" (ds));
	return ds;
}
static inline void set_ds(uint16_t ds) { (void)ds; }

static inline uint16_t
get_fs(void)
{
	uint16_t fs;
	__asm__ volatile ("mov %%fs, %0" : "=r" (fs));
	return fs;
}
static inline void set_fs(uint16_t fs) { (void)fs; }

static inline uint16_t
get_gs(void)
{
	uint16_t gs;
	__asm__ volatile ("mov %%gs, %0" : "=r" (gs));
	return gs;
}
static inline void set_gs(uint16_t gs) { (void)gs; }

static inline uint16_t
get_ss(void)
{
	uint16_t ss;
	__asm__ volatile ("mov %%ss, %0" : "=r" (ss));
	return ss;
}
static inline void set_ss(uint16_t ss) { (void)ss; }

static inline uintptr_t get_cr0(void)          { return (uintptr_t)um_x86_get_cr(0); }
static inline void      set_cr0(uintptr_t v)   { um_x86_set_cr(0, v); }
static inline uintptr_t get_cr2(void)          { return (uintptr_t)um_x86_get_cr(2); }
static inline uintptr_t get_cr3_raw(void)      { return (uintptr_t)um_x86_get_cr(3); }
static inline void      set_cr3_raw(uintptr_t v) { um_x86_set_cr(3, v); }
static inline uintptr_t get_cr3_base(void)     { return (uintptr_t)(um_x86_get_cr(3) & ~0xFFFULL & ~(1ULL << 63)); }
static inline void
set_cr3_composed(uintptr_t base, uint16_t pcid, uint64_t preserve)
{
	um_x86_set_cr(3, base | pcid | (preserve << 63));
}
static inline uintptr_t get_cr4(void)          { return (uintptr_t)um_x86_get_cr(4); }
static inline void      set_cr4(uintptr_t v)   { um_x86_set_cr(4, v); }

/* RFLAGS with IF taken from the soft interrupt mask */
static inline uintptr_t get_rflags(void)       { return (uintptr_t)um_x86_get_rflags(); }
static inline uintptr_t x86_get_flags(void)    { return (uintptr_t)um_x86_get_rflags(); }  /* IF = soft mask */

static inline void clear_ts(void)              { um_x86_set_cr(0, um_x86_get_cr(0) & ~0x8ULL /* CR0_TS */); }

static inline unsigned short get_tr(void)      { return um_x86_get_tr(); }
static inline void set_tr(unsigned int seg)    { um_x86_set_tr((uint16_t)seg); }
static inline unsigned short sldt(void)        { return um_x86_get_ldt(); }
static inline void lldt(unsigned int seg)      { um_x86_set_ldt((uint16_t)seg); }

struct fake_descriptor;
static inline void lgdt(uintptr_t *desc)       { (void)desc; }
static inline void lidt(uintptr_t *desc)       { (void)desc; }
static inline void swapgs(void)                { }
static inline void hlt(void)                   { um_x86_hlt(); }

#ifdef MACH_KERNEL_PRIVATE
extern int rdmsr64_carefully(uint32_t msr, uint64_t *val);
extern int wrmsr64_carefully(uint32_t msr, uint64_t val);
#endif  /* MACH_KERNEL_PRIVATE */

static inline void wbinvd(void)                { }
static inline void invlpg(uintptr_t addr)      { (void)addr; __asm__ volatile ("" ::: "memory"); }
static inline void clac(void)                  { }
static inline void stac(void)                  { }

#define rdmsr(msr, lo, hi) do {                                         \
	uint64_t __um_v = um_x86_rdmsr64((uint32_t)(msr));              \
	(lo) = (uint32_t)__um_v;                                        \
	(hi) = (uint32_t)(__um_v >> 32);                                \
} while (0)

#define wrmsr(msr, lo, hi) \
	um_x86_wrmsr64((uint32_t)(msr), ((uint64_t)(uint32_t)(hi) << 32) | (uint32_t)(lo))

#define rdtsc(lo, hi) \
	__asm__ volatile("lfence; rdtsc" : "=a" (lo), "=d" (hi))

#define rdtsc_nofence(lo, hi) \
	__asm__ volatile("rdtsc" : "=a" (lo), "=d" (hi))

#define write_tsc(lo, hi) do { (void)(lo); (void)(hi); } while (0)  /* TSC is host-owned */

/* user-mode rdpmc needs CR4.PCE (Linux only sets it for perf mmap users): report 0 */
#define rdpmc(counter, lo, hi) do { (void)(counter); (lo) = 0; (hi) = 0; } while (0)

#ifdef XNU_KERNEL_PRIVATE

#define X86_MAX_LBRS    32
struct x86_lbr_record {
	uint64_t        from_rip;
	uint64_t        to_rip;
	uint64_t        info;
};

typedef struct x86_lbrs {
	uint64_t                lbr_tos;
	struct x86_lbr_record   lbrs[X86_MAX_LBRS];
} x86_lbrs_t;

extern void do_mfence(void);
#define mfence() do_mfence()
#endif

#ifdef __LP64__
static inline uint64_t
rdpmc64(uint32_t pmc)
{
	(void)pmc;
	return 0;
}

static inline uint64_t rdmsr64(uint32_t msr)              { return um_x86_rdmsr64(msr); }
static inline void     wrmsr64(uint32_t msr, uint64_t val) { um_x86_wrmsr64(msr, val); }

static inline uint64_t
rdtsc64(void)
{
	uint64_t lo, hi;
	rdtsc(lo, hi);
	return ((hi) << 32) | (lo);
}

static inline uint64_t
rdtsc64_nofence(void)
{
	uint64_t lo, hi;
	rdtsc_nofence(lo, hi);
	return ((hi) << 32) | (lo);
}

static inline uint64_t
rdtscp64(uint32_t *aux)
{
	uint64_t lo, hi;
	__asm__ volatile ("rdtscp; mov %%ecx, %1"
                                          : "=a" (lo), "=d" (hi), "=m" (*aux)
                                          :
                                          : "ecx");
	return ((hi) << 32) | (lo);
}
#endif /* __LP64__ */

extern int rdmsr_carefully(uint32_t msr, uint32_t *lo, uint32_t *hi);
__END_DECLS

#endif  /* ASSEMBLER */

#endif /* _UM_X86_PROC_REG_H_ */
