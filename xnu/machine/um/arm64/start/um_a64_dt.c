/*
 * xnu-um arm64: the flattened device tree and boot_args an arm64 booter (iBoot / the AVP firmware) would pass.
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * UM-COMPONENT: osfmk
 *
 * Device tree (pexpert/device_tree.h format), reduced to what the arm64 boot path reads:
 *   /              name "device-tree", compatible "xnu-um", model, target-type
 *   /chosen        random-seed (early_random), dram-base / dram-size (arm_init: gDramBase / gDramSize)
 *   /arm-io        name, device_type, ranges: a SoC base (UM_A64_SOC_PHYS) with no devices under it, as
 *                  pe_identify_machine() reads the clock frequencies only when a SoC exists
 *   /cpus/cpuN     name, device_type "cpu", reg N (= MPIDR_EL1 Aff0 of vCPU N, um_a64_sysreg.c), state "running"
 *                  for vCPU 0 and "waiting" for the others (ml_parse_cpu_topology), timebase-frequency =
 *                  CNTFRQ_EL0 (pe_identify_machine: the counter mach_absolute_time reads)
 * boot_args: RAM is um_bi's [phys_base, +phys_size), mapped in full at um_bi.physmap (virtBase); the command
 * line is the host's boot-args string.
 */
#include "um_a64.h"
#include <kern/assert.h>
#include <pexpert/arm64/boot.h>
#include <pexpert/pexpert.h>
#include <kern/misc_protos.h>
#include <string.h>
#include "um_private.h"

#define UM_A64_SOC_PHYS 0x200000000ull     /* outside RAM (checked below), never mapped */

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

static void
um_dt_str(struct um_dt_w *w, const char *name, const char *val)
{
	um_dt_prop(w, name, val, (uint32_t)strlen(val) + 1);
}

static void
um_dt_u64(struct um_dt_w *w, const char *name, uint64_t v)
{
	um_dt_prop(w, name, &v, 8);
}

/*
 * Seed: RNDR when the CPU has FEAT_RNG (EL0-readable), mixed with the counter and the host clocks; without
 * FEAT_RNG the clocks alone (boot-time entropy only, as on x86_64 without RDSEED).
 */
static uint64_t
um_a64_random64(void)
{
	uint64_t x = 0, isar0;

	__asm__ volatile ("mrs %0, ID_AA64ISAR0_EL1" : "=r" (isar0));
	if (((isar0 >> 60) & 0xf) >= 1) {
		uint64_t nzcv;
		for (int i = 0; i < 64; i++) {
			__asm__ volatile ("mrs %0, S3_3_C2_C4_0\n\tmrs %1, NZCV" : "=r" (x), "=r" (nzcv));
			if (!(nzcv & (1ull << 30))) {        /* Z clear: valid */
				break;
			}
		}
	}
	x ^= um_a64_cntvct() * 0x9e3779b97f4a7c15ull;
	x ^= um_ops->now_ns() * 0xc2b2ae3d27d4eb4full;
	x ^= um_ops->wall_ns() * 0x165667b19e3779f9ull;
	return x;
}

uint32_t
um_a64_build_device_tree(uint8_t *buf, uint32_t cap, uint64_t tc_pa, uint64_t tc_len)
{
	struct um_dt_w w = { .buf = buf, .cap = cap, .off = 0 };
	static const char compat[] = "xnu-um";
	uint64_t seed[8];
	uint64_t freq = um_a64_cntfrq();
	char name[16];
	/* child base, parent (SoC) base, size: pe_arm_get_soc_base_phys() returns ranges[1], which must be non-zero
	   (pe_identify_machine and serial_init return early without a SoC); no RAM or device lives there */
	static const uint64_t arm_io_ranges[3] = { 0, UM_A64_SOC_PHYS, 0x10000000 };

	if (UM_A64_SOC_PHYS + arm_io_ranges[2] > um_bi.phys_base && UM_A64_SOC_PHYS < um_bi.phys_base + um_bi.phys_size) {
		um_fatal("xnu-um: arm64: the /arm-io SoC window overlaps guest RAM");
	}
	for (unsigned i = 0; i < 8; i++) {
		seed[i] = um_a64_random64();
	}

	um_dt_u32(&w, 4);       /* root: name, compatible, model, target-type */
	um_dt_u32(&w, 3);       /* chosen, arm-io, cpus */
	um_dt_str(&w, "name", "device-tree");
	um_dt_prop(&w, "compatible", compat, sizeof(compat));
	um_dt_str(&w, "model", "xnu-um,arm64");
	um_dt_str(&w, "target-type", "xnu-um");

	um_dt_u32(&w, 4);       /* /chosen */
	um_dt_u32(&w, tc_len != 0 ? 1u : 0u);
	um_dt_str(&w, "name", "chosen");
	um_dt_prop(&w, "random-seed", seed, sizeof(seed));
	bzero(seed, sizeof(seed));
	um_dt_u64(&w, "dram-base", um_bi.phys_base);
	um_dt_u64(&w, "dram-size", um_bi.phys_size);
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

	um_dt_u32(&w, 3);       /* /arm-io: no children (no MMIO devices) */
	um_dt_u32(&w, 0);
	um_dt_str(&w, "name", "arm-io");
	um_dt_str(&w, "device_type", "xnu-um-io");
	um_dt_prop(&w, "ranges", arm_io_ranges, sizeof(arm_io_ranges));

	um_dt_u32(&w, 1);       /* /cpus */
	um_dt_u32(&w, um_ncpus);
	um_dt_str(&w, "name", "cpus");
	for (uint32_t i = 0; i < um_ncpus; i++) {
		uint32_t reg = i;

		um_dt_u32(&w, 5);
		um_dt_u32(&w, 0);
		snprintf(name, sizeof(name), "cpu%u", i);
		um_dt_str(&w, "name", name);
		um_dt_str(&w, "device_type", "cpu");
		um_dt_prop(&w, "reg", &reg, 4);
		um_dt_str(&w, "state", i == 0 ? "running" : "waiting");
		if (freq <= UINT32_MAX) {
			uint32_t f32 = (uint32_t)freq;
			um_dt_prop(&w, "timebase-frequency", &f32, 4);
		} else {
			um_dt_u64(&w, "timebase-frequency", freq);
		}
	}
	return w.off;
}

void
um_a64_build_boot_args(boot_args *a, void *dt, uint32_t dt_len)
{
	bzero(a, sizeof(*a));
	a->Revision = kBootArgsRevision2;
	a->Version = kBootArgsVersion2;
	a->virtBase = (uint64_t)(uintptr_t)um_bi.physmap;
	a->physBase = um_bi.phys_base;
	a->memSize = um_bi.phys_size;
	a->memSizeActual = um_bi.phys_size;
	a->topOfKernelData = um_bi.phys_free;
	a->deviceTreeP = dt;
	a->deviceTreeLength = dt_len;
	if (um_bi.boot_args != NULL) {
		strlcpy(a->CommandLine, um_bi.boot_args, sizeof(a->CommandLine));
	}
}
