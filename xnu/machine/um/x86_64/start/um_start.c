/*
 * xnu-um x86_64 boot: _um_kernel_entry (replaces osfmk/x86_64/start.s + vstart()).
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * UM-COMPONENT: osfmk
 *
 * This TU also compiles the unmodified osfmk/i386/i386_init.c (Apple APSL, see that file) with the
 * paravirtual prelude, so i386_init(), i386_init_slave(), do_init_slave() and their globals
 * (kernelBootArgs, physmap_base, ...) are Apple's code. What vstart() does on bare metal is done
 * here instead:
 *   - attach host ops (version check, boot info copy), register irq entry + preempt trampoline;
 *   - virtual register files, TSC calibration against the host clock, virtual CPUID (the TSC/bus
 *     frequency is published in leaf 0x40000010 so tsc_init() takes its VMM path);
 *   - boot_args from um_boot_info (no EFI memory map: i386_vm_init uses um_bi; device tree copied
 *     into a BSS "boot data window" that ml_static_ptovirt() maps);
 *   - PE_init_platform(FALSE), cpu_data_alloc/cpu_desc_init/cpu_desc_load (gs base = cpu_data),
 *     cpu_syscall_init, then i386_init() on the boot interrupt stack (x86_init_wrapper).
 * Secondary vCPUs: i386_start_cpu() (um_mp.c) -> ops->cpu_start -> um_secondary_entry().
 * start.s data symbols (boot interrupt stack, MCA stack) are defined at the end.
 */
#include "um_pv.h"
/* i386_init.c's dyn_dblmap() builds non-executable pmap aliases above dblmap_max; under xnu-um the
 * "double map" is the identity (see um_doublemap_init), so the stock body is renamed and replaced. */
#define dyn_dblmap um_stock_dyn_dblmap
#include "src/osfmk/i386/i386_init.c"
#undef dyn_dblmap

#include <pexpert/i386/boot.h>
#include <sys/csr.h>
#include "um_private.h"
#include "um_trustcache.h"
#include "um_slot.h"
#include "um_x86.h"
#include "um_pcislot.h"

__attribute__((noreturn, visibility("default")))
void um_kernel_entry(const struct um_hostops *ops, const struct um_boot_info *bi);
void um_secondary_entry(uint32_t cpu, void *arg) __attribute__((noreturn));
int  um_kfault_entry(uint32_t cpu, uint64_t addr, uint32_t access, uint64_t pc);   /* um_kfault.c */
int  um_kfault_entry_regs(uint32_t cpu, uint64_t addr, uint32_t access, struct um_uregs *regs);   /* with the registers */
int  um_ktrap_entry(uint32_t cpu, uint32_t trapno, void *regs);                     /* um_ktrap.c */
extern bool um_kfault_registered;
vm_offset_t um_x86_ml_static_ptovirt(vm_offset_t paddr);

extern cpu_data_t *cpu_data_master;          /* mp_desc.c */
extern void cpu_desc_init(cpu_data_t *cdp);
extern void cpu_desc_load(cpu_data_t *cdp);
extern void cpu_syscall_init(cpu_data_t *cdp);

/* ---- boot data window: "physical" addresses below RAM that ml_static_ptovirt maps to BSS ---- */
#define UM_BOOTDATA_PA     0x00100000u          /* 1 MiB: far below um_bi.phys_base */
#define UM_BOOTDATA_SIZE   (4u << 20)
static uint8_t um_bootdata[UM_BOOTDATA_SIZE] __attribute__((aligned(4096)));
static boot_args um_boot_args __attribute__((aligned(4096)));
/* last page of the window: EFI system table (um_firmware.c); the device tree goes at offset 0 */
#define UM_BOOTDATA_EFI_OFF (UM_BOOTDATA_SIZE - 4096u)
static uint8_t um_tc_scratch[4096];
void um_x86_firmware_init(boot_args *args, void *efi_st_va, uint32_t efi_st_pa);
uint32_t um_x86_build_device_tree(uint8_t *buf, uint32_t cap, bool display, uint64_t tc_pa, uint64_t tc_len);
void um_crypto_register(void);

vm_offset_t
um_x86_ml_static_ptovirt(vm_offset_t paddr)
{
	if (paddr >= um_bi.phys_base && paddr - um_bi.phys_base < um_bi.phys_size) {
		return (vm_offset_t)um_phystokv(paddr);
	}
	if (paddr >= UM_BOOTDATA_PA && paddr - UM_BOOTDATA_PA < UM_BOOTDATA_SIZE) {
		return (vm_offset_t)&um_bootdata[paddr - UM_BOOTDATA_PA];
	}
	return 0;
}

