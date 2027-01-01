/*
 * xnu-um x86_64 "firmware": the minimal EFI system table and ACPI tables a booter/VMM would hand XNU.
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * UM-COMPONENT: osfmk
 *
 *   - EFI_SYSTEM_TABLE_64 (valid signature + CRC32, no runtime services, no configuration tables) in the
 *     boot data window (boot_args.efiSystemTable is 32-bit; ml_static_ptovirt maps the window), so
 *     efi_init() records gPEEFISystemTable and reports "No runtime table present".
 *   - ACPI 2.0 RSDP -> XSDT -> MADT with one enabled Processor Local APIC entry per vCPU (APIC id =
 *     cpu number, matching the x2APIC emulation), in one RAM page carved from the start of
 *     [phys_free, phys_avail_end) before the VM free list is built (acpi.c reads tables through
 *     PHYSMAP_PTOV). efi_get_rsdp_physaddr() (model_dep wrapper) returns um_x86_acpi_rsdp_pa, so
 *     acpi_count_enabled_logical_processors() == um_ncpus.
 */
#include <kern/assert.h>
#include <mach/vm_param.h>
#include <pexpert/pexpert.h>
#include <pexpert/i386/boot.h>
#include <pexpert/i386/efi.h>
#include <libkern/crc.h>
#include <string.h>
#include "um_private.h"
#include "um_identity.h"
#include "um_slot.h"

uint64_t um_x86_acpi_rsdp_pa;
void um_x86_firmware_init(boot_args *args, void *efi_st_va, uint32_t efi_st_pa);

struct um_acpi_hdr {
	char     sig[4];
	uint32_t length;
	uint8_t  revision;
	uint8_t  checksum;
	char     oem_id[6];
	char     oem_table_id[8];
	uint32_t oem_revision;
	char     creator_id[4];
	uint32_t creator_revision;
} __attribute__((packed));

struct um_acpi_rsdp {
	char     sig[8];
	uint8_t  checksum;          /* bytes 0..19 */
	char     oem_id[6];
	uint8_t  revision;          /* 2 = ACPI 2.0+ */
	uint32_t rsdt_pa;
	uint32_t length;
	uint64_t xsdt_pa;
	uint8_t  ext_checksum;      /* all 36 bytes */
	uint8_t  reserved[3];
} __attribute__((packed));

struct um_madt_lapic {
	uint8_t  type;              /* 0 = Processor Local APIC */
	uint8_t  length;            /* 8 */
	uint8_t  acpi_processor_id;
	uint8_t  apic_id;
	uint32_t flags;             /* bit 0: enabled */
} __attribute__((packed));

_Static_assert(sizeof(struct um_acpi_hdr) == 36, "ACPI header");
_Static_assert(sizeof(struct um_acpi_rsdp) == 36, "RSDP");

#define UM_FW_RSDP_OFF  0x000
#define UM_FW_XSDT_OFF  0x040
#define UM_FW_MADT_OFF  0x100

static uint8_t
um_cksum(const void *p, size_t n)
{
	const uint8_t *b = p;
	uint8_t s = 0;

	for (size_t i = 0; i < n; i++) {
		s = (uint8_t)(s + b[i]);
	}
	return (uint8_t)(0 - s);
}

static void
um_acpi_hdr_init(struct um_acpi_hdr *h, const char sig[4], uint32_t length, uint8_t rev)
{
	memcpy(h->sig, sig, 4);
	h->length = length;
	h->revision = rev;
	memcpy(h->oem_id, "XNU-UM", 6);
	memcpy(h->oem_table_id, "XNUUMVM ", 8);
	h->oem_revision = 1;
	memcpy(h->creator_id, "XUMF", 4);
	h->creator_revision = 1;
	h->checksum = 0;
	h->checksum = um_cksum(h, length);
}

