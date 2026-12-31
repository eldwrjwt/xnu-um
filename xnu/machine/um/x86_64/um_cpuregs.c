/*
 * xnu-um x86_64: virtual control registers and MSRs (backing for x86_64/um_proc_reg.h),
 * plus the recovery-based helpers that osfmk/x86_64/locore.s provides natively.
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 *
 * State lives in um_x86_vregs[cpu_number()] (x86_64/um_x86.h), not in cpu_data_t: the stock
 * struct pal_cpu_data is empty and changing it would change the cpu_data_t layout seen by every
 * stock-compiled object. Before the per-cpu %gs base is installed (um_x86_early_cpu_ready == false)
 * slot 0 is used.
 */
#include "um_pv.h"            /* paravirtual proc_reg.h: prototypes of everything defined here */
#include <mach/mach_types.h>
#include <kern/kern_types.h>
#include <kern/assert.h>
#include <kern/misc_protos.h>
#include <kern/ticket_lock.h>
#include <i386/proc_reg.h>
#include <i386/cpu_data.h>
#include <i386/eflags.h>
#include <i386/cpuid.h>
#include "../um_private.h"
#include "../um_slot.h"
#include "um_x86.h"
#include "um_x2apic_core.h"

/* the gs base is a real register: wrgsbase/rdgsbase (Linux >= 5.9 sets CR4.FSGSBASE) */
static inline void
um_wrgsbase(uint64_t v)
{
	__asm__ volatile ("wrgsbase %0" :: "r" (v) : "memory");
}

static inline uint64_t
um_rdgsbase(void)
{
	uint64_t v;
	__asm__ volatile ("rdgsbase %0" : "=r" (v));
	return v;
}

static inline uint64_t
um_rdfsbase(void)
{
	uint64_t v;
	__asm__ volatile ("rdfsbase %0" : "=r" (v));
	return v;
}

bool um_x86_early_cpu_ready;

/* the kernel per-cpu base: host op when offered (P-RT5, works without FSGSBASE), else wrgsbase */
void
um_x86_set_gsbase(uint64_t base)
{
	if (um_ops != NULL && um_ops->cpu_set_base != NULL && um_ops->cpu_set_base(base) == 0) {
		return;
	}
	um_wrgsbase(base);
}
struct um_x86_vregs um_x86_vregs[UM_MAX_CPUS];

static inline struct um_x86_vregs *
um_pal(void)
{
	if (__improbable(!um_x86_early_cpu_ready)) {
		return &um_x86_vregs[0];
	}
	return &um_x86_vregs[cpu_number()];
}

/* reset values of a freshly started CPU, as XNU expects to find them after vstart */
void
um_x86_cpuregs_init(uint32_t cpu)
{
	struct um_x86_vregs *pd = &um_x86_vregs[cpu];

	pd->um_cpu = cpu;
	pd->um_cr0 = CR0_PG | CR0_WP | CR0_NE | CR0_ET | CR0_MP | CR0_PE | CR0_AM;
	pd->um_cr2 = 0;
	pd->um_cr3 = 0;
	pd->um_cr4 = CR4_PAE | CR4_PGE | CR4_OSFXS | CR4_OSXMM | CR4_OSXSAVE | CR4_RDWRFSGS;
	pd->um_kernel_gs_base = 0;
	pd->um_tsc_deadline = 0;
	pd->um_msr_star = pd->um_msr_lstar = pd->um_msr_cstar = pd->um_msr_sfmask = 0;
	pd->um_msr_tsc_aux = cpu;
	pd->um_msr_pat = 0x0007040600070406ULL;   /* architectural reset value */
	pd->um_msr_misc = 0;
	pd->um_tr = 0;
	pd->um_ldt = 0;
}

uint64_t
um_x86_get_cr(int n)
{
	struct um_x86_vregs *pd = um_pal();

	switch (n) {
	case 0: return pd->um_cr0;
	case 2: return pd->um_cr2;
	case 3: return pd->um_cr3;
	case 4: return pd->um_cr4;
	default: return 0;
	}
}