static void
um_copy_cmdline(char *dst, const char *src, size_t n)
{
	size_t i = 0;
	if (src != NULL) {
		for (; i + 1 < n && src[i] != 0; i++) {
			dst[i] = src[i];
		}
	}
	dst[i] = 0;
}

static bool um_early_bootarg_u32(const char *word, uint32_t *val);
void um_bootfb_fill(boot_args *a);   /* um_bootfb.c */

static void
um_build_boot_args(boot_args *a)
{
	bzero(a, sizeof(*a));
	a->Revision = kBootArgsRevision2_0;
	a->Version = kBootArgsVersion2;
	a->efiMode = kBootArgsEfiMode64;
	um_copy_cmdline(a->CommandLine, um_bi.boot_args, sizeof(a->CommandLine));
	a->PhysicalMemorySize = um_bi.phys_size;
	a->FSBFrequency = 100000000ull;      /* nominal; the real rates come from cpuid 0x40000010 */
	a->MemoryMap = 0;                     /* i386_vm_init (um_vm_init.c) uses um_bi */
	a->MemoryMapSize = 0;
	a->MemoryMapDescriptorSize = sizeof(EfiMemoryRange);   /* efi_init divides by it; 0 entries */
	/*
	 * System Integrity Protection: a Mac booter always passes the NVRAM csr-active-config.
	 * xnu-um defaults to the `csrutil disable` set (CSR_DISABLE_FLAGS, bsd/sys/csr.h), which the
	 * hostfs root needs (e.g. shared_region_map_and_slide_2_np requires CSR_ALLOW_UNRESTRICTED_FS
	 * for a cache file that is not SIP-protected). um_csr=<n> overrides it; um_csr=0 enforces SIP.
	 */
	a->flags |= kBootArgsFlagCSRActiveConfig;
	a->csrActiveConfig = CSR_DISABLE_FLAGS;
	(void)um_early_bootarg_u32("um_csr", &a->csrActiveConfig);
	if (um_bi.device_tree != NULL && um_bi.device_tree_size != 0) {
		if (um_bi.device_tree_size > UM_BOOTDATA_EFI_OFF) {
			um_fatal("xnu-um: device tree larger than the boot data window");
		}
		bcopy(um_bi.device_tree, um_bootdata, (size_t)um_bi.device_tree_size);
		a->deviceTreeP = UM_BOOTDATA_PA;
		a->deviceTreeLength = (uint32_t)um_bi.device_tree_size;
	} else {
		/* no host device tree: a minimal one (/chosen/random-seed, um_firmware.c) */
		uint32_t display = 0;   /* um_dtdisp=1: /arm-io/disp0, see um_firmware.c */
		uint32_t tc_count = 0;
		uint32_t tc_len = um_trustcache_build(um_bi.boot_args, um_tc_scratch,
		    (uint32_t)sizeof(um_tc_scratch), &tc_count);
		uint64_t tc_pa = 0;

		if (tc_len != 0) {
			uint64_t hi = um_bi.phys_avail_end & ~(uint64_t)0xfff;
			uint64_t lo = (um_bi.phys_free + 0xfff) & ~(uint64_t)0xfff;
			if (hi > lo + 4096 && hi <= um_bi.phys_base + um_bi.phys_size) {
				tc_pa = hi - 4096;
				um_bi.phys_avail_end = tc_pa;
				bcopy(um_tc_scratch, (uint8_t *)um_bi.physmap + (tc_pa - um_bi.phys_base), tc_len);
				um_early_putx("xnu-um: trust cache: entries ", tc_count);
				um_early_putx("xnu-um: trust cache: pa ", tc_pa);
			} else {
				tc_len = 0;
			}
		}

		(void)um_early_bootarg_u32("um_dtdisp", &display);
		a->deviceTreeLength = um_x86_build_device_tree(um_bootdata, UM_BOOTDATA_EFI_OFF, display == 1,
		    tc_pa, tc_len);
		if (display == 1) {
			um_early_puts("xnu-um: device tree: /arm-io/disp0 added (um_dtdisp=1)\n");
		}
		a->deviceTreeP = UM_BOOTDATA_PA;
	}
	um_bootfb_fill(a);  /* boot_args->Video = host display0 fb 0 */
	a->kaddr = 0;      /* only vstart() (not used) derives physfree from these */
	a->ksize = 0;
	um_x86_firmware_init(a, &um_bootdata[UM_BOOTDATA_EFI_OFF], UM_BOOTDATA_PA + UM_BOOTDATA_EFI_OFF);
}

