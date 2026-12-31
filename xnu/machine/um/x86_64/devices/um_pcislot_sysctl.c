/*
 * xnu-um x86_64: machdep.um.pcislot, the PCI slot's counters (um_pcislot.c). Test builds (XNU_UM_TESTS=1)
 * also have machdep.um.pcitest below, helpers for the memory BAR in fast mode (um_pcitest.cpp).
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * UM-COMPONENT: bsd
 *
 *   machdep.um.pcislot  (read) "on W windows N hits N reads N writes N decode_refused N check_refused N dead N
 *                       hostop_failed N user_refused N copyio_refused N max_wait_ns N irq_polls N" (max_wait_ns: the
 *                       longest pci_mmio, turn and answer together; the host's limit is not repeated here)
 */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/sysctl.h>
#include <stdbool.h>
#if XNU_UM_TESTS
#include <kern/task.h>
#include <pexpert/pexpert.h>
#endif

int um_pcislot_snapshot(char *buf, int len);

SYSCTL_DECL(_machdep_um);

static int
um_sysctl_pcislot SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	char buf[512];
	int n = um_pcislot_snapshot(buf, (int)sizeof(buf));

	return SYSCTL_OUT(req, buf, (n > 0 && n < (int)sizeof(buf) ? (size_t)n : sizeof(buf) - 1) + 1);
}
SYSCTL_PROC(_machdep_um, OID_AUTO, pcislot, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
    0, 0, um_sysctl_pcislot, "A", "the PCI slot's register-window counters");

#if XNU_UM_TESTS
/*
 * machdep.um.pcitest, test builds only (boot-arg um_pcitest=1, else EPERM; writing needs root): write one quad,
 * the op, and read one quad, its result, in the same call.
 *   1                     read BAR0's magic (offset 0) and version (4) from this thread through the register path:
 *                         result version << 32 | magic; one console line
 *   2 | n << 8 | k << 16  map n (1..16) pages of the memory BAR from its page k into the caller, read-write, no X:
 *                         result the address (printed nowhere); fast mode with the host's IPMEM only (else ENODEV)
 *   3                     has the slot gone (um_pcimem_gone): 0 or 1
 *   4                     release every mapping op 2 made (16 at most at a time, ENOSPC beyond)
 * ENODEV without a slot.
 */
int um_pcitest_bar0(uint64_t pa, uint32_t *magic, uint32_t *ver);
int um_pcitest_map(task_t task, uint64_t pa, uint64_t len, uint64_t *uva);
void um_pcitest_release(void);
uint64_t um_pcislot_bar_pa(uint32_t slot, uint32_t bar);
bool um_pcimem_gone(void);
extern bool um_pcislot_on, um_pcimem_ip;
extern uint64_t um_pcimem_base, um_pcimem_size;

static int
um_sysctl_pcitest SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	uint32_t on = 0, magic = 0, ver = 0;
	uint64_t op = 0, res = 0, pa;
	int err;

	if (!PE_parse_boot_argn("um_pcitest", &on, sizeof(on)) || on != 1) {
		return EPERM;
	}
	if (req->newptr == USER_ADDR_NULL || req->oldptr == USER_ADDR_NULL) {
		return EINVAL;
	}
	if ((err = SYSCTL_IN(req, &op, sizeof(op))) != 0) {
		return err;
	}
	if (!__atomic_load_n(&um_pcislot_on, __ATOMIC_ACQUIRE)) {
		return ENODEV;
	}
	switch (op & 0xff) {
	case 1:
		if ((pa = um_pcislot_bar_pa(0, 0)) == 0) {
			return ENODEV;
		}
		if ((err = um_pcitest_bar0(pa, &magic, &ver)) != 0) {
			return err;
		}
		printf("xnu-um pcitest: bar0 magic 0x%08x version %u\n", magic, ver);
		res = (uint64_t)ver << 32 | magic;
		break;
	case 2: {
		const uint64_t n = (op >> 8) & 0xff, k = (op >> 16) & 0xffffffffull, pages = um_pcimem_size >> PAGE_SHIFT;
		if (!um_pcimem_ip || pages == 0) {
			return ENODEV;
		}
		if (n == 0 || n > 16 || k >= pages || n > pages - k) {
			return EINVAL;
		}
		if ((err = um_pcitest_map(current_task(), um_pcimem_base + (k << PAGE_SHIFT), n << PAGE_SHIFT, &res)) != 0) {
			return err;
		}
		break;
	}
	case 3:
		if (!um_pcimem_ip) {
			return ENODEV;
		}
		res = um_pcimem_gone() ? 1 : 0;
		break;
	case 4:
		um_pcitest_release();
		break;
	default:
		return EINVAL;
	}
	return SYSCTL_OUT(req, &res, sizeof(res));
}
SYSCTL_PROC(_machdep_um, OID_AUTO, pcitest, CTLTYPE_QUAD | CTLFLAG_RW | CTLFLAG_LOCKED,
    0, 0, um_sysctl_pcitest, "Q", "test builds: fast-mode memory BAR test helpers (boot-arg um_pcitest=1)");
#endif /* XNU_UM_TESTS */