void
um_x86_set_cr(int n, uint64_t v)
{
	struct um_x86_vregs *pd = um_pal();

	switch (n) {
	case 0: pd->um_cr0 = v; break;
	case 2: pd->um_cr2 = v; break;
	/* CR3: only a token. pmap_um tracks the active address space itself (set_dirbase). */
	case 3: pd->um_cr3 = v; break;
	case 4: pd->um_cr4 = v; break;
	default: break;
	}
}

uint64_t
um_x86_get_rflags(void)
{
	uint64_t f;

	__asm__ volatile ("pushf; pop %0" : "=r" (f));
	f &= ~(uint64_t)EFL_IF;
	if (um_irq_enabled()) {
		f |= EFL_IF;
	}
	return f;
}

void
um_x86_hlt(void)
{
	/* "hlt" with interrupts masked is how XNU parks a CPU for good (halt_cpu, panic) */
	uint32_t cpu = um_cpu_self();
	if (!um_irq_enabled()) {
		um_early_putx("xnu-um: hlt with interrupts masked (cpu parked); caller ",
		    (uint64_t)(uintptr_t)__builtin_return_address(0));
		for (;;) {
			um_ops->cpu_idle(cpu, UINT64_MAX);
		}
	}
	um_ops->cpu_idle(cpu, UINT64_MAX);
}

uint16_t um_x86_get_tr(void)          { return um_pal()->um_tr; }
void     um_x86_set_tr(uint16_t s)    { um_pal()->um_tr = s; }
uint16_t um_x86_get_ldt(void)         { return um_pal()->um_ldt; }
void     um_x86_set_ldt(uint16_t s)   { um_pal()->um_ldt = s; }

static uint32_t um_unknown_msr_logged;

/* ---- emulated x2APIC (um_x2apic_core.h): lapic_native.c in x2APIC mode talks to this ---- */
extern uint64_t busFreq;        /* osfmk/i386/tsc.c: APIC timer tick rate */
static struct um_x2apic um_x2apic_state[UM_MAX_CPUS];
static bool um_x2apic_ready[UM_MAX_CPUS];

static uint64_t
um_x2_bus_hz(void)
{
	return busFreq ? busFreq : 1000000000ull;
}

static uint64_t
um_x2_now_ticks(void)
{
	return (uint64_t)(((__uint128_t)um_ops->now_ns() * um_x2_bus_hz()) / 1000000000ull);
}

static struct um_x2apic *
um_x2apic_self(uint32_t cpu)
{
	if (!um_x2apic_ready[cpu]) {
		um_x2apic_reset(&um_x2apic_state[cpu], cpu);
		um_x2apic_ready[cpu] = true;
	}
	return &um_x2apic_state[cpu];
}

static void
um_x2apic_apply(uint32_t cpu, const struct um_x2_action *act)
{
	switch (act->kind) {
	case UM_X2_TIMER_ARM: {
		uint64_t ns = (uint64_t)(((__uint128_t)act->timer_ticks * 1000000000ull) / um_x2_bus_hz());
		um_ops->timer_arm(cpu, um_ops->now_ns() + ns);
		break;
	}
	case UM_X2_TIMER_CANCEL:
		um_ops->timer_arm(cpu, UINT64_MAX);
		break;
	case UM_X2_IPI:
		if (act->delivery == 5 || act->delivery == 6) {
			/* INIT / STARTUP: APs are started with ops->cpu_start (um_start.c), not by IPIs */
			break;
		}
		for (uint32_t c = 0; c < um_ncpus; c++) {
			if (um_x2_ipi_targets(act, cpu, c)) {
				um_ops->cpu_kick(c, UM_IRQ_IPI);
			}
		}
		break;
	default:
		break;
	}
}

/*
 * Boot-time identity/power MSRs (research/darwin-abi-notes.md A9) read as constants; mitigation and
 * TSX control MSRs accept writes into a small soft store (they only matter on bare metal: the host
 * kernel owns speculation controls).
 */
#define UM_ARCH_CAP_VALUE  ((1ull << 0) /* RDCL_NO */ | (1ull << 1) /* IBRS_ALL */ | \
	                    (1ull << 3) /* SKIP_L1DFL_VMENTRY */ | (1ull << 5) /* MDS_NO */ | (1ull << 8) /* TAA_NO */)