/*
 * doublemap_init() equivalent. On hardware the IDT/GDT/LDT/TSS, trampolines and per-cpu shadows in __HIB
 * are aliased at a randomized PML4 slot so SIDT/SGDT do not leak the kernel slide. xnu-um has no
 * hardware descriptor tables (lgdt/lidt/ltr are no-ops, traps arrive from the host), so DBLMAP() and
 * LDTALIAS() are the identity over the whole kernel window.
 */
static void
um_doublemap_init(void)
{
	dblmap_base = VM_MIN_KERNEL_ADDRESS;
	dblmap_max = VM_MAX_KERNEL_ADDRESS;
	dblmap_dist = 0;
	idt64_hndl_table0[6] = (uint64_t)(uintptr_t)&kernel_stack_mask;
}

vm_offset_t dyn_dblmap(vm_offset_t cva, vm_offset_t sz);
vm_offset_t
dyn_dblmap(vm_offset_t cva, vm_offset_t sz)
{
	assert((sz & PAGE_MASK) == 0);
	assert(cva != 0);
	return 0;                     /* alias offset: identity */
}

/* early kprintf/panic output (PE_init_kprintf replaces it at STARTUP(KPRINTF)) */
static void
um_early_kputc(char c)
{
	if (c != '\r') {
		um_ops->console_write(&c, 1);
	}
}

/* boot progress on the host console (boot-arg independent; cheap) */
#define UM_BOOT_STEP(what) um_early_puts("xnu-um: boot: " what "\n")

/* ---- TSC frequency ---- */
uint64_t um_tsc_hz;
static const char *um_tsc_src = "calibrated";

/*
 * 1. A hypervisor that publishes the TSC rate (KVM / VMware convention: leaf 0x40000010 eax = TSC kHz;
 *    e.g. 3000007 kHz) is the rate the host kernel's own TSC clocksource uses, so guest
 *    time then runs at host CLOCK_MONOTONIC rate (kHz granularity: < 1 ppm at GHz rates).
 * 2. Otherwise calibrate against host CLOCK_MONOTONIC over 50 ms, reading each clock sample between two
 *    TSC reads and keeping the tightest of 8 tries at both ends (a short single-sample calibration is
 *    several ppm off against leaf 0x40000010).
 */
static uint64_t
um_tsc_hz_from_hypervisor(void)
{
	uint32_t a, b, c, d;

	__asm__ volatile ("cpuid" : "=a" (a), "=b" (b), "=c" (c), "=d" (d) : "a" (1u), "c" (0u));
	if (!(c & (1u << 31))) {                     /* CPUID.1:ECX.hypervisor */
		return 0;
	}
	__asm__ volatile ("cpuid" : "=a" (a), "=b" (b), "=c" (c), "=d" (d) : "a" (0x40000000u), "c" (0u));
	bool kvm = b == 0x4b4d564b && c == 0x564b4d56 && d == 0x0000004d;     /* "KVMKVMKVM\0\0\0" */
	bool vmw = b == 0x61774d56 && c == 0x4d566572 && d == 0x65726177;     /* "VMwareVMware" */
	if (!(kvm || vmw) || a < 0x40000010) {
		return 0;
	}
	__asm__ volatile ("cpuid" : "=a" (a), "=b" (b), "=c" (c), "=d" (d) : "a" (0x40000010u), "c" (0u));
	return (uint64_t)a * 1000;
}

static void
um_tsc_sample(uint64_t *ns, uint64_t *tsc)
{
	uint64_t best = UINT64_MAX;

	for (int i = 0; i < 8; i++) {
		uint64_t c0 = rdtsc64(), t = um_ops->now_ns(), c1 = rdtsc64();
		if (c1 - c0 < best) {
			best = c1 - c0;
			*ns = t;
			*tsc = c0 + (c1 - c0) / 2;
		}
	}
}

static uint64_t
um_calibrate_tsc(void)
{
	const uint64_t span_ns = 50 * 1000 * 1000;   /* 50 ms */
	uint64_t t0, c0, t1, c1;

	um_tsc_sample(&t0, &c0);
	do {
		t1 = um_ops->now_ns();
	} while (t1 - t0 < span_ns);
	um_tsc_sample(&t1, &c1);
	return (uint64_t)(((__uint128_t)(c1 - c0) * 1000000000ull) / (t1 - t0));
}