void
um_x86_firmware_init(boot_args *args, void *efi_st_va, uint32_t efi_st_pa)
{
	/* --- EFI system table (boot data window) --- */
	EFI_SYSTEM_TABLE_64 *st = efi_st_va;

	bzero(st, sizeof(*st));
	st->Hdr.Signature = EFI_SYSTEM_TABLE_SIGNATURE;
	st->Hdr.Revision = EFI_2_00_SYSTEM_TABLE_REVISION;
	st->Hdr.HeaderSize = sizeof(*st);
	st->RuntimeServices = 0;
	st->NumberOfTableEntries = 0;
	st->ConfigurationTable = 0;
	st->Hdr.CRC32 = 0;
	st->Hdr.CRC32 = crc32(0L, st, st->Hdr.HeaderSize);
	args->efiSystemTable = efi_st_pa;

	/* --- ACPI tables: one RAM page taken off the free range --- */
	uint64_t pa = round_page_64(um_bi.phys_free);
	uint32_t ncpu = um_nslots;     /* shape B: every slot is a processor entry (um_slot.c); off: um_ncpus */
	uint32_t madt_len = (uint32_t)(sizeof(struct um_acpi_hdr) + 8 + ncpu * sizeof(struct um_madt_lapic));

	if (ncpu == 0 || ncpu > 255 || UM_FW_MADT_OFF + madt_len > PAGE_SIZE ||
	    pa + PAGE_SIZE > um_bi.phys_avail_end) {
		um_fatal("xnu-um: cannot build the ACPI tables (cpu count / free RAM)");
	}
	um_bi.phys_free = pa + PAGE_SIZE;     /* um_vm_init builds the free list from here */

	uint8_t *page = um_phystokv(pa);
	bzero(page, PAGE_SIZE);

	/* MADT: header, LocalApicAddress, Flags (PCAT_COMPAT = 0), processor entries */
	struct um_acpi_hdr *madt = (struct um_acpi_hdr *)(page + UM_FW_MADT_OFF);
	uint32_t *madt_fixed = (uint32_t *)(madt + 1);
	madt_fixed[0] = 0xfee00000u;           /* nominal; xnu-um has no MMIO APIC (x2APIC MSRs) */
	madt_fixed[1] = 0;
	struct um_madt_lapic *e = (struct um_madt_lapic *)(madt_fixed + 2);
	for (uint32_t i = 0; i < ncpu; i++) {
		e[i].type = 0;
		e[i].length = sizeof(e[i]);
		e[i].acpi_processor_id = (uint8_t)i;
		e[i].apic_id = (uint8_t)i;
		e[i].flags = 1;
	}
	um_acpi_hdr_init(madt, "APIC", madt_len, 3);

	/* XSDT with one entry */
	struct um_acpi_hdr *xsdt = (struct um_acpi_hdr *)(page + UM_FW_XSDT_OFF);
	uint64_t madt_pa = pa + UM_FW_MADT_OFF;
	memcpy(xsdt + 1, &madt_pa, sizeof(madt_pa));
	um_acpi_hdr_init(xsdt, "XSDT", (uint32_t)(sizeof(*xsdt) + sizeof(uint64_t)), 1);

	/* RSDP (ACPI 2.0) */
	struct um_acpi_rsdp *rsdp = (struct um_acpi_rsdp *)(page + UM_FW_RSDP_OFF);
	memcpy(rsdp->sig, "RSD PTR ", 8);
	memcpy(rsdp->oem_id, "XNU-UM", 6);
	rsdp->revision = 2;
	rsdp->rsdt_pa = 0;
	rsdp->length = sizeof(*rsdp);
	rsdp->xsdt_pa = pa + UM_FW_XSDT_OFF;
	rsdp->checksum = um_cksum(rsdp, 20);
	rsdp->ext_checksum = um_cksum(rsdp, sizeof(*rsdp));

	um_x86_acpi_rsdp_pa = pa + UM_FW_RSDP_OFF;
}

/*
 * Minimal flattened device tree (pexpert/device_tree.h format) for hosts that pass none:
 *   / { name = "device-tree"; compatible = "xnu-um"; }
 *   /chosen { name = "chosen"; random-seed = 64 bytes; }   (PE_get_random_seed: early_random's seed)
 * The seed comes from RDSEED/RDRAND (unprivileged) mixed with the host clock.
 */
uint32_t um_x86_build_device_tree(uint8_t *buf, uint32_t cap, bool display, uint64_t tc_pa, uint64_t tc_len);

struct um_dt_w {
	uint8_t *buf;
	uint32_t cap, off;
};

static void
um_dt_u32(struct um_dt_w *w, uint32_t v)
{
	if (w->off + 4 > w->cap) {
		um_fatal("xnu-um: device tree buffer too small");
	}
	memcpy(w->buf + w->off, &v, 4);
	w->off += 4;
}