static const uint32_t um_soft_msrs[] = {
	0x48 /* SPEC_CTRL */, MSR_IA32_TSX_FORCE_ABORT, MSR_IA32_TSX_CTRL, MSR_IA32_MCU_OPT_CTRL,
	MSR_IA32_PERF_CTL, 0x49 /* PRED_CMD */, 0x10b /* FLUSH_CMD */,
	0x174 /* SYSENTER_CS */, 0x175 /* SYSENTER_ESP */, 0x176 /* SYSENTER_EIP */,  /* no sysenter path */
	0x1d9 /* DEBUGCTL: LBR/BTF have no effect at CPL3 */,
};
static uint64_t um_soft_msr_val[UM_MAX_CPUS][sizeof(um_soft_msrs) / sizeof(um_soft_msrs[0])];

static int
um_soft_msr_index(uint32_t msr)
{
	for (unsigned i = 0; i < sizeof(um_soft_msrs) / sizeof(um_soft_msrs[0]); i++) {
		if (um_soft_msrs[i] == msr) {
			return (int)i;
		}
	}
	return -1;
}

/* returns true if the MSR is implemented; *val receives the value */
static bool
um_x86_msr_read(uint32_t msr, uint64_t *val)
{
	struct um_x86_vregs *pd = um_pal();
	uint64_t v = 0;

	switch (msr) {
	case MSR_IA32_GS_BASE:          v = um_rdgsbase(); break;
	case MSR_IA32_FS_BASE:          v = um_rdfsbase(); break;  /* host TLS; never written */
	case MSR_IA32_KERNEL_GS_BASE:   v = pd->um_kernel_gs_base; break;
	case MSR_IA32_STAR:             v = pd->um_msr_star; break;
	case MSR_IA32_LSTAR:            v = pd->um_msr_lstar; break;
	case MSR_IA32_CSTAR:            v = pd->um_msr_cstar; break;
	case MSR_IA32_FMASK:            v = pd->um_msr_sfmask; break;
	case MSR_IA32_TSC_AUX:          v = pd->um_msr_tsc_aux; break;
	case MSR_IA32_CR_PAT:           v = pd->um_msr_pat; break;
	case MSR_IA32_TSC_DEADLINE:     v = pd->um_tsc_deadline; break;
	case MSR_IA32_EFER:
		v = MSR_IA32_EFER_SCE | MSR_IA32_EFER_LME | MSR_IA32_EFER_LMA | MSR_IA32_EFER_NXE;
		break;
	case MSR_IA32_APIC_BASE:
		/* x2APIC mode, enabled, no MMIO base (lapic_native.c then never maps the APIC page); BSP on cpu 0 */
		v = MSR_IA32_APIC_BASE_ENABLE | MSR_IA32_APIC_BASE_EXTENDED |
		    (pd->um_cpu == 0 ? MSR_IA32_APIC_BASE_BSP : 0);
		break;
	case MSR_IA32_MISC_ENABLE:
		v = pd->um_msr_misc;
		break;
	case MSR_CORE_THREAD_COUNT:
		/* [31:16] cores, [15:0] threads: one thread per core, one core per vCPU */
		v = ((uint64_t)um_slot_topo_cpus() << 16) | um_slot_topo_cpus();   /* off: um_ncpus */
		break;
	case MSR_IA32_BIOS_SIGN_ID:     v = 0; break;        /* microcode revision unknown */
	case MSR_IA32_PLATFORM_ID:      v = 0; break;
	case MSR_PLATFORM_INFO:         v = 0; break;        /* no ratio info: tsc frequency is calibrated */
	case MSR_IA32_ARCH_CAPABILITIES: v = UM_ARCH_CAP_VALUE; break;
	case MSR_FLEX_RATIO:            v = 0; break;        /* flex ratio disabled */
	case MSR_IA32_PERF_STS:         v = 0; break;
	default: {
		int i = um_soft_msr_index(msr);
		if (i >= 0) {
			*val = um_soft_msr_val[pd->um_cpu][i];
			return true;
		}
		if (msr >= UM_X2APIC_MSR_BASE && msr <= UM_X2APIC_MSR_END) {
			*val = um_x2apic_read(um_x2apic_self(pd->um_cpu), msr - UM_X2APIC_MSR_BASE, um_x2_now_ticks());
			return true;
		}
	}
		*val = 0;
		return false;
	}
	*val = v;
	return true;
}