/* numeric boot-arg word=<n> (decimal or 0x hex) from the host command line */
static bool
um_early_bootarg_u32(const char *word, uint32_t *val)
{
	const char *p = um_bi.boot_args;
	size_t n = strlen(word);

	while (p != NULL && *p != 0) {
		while (*p == ' ') {
			p++;
		}
		if (strncmp(p, word, n) == 0 && p[n] == '=') {
			const char *q = p + n + 1;
			uint32_t base = 10, v = 0;
			bool any = false;

			if (q[0] == '0' && (q[1] == 'x' || q[1] == 'X')) {
				base = 16;
				q += 2;
			}
			for (;; q++) {
				uint32_t d;
				if (*q >= '0' && *q <= '9') {
					d = (uint32_t)(*q - '0');
				} else if (base == 16 && *q >= 'a' && *q <= 'f') {
					d = (uint32_t)(*q - 'a' + 10);
				} else if (base == 16 && *q >= 'A' && *q <= 'F') {
					d = (uint32_t)(*q - 'A' + 10);
				} else {
					break;
				}
				if (d >= base) {
					break;
				}
				v = v * base + d;
				any = true;
			}
			if (any && (*q == 0 || *q == ' ')) {
				*val = v;
				return true;
			}
			return false;
		}
		while (*p != 0 && *p != ' ') {
			p++;
		}
	}
	return false;
}

/* boot-arg present as a word in the host command line (PE_parse_boot_argn is not usable this early) */
static bool
um_early_bootarg(const char *word)
{
	const char *p = um_bi.boot_args;
	size_t n = strlen(word);

	while (p != NULL && *p != 0) {
		while (*p == ' ') {
			p++;
		}
		if (strncmp(p, word, n) == 0 && (p[n] == 0 || p[n] == ' ' || p[n] == '=')) {
			return true;
		}
		while (*p != 0 && *p != ' ') {
			p++;
		}
	}
	return false;
}

static uint64_t
um_tsc_frequency(void)
{
	uint64_t hz = 0;

	if (!um_early_bootarg("um_tsc_calibrate")) {     /* force calibration even under a hypervisor */
		hz = um_tsc_hz_from_hypervisor();
		if (hz != 0) {
			um_tsc_src = "hypervisor leaf 0x40000010";
			return hz;
		}
	}
	return um_calibrate_tsc();
}