static void
um_dt_prop(struct um_dt_w *w, const char *name, const void *val, uint32_t len)
{
	uint32_t padded = (len + 3) & ~3u;

	if (w->off + 32 + 4 + padded > w->cap) {
		um_fatal("xnu-um: device tree buffer too small");
	}
	bzero(w->buf + w->off, 32 + 4 + padded);
	strlcpy((char *)w->buf + w->off, name, 32);
	w->off += 32;
	um_dt_u32(w, len);
	memcpy(w->buf + w->off, val, len);
	w->off += padded;
}

static uint64_t
um_hw_random64(void)
{
	uint64_t x = 0;
	uint8_t ok = 0;

	for (int i = 0; i < 64 && !ok; i++) {
		__asm__ volatile ("rdseed %0; setc %1" : "=r"(x), "=qm"(ok) : : "cc");
	}
	for (int i = 0; i < 64 && !ok; i++) {
		__asm__ volatile ("rdrand %0; setc %1" : "=r"(x), "=qm"(ok) : : "cc");
	}
	/* mix in the host clock and TSC (sole source only if the CPU lacks both instructions) */
	x ^= um_ops->now_ns() * 0x9e3779b97f4a7c15ull;
	x ^= __builtin_ia32_rdtsc() * 0xc2b2ae3d27d4eb4full;
	return x;
}

static void
um_dt_str(struct um_dt_w *w, const char *name, const char *val)
{
	um_dt_prop(w, name, val, (uint32_t)strlen(val) + 1);
}

/*
 * The device tree an Intel Mac booter would build, reduced to what XNU and macOS userspace read
 * (identity values from um_identity.c):
 *   /                  name, compatible = "<model>\0xnu-um\0" (UMPlatformExpert matches "xnu-um"),
 *                      model, product-name, board-id, manufacturer, serial-number
 *                      -> IOPlatformExpertDevice properties, IOPlatformSerialNumber
 *   /chosen            random-seed; apfs-preboot-uuid (kern.apfsprebootuuid; kern.bootuuid is set
 *                      by um_platform.cpp); nvram-bank-size/-count/-current-bank and
 *                      nvram-proxy-data (the CHRP bank IODTNVRAM starts from)
 *   /efi               firmware-abi "EFI64" (the macOS installer classifies a machine with /efi
 *                      and no apple-coprocessor-version as legacy Intel)
 *   /chosen/memory-map TrustCache: added when um_trust_cdhash= supplies static trust cache entries.
 *   /efi/platform      system-id -> IOPlatformUUID (generatePlatformUUID). No FSBFrequency:
 *                      tsc_init keeps its BASE_NHM_CLOCK_SOURCE / ART defaults as before.
 *   /arm-io/disp0      only with um_dtdisp=1 (arm64 programs of macOS 27): device_type "display-subsystem". Their
 *                      IOMobileFramebuffer library counts these nodes to know how many built-in displays to wait for,
 *                      and looks for none without them. One node, for UMIOMFB's one display.
 * No /options node: um_platform.cpp adds it (then the IODTNVRAM on it) after the security extensions
 * are loaded. AppleImage4's phase 0 reads /options when it exists and crashes on x86 (a
 * getProperty with a NULL key), as it never sees one on an Intel Mac at that point.
 */