static bool
um_x86_msr_write(uint32_t msr, uint64_t v)
{
	struct um_x86_vregs *pd = um_pal();

	switch (msr) {
	case MSR_IA32_GS_BASE:
		um_x86_set_gsbase(v);
		return true;
	case MSR_IA32_FS_BASE:
		/* %fs belongs to the host C library (TLS): never touch it */
		return true;
	case MSR_IA32_KERNEL_GS_BASE:   pd->um_kernel_gs_base = v; return true;
	case MSR_IA32_STAR:             pd->um_msr_star = v; return true;
	case MSR_IA32_LSTAR:            pd->um_msr_lstar = v; return true;
	case MSR_IA32_CSTAR:            pd->um_msr_cstar = v; return true;
	case MSR_IA32_FMASK:            pd->um_msr_sfmask = v; return true;
	case MSR_IA32_TSC_AUX:          pd->um_msr_tsc_aux = v; return true;
	case MSR_IA32_CR_PAT:           pd->um_msr_pat = v; return true;
	case MSR_IA32_MISC_ENABLE:      pd->um_msr_misc = v; return true;
	case MSR_IA32_EFER:             return true;
	case MSR_IA32_APIC_BASE:        return true;
	case MSR_IA32_BIOS_SIGN_ID:     return true;
	case MSR_IA32_TSC_DEADLINE:
		pd->um_tsc_deadline = v;
		/* deadline in TSC ticks; 0 disarms */
		um_x86_tsc_deadline_arm(v);
		return true;
	default: {
		int i = um_soft_msr_index(msr);
		if (i >= 0) {
			um_soft_msr_val[pd->um_cpu][i] = v;
			return true;
		}
		if (msr >= UM_X2APIC_MSR_BASE && msr <= UM_X2APIC_MSR_END) {
			struct um_x2_action act = um_x2apic_write(um_x2apic_self(pd->um_cpu),
			    msr - UM_X2APIC_MSR_BASE, v, um_x2_now_ticks());
			um_x2apic_apply(pd->um_cpu, &act);
			return true;
		}
		return false;
	}
	}
}

uint64_t
um_x86_rdmsr64(uint32_t msr)
{
	uint64_t v;

	if (!um_x86_msr_read(msr, &v) && um_unknown_msr_logged < 32) {
		um_unknown_msr_logged++;
		um_early_putx("xnu-um: rdmsr of unemulated MSR ", msr);
	}
	return v;
}

void
um_x86_wrmsr64(uint32_t msr, uint64_t val)
{
	if (!um_x86_msr_write(msr, val) && um_unknown_msr_logged < 32) {
		um_unknown_msr_logged++;
		um_early_putx("xnu-um: wrmsr of unemulated MSR (ignored) ", msr);
	}
}

/* ---- port I/O and XCR0 (um_pv.h redirects) ---- */
static uint32_t um_pio_logged;

unsigned int
um_x86_pio_in(i386_ioport_t port, unsigned int size)
{
	if (um_pio_logged < 16) {
		um_pio_logged++;
		um_early_putx("xnu-um: port read (no device, all ones) ", port);
	}
	return size == 4 ? 0xffffffffu : (size == 2 ? 0xffffu : 0xffu);
}

void
um_x86_pio_out(i386_ioport_t port, __unused unsigned int size, __unused unsigned int datum)
{
	if (um_pio_logged < 16) {
		um_pio_logged++;
		um_early_putx("xnu-um: port write (dropped) ", port);
	}
}