__attribute__((noreturn, visibility("default")))
void
um_kernel_entry(const struct um_hostops *ops, const struct um_boot_info *bi)
{
	um_hostops_attach(ops, bi);
	um_early_puts("xnu-um: XNU xnu-12377.121.6 x86_64 DEVELOPMENT: um_kernel_entry (machine layer)\n");
#if XNU_UM_TESTS
	um_early_puts("xnu-um: TEST BUILD (XNU_UM_TESTS=1), not for promotion\n");
#endif /* XNU_UM_TESTS */

	for (uint32_t i = 0; i < um_nslots; i++) {   /* shape B: slots too (um_slot.c); off: um_nslots == um_ncpus */
		um_x86_cpuregs_init(i);
	}

	um_tsc_hz = um_tsc_frequency();
	um_early_puts("xnu-um: TSC source: ");
	um_early_puts(um_tsc_src);
	um_early_puts("\n");
	um_early_putx("xnu-um: TSC Hz ", um_tsc_hz);
	/* bus (APIC timer) at 100 MHz nominal; tscGranularity = tsc/bus */
	um_x86_cpuid_init(um_slot_topo_cpus(), (uint32_t)(um_tsc_hz / 1000), 100000);
	UM_BOOT_STEP("cpuid");

	/* per-cpu data of the boot cpu: %gs before anything touches CPU_DATA() */
	um_x86_set_gsbase((uint64_t)(uintptr_t)cpu_data_master);
	um_x86_early_cpu_ready = true;
	UM_BOOT_STEP("gs base");

	ops->set_irq_entry(um_irq_entry);
	ops->set_preempt_trampoline(um_preempt_trampoline);
	uint32_t pcs = 0;                         /* boot-arg um_pcislot=1 (default 0); off = no slot */

	(void)um_early_bootarg_u32("um_pcislot", &pcs);
	if (pcs == 1 && um_hostop_sz(set_kfault_entry_regs) != NULL) {
		/* the same entry with the registers, which the slot's register windows need; only with the slot */
		ops->set_kfault_entry_regs(um_kfault_entry_regs);
		um_kfault_registered = true;
		um_pcislot_init();                /* no slot on the host = nothing changes */
	} else if (ops->set_kfault_entry != NULL) {   /* v4: kernel-mode faults -> vm_fault(kernel_map) */
		if (pcs == 1) {
			um_early_puts("xnu-um pcislot: um_pcislot=1 refused: the host has no set_kfault_entry_regs\n");
		}
		ops->set_kfault_entry(um_kfault_entry);
		um_kfault_registered = true;
	}
	if (ops->set_ktrap_entry != NULL) {       /* v5: kernel ud1/ud2/int3/#DE -> kernel_trap() */
		ops->set_ktrap_entry(um_ktrap_entry);
	}
	UM_BOOT_STEP("irq entry");

	/* --- vstart() equivalent --- */
	PE_kputc = um_early_kputc;    /* early panics print (debug.c: PE_kputc == NULL means silent) */
	um_build_boot_args(&um_boot_args);
	kernelBootArgs = &um_boot_args;
	physfree = NULL;
	/* Idle_PTs_init() equivalent: all of RAM is mapped RW at um_bi.physmap (phystokv) */
	physmap_base = (uint64_t)(uintptr_t)um_bi.physmap - um_bi.phys_base;
	physmap_max = (uint64_t)(uintptr_t)um_bi.physmap + um_bi.phys_size;
	um_doublemap_init();
	PE_init_platform(FALSE, kernelBootArgs);
	UM_BOOT_STEP("PE_init_platform");
	/* Idle_PTs_init() calls early_random() first: it seeds the early DRBG (DT random-seed + rdseed) that
	 * read_erandom() uses until the corecrypto kext registers the kernel PRNG */
	(void)early_random();
	UM_BOOT_STEP("early_random");
	um_crypto_register();          /* stands in for the corecrypto kext (um_crypto.c) */

	cpu_data_alloc(TRUE);
	UM_BOOT_STEP("cpu_data_alloc");
	cpu_desc_init(cpu_datap(0));
	UM_BOOT_STEP("cpu_desc_init");
	cpu_desc_load(cpu_datap(0));     /* GS_BASE (= cpu_data_master again), soft KERNEL_GS_BASE, no-op lgdt/lidt/ltr */
	cpu_syscall_init(cpu_datap(0));  /* STAR/LSTAR/... into the soft MSR file */
	UM_BOOT_STEP("cpu_desc");
	um_vcpus[0].started = 1;

	early_boot = 0;
	um_early_puts("xnu-um: entering i386_init\n");
	x86_init_wrapper((uintptr_t)i386_init, cpu_datap(0)->cpu_int_stack_top);   /* noreturn */
}

/* secondary vCPU: host thread started by ops->cpu_start (um_mp.c i386_start_cpu) */
void
um_secondary_entry(uint32_t cpu, __unused void *arg)
{
	cpu_data_t *cdp = cpu_datap((int)cpu);

	um_x86_set_gsbase((uint64_t)(uintptr_t)cdp);
	um_vcpus[cpu].started = 1;
	cpu_desc_load(cdp);
	lapic_init_slave();
	x86_init_wrapper((uintptr_t)i386_init_slave, cdp->cpu_int_stack_top);     /* noreturn */
}

/* ---- start.s data: boot cpu interrupt stack (cpu_data_master->cpu_int_stack_top), MCA stack ---- */
#define UM_XSTR2(x) #x
#define UM_XSTR(x) UM_XSTR2(x)
__asm__ (
	".section __DATA,__data\n"
	".p2align 12\n"
	".globl _low_intstack\n"
	".globl _gIOHibernateRestoreStack\n"
	"_low_intstack:\n"
	"_gIOHibernateRestoreStack:\n"
	".space " UM_XSTR(INTSTACK_SIZE) "\n"
	".globl _low_eintstack\n"
	".globl _gIOHibernateRestoreStackEnd\n"
	"_low_eintstack:\n"
	"_gIOHibernateRestoreStackEnd:\n"
	".p2align 12\n"
	".globl _mc_task_stack\n"
	"_mc_task_stack:\n"
	".space " UM_XSTR(INTSTACK_SIZE) "\n"
	".globl _mc_task_stack_end\n"
	"_mc_task_stack_end:\n"
	".text\n");