uint32_t
um_x86_build_device_tree(uint8_t *buf, uint32_t cap, bool display, uint64_t tc_pa, uint64_t tc_len)
{
	struct um_dt_w w = { .buf = buf, .cap = cap, .off = 0 };
	const struct um_identity *id = um_identity_get(um_hw_random64);
	char compat[64];
	size_t ml = strlen(id->model);
	uint32_t u32;
	uint64_t seed[8];

	for (unsigned i = 0; i < 8; i++) {
		seed[i] = um_hw_random64();
	}
	if (ml + 1 + sizeof("xnu-um") > sizeof(compat)) {
		ml = sizeof(compat) - 1 - sizeof("xnu-um");
	}
	memcpy(compat, id->model, ml);
	compat[ml] = 0;
	memcpy(compat + ml + 1, "xnu-um", sizeof("xnu-um"));

	um_dt_u32(&w, 7);       /* root */
	um_dt_u32(&w, display ? 3 : 2); /* chosen, efi, arm-io */
	um_dt_str(&w, "name", "device-tree");
	um_dt_prop(&w, "compatible", compat, (uint32_t)(ml + 1 + sizeof("xnu-um")));
	um_dt_str(&w, "model", id->model);
	um_dt_str(&w, "product-name", id->model);
	um_dt_str(&w, "board-id", id->board_id);
	um_dt_str(&w, "manufacturer", id->manufacturer);
	um_dt_str(&w, "serial-number", id->serial);

	um_dt_u32(&w, id->have_boot_uuid ? 7 : 6);   /* /chosen */
	um_dt_u32(&w, tc_len != 0 ? 1u : 0u);
	um_dt_str(&w, "name", "chosen");
	um_dt_prop(&w, "random-seed", seed, sizeof(seed));
	bzero(seed, sizeof(seed));
	if (id->have_boot_uuid) {
		/* no "boot-uuid" here: IOFindBSDRoot would root on the IOMedia with that UUID instead of rd= */
		um_dt_str(&w, "apfs-preboot-uuid", id->boot_uuid);
	}
	u32 = id->nvram_size;
	um_dt_prop(&w, "nvram-bank-size", &u32, 4);
	u32 = 1;
	um_dt_prop(&w, "nvram-bank-count", &u32, 4);
	u32 = 0;
	um_dt_prop(&w, "nvram-current-bank", &u32, 4);
	um_dt_prop(&w, "nvram-proxy-data", id->nvram_image, id->nvram_size);
	if (tc_len != 0) {
		struct {
			uint64_t paddr;
			uint64_t length;
		} tc_range = { tc_pa, tc_len };

		um_dt_u32(&w, 2);       /* /chosen/memory-map: name, TrustCache */
		um_dt_u32(&w, 0);
		um_dt_str(&w, "name", "memory-map");
		um_dt_prop(&w, "TrustCache", &tc_range, sizeof(tc_range));
	}

	um_dt_u32(&w, 2);       /* /efi */
	um_dt_u32(&w, 1);
	um_dt_str(&w, "name", "efi");
	um_dt_str(&w, "firmware-abi", "EFI64");
	um_dt_u32(&w, 2);       /* /efi/platform */
	um_dt_u32(&w, 0);
	um_dt_str(&w, "name", "platform");
	um_dt_prop(&w, "system-id", id->system_id, 16);

	if (display) {
		um_dt_u32(&w, 1);       /* /arm-io */
		um_dt_u32(&w, 1);
		um_dt_str(&w, "name", "arm-io");
		um_dt_u32(&w, 2);       /* /arm-io/disp0 */
		um_dt_u32(&w, 0);
		um_dt_str(&w, "name", "disp0");
		um_dt_str(&w, "device_type", "display-subsystem");
	}
	return w.off;
}


/* vCPUs for the platform expert (um_platform.cpp): the host's count, capped at MAX_CPUS (64) */
uint32_t um_platform_ncpus(void);

uint32_t
um_platform_ncpus(void)
{
	uint32_t n = um_nslots;       /* shape B: all slots are registered (um_slot.c); off: um_bi.ncpus */

	if (n == 0) {
		n = 1;
	}
	return n > 64 ? 64 : n;
}

/* CPUs the platform expert starts (ml_set_max_cpus): the vCPUs; slots beyond them stay registered, not started */
uint32_t um_platform_start_cpus(void);

uint32_t
um_platform_start_cpus(void)
{
	return um_ncpus == 0 ? 1 : (um_ncpus > 64 ? 64 : um_ncpus);
}

/* RTC for the platform expert (um_platform.cpp getUTCTimeOfDay) */
uint64_t um_platform_wall_ns(void);

uint64_t
um_platform_wall_ns(void)
{
	return um_ops->wall_ns();
}

/*
 * Platform halt / restart, from UMPlatformExpert::haltRestart (PEHaltRestart after IOKit's shutdown
 * sequence, e.g. reboot(2) -> host_reboot -> halt_all_cpus). The host process is the machine: halt
 * exits it with status 0; restart exits with UM_EXIT_RESTART so a supervisor can re-launch it (there
 * is no in-process reset). Never returns.
 */
#define UM_EXIT_RESTART 0x52 /* 'R' */
void um_platform_halt_restart(int restart) __attribute__((noreturn));

void
um_platform_halt_restart(int restart)
{
	int32_t status = restart ? UM_EXIT_RESTART : 0;

	printf("xnu-um: platform %s, host exit %d\n", restart ? "restart" : "halt", status);
	um_ops->host_exit(status);
}