void
um_x86_xsetbv(uint32_t mask_hi, uint32_t mask_lo)
{
	uint32_t lo, hi;

	__asm__ volatile ("xgetbv" : "=a"(lo), "=d"(hi) : "c"(0));    /* unprivileged with CR4.OSXSAVE */
	if (lo != mask_lo || hi != mask_hi) {
		um_early_putx("xnu-um: xsetbv to a different XCR0 ignored (host XCR0 fixed): ",
		    ((uint64_t)mask_hi << 32) | mask_lo);
	}
}

/* ---- osfmk/x86_64/locore.s replacements ---- */

int
um_x86_rdmsr64_carefully(uint32_t msr, uint64_t *val)
{
	return um_x86_msr_read(msr, val) ? 0 : 1;
}

int
um_x86_wrmsr64_carefully(uint32_t msr, uint64_t val)
{
	return um_x86_msr_write(msr, val) ? 0 : 1;
}

int
rdmsr64_carefully(uint32_t msr, uint64_t *val)
{
	return um_x86_rdmsr64_carefully(msr, val);
}

int
wrmsr64_carefully(uint32_t msr, uint64_t val)
{
	return um_x86_wrmsr64_carefully(msr, val);
}

/* the locore.s symbol behind the wrmsr64_carefully declaration */
int wrmsr_carefully(uint32_t msr, uint64_t val);
int
wrmsr_carefully(uint32_t msr, uint64_t val)
{
	return um_x86_wrmsr64_carefully(msr, val);
}

int
rdmsr_carefully(uint32_t msr, uint32_t *lo, uint32_t *hi)
{
	uint64_t v;
	int r = um_x86_rdmsr64_carefully(msr, &v);
	*lo = (uint32_t)v;
	*hi = (uint32_t)(v >> 32);
	return r;
}

/*
 * pmap_safe_read / hw_lck_ticket_reserve_orig_allow_invalid: natively these recover from a
 * kernel page fault on unmapped memory (locore.s RECOVER entries). That is part of their contract:
 * a sequestered zone (ZC_SEQUESTER, e.g. select_set) keeps the VA of a freed element but zone_gc may
 * depopulate its page, and waitq wakeups still lock such a set through a stale link with
 * hw_lck_ticket_lock_allow_invalid() (fatal kernel fault at shutdown: select_waitq_wakeup_and_deinit
 * <- sowakeup <- unp_detach, scratch/smc/boot4.log). In xnu-um a kernel fault is a host signal that
 * the kfault op can only retry or make fatal, so both test the kernel mapping first (lock-free pmap
 * lookup) and report "invalid" when the page is gone. Not closed: a depopulation of that very page
 * between the test and the access (a resumable kfault with register state would close it).
 */
extern addr64_t kvtophys(vm_offset_t addr);
int pmap_safe_read(void *src, void *dst);

int
pmap_safe_read(void *src, void *dst)
{
	vm_offset_t a = (vm_offset_t)src;

	if (kvtophys(a) == 0 || kvtophys(a + sizeof(uint64_t) - 1) == 0) {
		return 0;
	}
	*(volatile uint64_t *)dst = *(volatile uint64_t *)src;
	return 1;
}

hw_lck_ticket_t
hw_lck_ticket_reserve_orig_allow_invalid(hw_lck_ticket_t *lck);

hw_lck_ticket_t
hw_lck_ticket_reserve_orig_allow_invalid(hw_lck_ticket_t *lck)
{
	uint32_t *word = (uint32_t *)(void *)lck;
	uint32_t o;

	if (kvtophys((vm_offset_t)word) == 0) {
		hw_lck_ticket_t t;
		t.lck_value = 0;        /* page gone (depopulated sequestered zone element): invalid */
		return t;
	}
	o = __c11_atomic_load((_Atomic uint32_t *)word, __ATOMIC_RELAXED);

	for (;;) {
		hw_lck_ticket_t t;
		if (!(o & (1u << HW_LCK_TICKET_LOCK_VALID_BIT))) {
			t.lck_value = 0;
			return t;
		}
		if (__c11_atomic_compare_exchange_weak((_Atomic uint32_t *)word, &o,
		    o + HW_LCK_TICKET_LOCK_INC_WORD, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
			t.lck_value = o;
			return t;
		}
	}
}
