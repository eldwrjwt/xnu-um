/*
 * Unit test: hostops table size rules, appended ops optional on both sides (core/opsize.c).
 *   - old kernel, new host: the kernel knows only the prefix before the appended ops; it accepts the larger table
 *     and the prefix is the same.
 *   - new kernel, old host: a table cut to that prefix (XNU_UM_HOSTOPS_SIZE) reads every appended op as absent,
 *     the way the kernel's um_hostop_sz(field) does.
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#include "runtime_int.h"
#include <stddef.h>
#include <stdio.h>
#include <string.h>

static int g_checks, g_fail;
#define CHECK(c, ...) do { g_checks++; if (!(c)) { g_fail++; printf("FAIL %s:%d: ", __FILE__, __LINE__); \
	printf(__VA_ARGS__); printf("\n"); } } while (0)

static int64_t UM_HCALL f_share(const uint8_t key[32], uint64_t size, uint64_t *pa) { (void)key; (void)size; (void)pa; return 0; }
static int64_t UM_HCALL f_commit(const uint8_t key[32], uint64_t w, uint64_t size, uint64_t *pa) { (void)key; (void)w; (void)size; (void)pa; return 0; }
static uint64_t UM_HCALL f_now(void) { return 42; }

/* the kernel-side minimum check of a kernel built before the appended ops (its sizeof = the prefix) */
static int old_kernel_accepts(const struct um_hostops *o, uint32_t old_sizeof) { return o->size >= old_sizeof; }

