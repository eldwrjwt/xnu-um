/*
 * xnu-um: the generic PCI slot's kernel half (x86_64/devices/um_pcislot.c).
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 *
 * The host's slot (hostops pci_slot_info / pci_mmio / pci_msi_take) is a device process over a socket. Its register
 * BARs (UM_PCI_BAR_TRAP) are windows of device pa with no host page: a kernel load or store there faults, and
 * um_kfault_entry_regs hands it here. Nothing here runs while um_pcislot_on is false (no slot, or a host without
 * set_kfault_entry_regs): an empty slot changes no fault path.
 *
 * BAR placement (fixed for the boot, the bridge kext reports these and refuses moves): the TRAP BARs in BAR order
 * from mem32_base, each aligned to its size; the MEMORY BAR at memfd_pa. Windows are never removed once published.
 */
#ifndef _UM_PCISLOT_H_
#define _UM_PCISLOT_H_

#include <sys/cdefs.h>
#include <stdint.h>
#include <stdbool.h>
#include <um/hostops.h>

__BEGIN_DECLS

/* set once at boot (release, after the window table); read plainly as the gate, with acquire inside */
extern bool um_pcislot_on;

/* um_start.c, after it registered um_kfault_entry_regs: read slot 0, place its BARs, publish the windows */
void um_pcislot_init(void);

/*
 * The fault hook (um_kfault_entry_regs, after the kernel-address check, before every other step).
 * -1: the pa lies in no register window: the normal fault path, regs untouched.
 *  0: decoded, every check passed, the access done (a dead slot's all-ones included): regs written, pc moved.
 *  1: inside a window but refused (decode or check) or the hostop failed: reported here; the caller fails the fault
 *     (um_kfault_fail), regs untouched. Never vm_fault: a device mapping "succeeds" there and the access loops.
 */
int um_pcislot_kfault(uint32_t cpu, uint64_t addr, uint32_t access, struct um_uregs *regs);

/*
 * User side: true when va in pmap maps a register window page. The user fault path answers it with
 * EXC_BAD_ACCESS (cio = false), um_copyio with EFAULT (cio = true); both counted. Call only when um_pcislot_on.
 */
struct pmap;
bool um_pcislot_user_hit(struct pmap *pmap, uint64_t va, bool cio);

/*
 * BAR2 in fast mode (um_pcislot.c): true when va in pmap maps a memory-BAR page and the access executes (exec) or the
 * slot is gone; the user fault path answers it with EXC_BAD_ACCESS. False unless the memory BAR is offered in fast
 * mode. um_pcimem_gone: the slot has gone (sticky; never blocks). Call only when um_pcislot_on.
 */
bool um_pcimem_user_hit(struct pmap *pmap, uint64_t va, bool exec);
bool um_pcimem_gone(void);

/* the bridge kext's view: pa of BAR bar of slot (0 = no such BAR), the slot's info (NULL = no slot) */
uint64_t um_pcislot_bar_pa(uint32_t slot, uint32_t bar);
const struct um_pci_slot_info *um_pcislot_info(uint32_t slot);

/* machdep.um.pcislot (um_pcislot_sysctl.c) */
int um_pcislot_snapshot(char *buf, int len);

__END_DECLS

#endif /* _UM_PCISLOT_H_ */