int main(void)
{
	struct um_hostops ops;
	memset(&ops, 0, sizeof(ops));
	ops.version = UM_HOSTOPS_VERSION;
	ops.size = sizeof(ops);
	ops.now_ns = f_now;
	const uint32_t min = um_hostops_min_size();
	CHECK(min <= sizeof(ops) && !(min & 7), "minimum %u is a slot boundary within the table (%zu)", min, sizeof(ops));
#ifdef UM_HOSTOPS_SLIDE_SHARE
	CHECK(min == offsetof(struct um_hostops, slide_share), "minimum = first appended op (slide_share)");
	ops.slide_share = f_share;
	ops.slide_share_commit = f_commit;
	const size_t o_share = offsetof(struct um_hostops, slide_share), o_commit = offsetof(struct um_hostops, slide_share_commit);

	/* new host, new kernel: present */
	CHECK(um_hostop_present(&ops, o_share) && um_hostop_present(&ops, o_commit), "full table: appended ops present");

	/* old kernel, new host: accepted, and the prefix it reads is unchanged */
	struct um_hostops full = ops;
	CHECK(old_kernel_accepts(&full, min), "old kernel (sizeof %u) accepts the full table (size %u)", min, full.size);
	CHECK(!memcmp(&full, &ops, min), "prefix identical");

	/* new kernel, old host: cut to the prefix */
	struct um_hostops cut = ops;
	char want[32];
	snprintf(want, sizeof(want), "%u", min);
	CHECK(um_hostops_trim(&cut, want) == 1 && cut.size == min, "trim to %u", min);
	CHECK(!um_hostop_present(&cut, o_share) && !um_hostop_present(&cut, o_commit), "cut table: appended ops absent");
	CHECK(!cut.slide_share && !cut.slide_share_commit, "slots past the cut are cleared");
	CHECK(um_hostop_present(&cut, offsetof(struct um_hostops, now_ns)) && cut.now_ns == ops.now_ns,
	      "ops before the cut stay");
	CHECK(old_kernel_accepts(&cut, min), "an old kernel also accepts the cut table");

	/* a slot that straddles size counts as absent; NULL counts as absent */
	struct um_hostops odd = ops;
	odd.size = (uint32_t)(o_share + 4);
	CHECK(!um_hostop_present(&odd, o_share), "slot straddling size: absent");
	struct um_hostops nul = ops;
	nul.slide_share = NULL;
	CHECK(!um_hostop_present(&nul, o_share) && um_hostop_present(&nul, o_commit), "NULL slot: absent");
#endif
	/* refused cuts leave the table alone */
	struct um_hostops t = ops;
	char big[32], small[32], unal[32];
	snprintf(big, sizeof(big), "%zu", sizeof(ops) + 8);
	snprintf(small, sizeof(small), "%u", min - 8);
	snprintf(unal, sizeof(unal), "%u", min + 4);
	CHECK(um_hostops_trim(&t, big) == -1 && um_hostops_trim(&t, small) == -1 && um_hostops_trim(&t, unal) == -1 &&
	      um_hostops_trim(&t, "12x") == -1 && !memcmp(&t, &ops, sizeof(ops)), "bad sizes refused, table unchanged");
	CHECK(um_hostops_trim(&t, NULL) == 0 && um_hostops_trim(&t, "") == 0, "unset: no change");
#ifdef UM_HOSTOPS_NATIVE
	/* header diff: three ops appended right after hfs_fsync2, table ends with them; boot_ext keeps its
	   layout (nat_base/nat_size taken from reserved[], 8 -> 6, tunables at the same offset). */
	const size_t o_fs2 = offsetof(struct um_hostops, hfs_fsync2);
	CHECK(offsetof(struct um_hostops, nat_alloc) == o_fs2 + 8 && offsetof(struct um_hostops, nat_free) == o_fs2 + 16 &&
	      offsetof(struct um_hostops, nat_mincore) == o_fs2 + 24 &&
	      sizeof(struct um_hostops) >= offsetof(struct um_hostops, nat_mincore) + 8, "nat ops appended after hfs_fsync2");
	/* later appends, in order, each right after the previous one; the table ends with the newest */
	size_t o_last = offsetof(struct um_hostops, nat_mincore);
	CHECK(offsetof(struct um_hostops, as_batch2) == o_last + 8, "as_batch2 appended after nat_mincore");
	o_last = offsetof(struct um_hostops, as_batch2);
#ifdef UM_HOSTOPS_CPU_WAKE
	CHECK(offsetof(struct um_hostops, cpu_wake) == o_last + 8, "cpu_wake appended after as_batch2");
	o_last = offsetof(struct um_hostops, cpu_wake);
#endif
#ifdef UM_HOSTOPS_LOCK_PARK
	CHECK(offsetof(struct um_hostops, lock_park) == o_last + 8, "lock_park appended after cpu_wake");
	o_last = offsetof(struct um_hostops, lock_park);
#endif
#ifdef UM_HOSTOPS_NAT_RESIDENT
	CHECK(offsetof(struct um_hostops, nat_resident) == o_last + 8, "nat_resident appended after lock_park");
	o_last = offsetof(struct um_hostops, nat_resident);
#endif
#ifdef UM_HOSTOPS_NAT_SWAP
	CHECK(offsetof(struct um_hostops, nat_swap_state) == o_last + 8, "nat_swap_state appended after nat_resident");
	o_last = offsetof(struct um_hostops, nat_swap_state);
#endif
#ifdef UM_HOSTOPS_PCI_SLOT
	CHECK(offsetof(struct um_hostops, pci_slot_info) == o_last + 8 && offsetof(struct um_hostops, pci_mmio) == o_last + 16 &&
	      offsetof(struct um_hostops, pci_msi_take) == o_last + 24, "pci ops appended after nat_swap_state");
	o_last = offsetof(struct um_hostops, pci_msi_take);
#endif
#ifdef UM_HOSTOPS_TEXT_COPY
	CHECK(offsetof(struct um_hostops, text_copy) == o_last + 8 && offsetof(struct um_hostops, text_sites) == o_last + 16,
	      "text_copy and text_sites (arm64) appended after pci_msi_take");
	o_last = offsetof(struct um_hostops, text_sites);
#endif
#ifdef UM_HOSTOPS_KFAULT_REGS
	/* in the last reserved slot, right before the first appended op; the table does not grow for it */
	CHECK(offsetof(struct um_hostops, set_kfault_entry_regs) == offsetof(struct um_hostops, hfs_readdirplus) + 8,
	      "set_kfault_entry_regs in the former reserved slot after hfs_readdirplus");
#endif
	CHECK(sizeof(struct um_hostops) == o_last + 8, "the table ends with the newest op");
	CHECK(offsetof(struct um_boot_ext, nat_base) == offsetof(struct um_boot_ext, gpu_size) + 8 &&
	      offsetof(struct um_boot_ext, reserved) == offsetof(struct um_boot_ext, nat_size) + 8 &&
	      offsetof(struct um_boot_ext, tunables) == offsetof(struct um_boot_ext, gpu_size) + 8 + 8 * 8,
	      "boot_ext layout unchanged (nat fields from reserved[])");
	CHECK((UM_BOOTEXT_HAVE_NATIVE & UM_BOOTEXT_HAVE_GPU) == 0, "boot_ext flag bits distinct");
#endif
#ifdef UM_HOSTOPS_SLOTS
	/* shape B: slot fields appended after the 1152-byte base; um_slot_ops is size + reserved + 3 pointers */
	CHECK(UM_BOOTEXT_BASE_SIZE == 1152 && offsetof(struct um_boot_ext, nslots) == 1152 &&
	      offsetof(struct um_boot_ext, allow_cpus) == 1156 && offsetof(struct um_boot_ext, slot_ops) == 1160 &&
	      UM_BOOTEXT_SLOTS_SIZE == 1168 && sizeof(struct um_boot_ext) == 1168, "boot_ext slot fields appended");
	CHECK(offsetof(struct um_slot_ops, slot_claim) == 8 && offsetof(struct um_slot_ops, slot_release) == 16 &&
	      offsetof(struct um_slot_ops, set_slot_entry) == 24 && sizeof(struct um_slot_ops) == 32, "um_slot_ops layout");
#endif
	/* the shape D ops sit at the fixed UM_HOSTOPS_D_OFF, past every base slot, and a table without the D area
	   (size = sizeof(struct um_hostops)) covers none of them */
	CHECK(offsetof(struct um_hostops_x, d) == UM_HOSTOPS_D_OFF && sizeof(struct um_hostops) <= UM_HOSTOPS_D_OFF &&
	      !UM_HOSTOPS_D_COVERS(sizeof(struct um_hostops), uevq_open) &&
	      UM_HOSTOPS_D_COVERS(sizeof(struct um_hostops_x), uthread_set_nice), "shape D ops at the fixed offset");
	printf("test-opsize: %d checks, %d failures\n", g_checks, g_fail);
	return g_fail != 0;
}
