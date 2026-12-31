/*
 * xnu-um: give user-mode SIDT the CPU number XNU encodes in the IDT limit.
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * UM-COMPONENT: osfmk
 *
 * XNU loads each CPU's IDT with limit 0x1000 + cpu_number (i386/mp_desc.c cpu_desc_load), and macOS
 * userland reads the CPU number with an inline "sidt; and $0xfff" (_os_cpu_number in libplatform's
 * os/tsd.h: libdispatch, libmalloc, libpthread's pthread_cpu_number_np). Under xnu-um user code runs
 * natively on the host, so SIDT returns the Linux host IDTR: limit 0xfff on every CPU, so CPU 4095.
 * (A host with UMIP returns limit 0, so CPU 0.) libdispatch's continuation allocator indexes its
 * per-CPU magazines with that number without a bounds check (heap[cpu], sized for hw.logicalcpu), so
 * every daemon that used it faulted on an address 4095 * 8 MiB past its heap.
 *
 * SIDT cannot be made to trap on a host without UMIP, so the instruction is rewritten when its page is
 * entered executable into a user pmap: ModRM.reg 1 (SIDT) becomes 3 (LIDT, same length and operand),
 * which raises #GP in ring 3. The #GP handler (user_trap) then emulates SIDT with XNU's values.
 * Only the inline _os_cpu_number shape is rewritten: "0f 01 /1" with a memory operand followed within
 * 16 bytes by the 0xfff mask immediate "ff 0f 00 00". Scanning the macOS 26.6 x86_64 shared cache with
 * this rule finds 5 sites (libsystem_malloc 1, libdispatch 3, libsystem_pthread 1) and none of the
 * byte-pattern false positives a bare "0f 01 /1" match gives (30017 of those).
 *
 * The page is rewritten after vm_fault() has validated its code-signing hash (the page is already
 * cs_validated when it reaches pmap_enter), and only the in-memory copy changes: a page re-read from
 * the file is validated against the original bytes again and rewritten again. A page of the DAX window
 * (um_dax.c) is decided on when it is filled: rewritten in a RAM copy if its signature check passed, else
 * left as the file has it, and never here. Boot-arg um_sidt=0 turns the rewrite off.
 *
 * What stays: a chance match in a page that passed the check and is not code is still changed, and x86_64 code
 * without a passed check in a window page reads the host's CPU number (machdep.um.dax_sidt_left_code counts it).
 * A pattern that crosses a page end is not found.
 *
 * Modes (P-S6, coordinator round 11): um_sidt=2 (default) rewrites the site to "ANDL $0, m" (no trap; every
 * thread reads CPU 0, which libdispatch/libmalloc only use as a hint); um_sidt=1 rewrites SIDT to LIDT and
 * emulates the #GP with the real CPU number (about 20k traps a second while booting, about 30% of both vCPUs).
 */
#include <string.h>
#include <mach/mach_types.h>
#include <kern/startup.h>
#include <kern/thread.h>
#include <kern/misc_protos.h>
#include <i386/cpu_number.h>
#include <i386/thread.h>
#include <vm/pmap.h>
#include <libkern/OSAtomic.h>
#include <kern/sched_prim.h>
#include <vm/vm_map_xnu.h>
#include <vm/vm_fault.h>
#include <i386/machine_routines.h>


static TUNABLE(uint32_t, um_sidt_rewrite, "um_sidt", 2);
uint64_t um_sidt_stat_rewritten, um_sidt_stat_emulated, um_sidt_stat_nomatch, um_sidt_stat_storefault;

/* um_sidt_emulate() results; um_w_trap.c repeats these */
#define UM_SIDT_NOTSITE    0
#define UM_SIDT_HANDLED    1
#define UM_SIDT_STOREFAULT 2

#define UM_SIDT_WINDOW 16

/* Length of the ModRM-encoded operand (ModRM, SIB, displacement), or 0 for a register operand. */
static unsigned
um_sidt_modrm_len(const uint8_t *p, size_t avail)
{
	unsigned mod, rm, len = 1;

	if (avail < 1) {
		return 0;
	}
	mod = p[0] >> 6;
	rm = p[0] & 7;
	if (mod == 3) {
		return 0;
	}
	if (rm == 4) {
		if (avail < 2) {
			return 0;
		}
		len++;
		if (mod == 0 && (p[1] & 7) == 5) {
			len += 4;
		}
	} else if (mod == 0 && rm == 5) {
		len += 4;                       /* rip-relative */
	}
	if (mod == 1) {
		len += 1;
	} else if (mod == 2) {
		len += 4;
	}
	return len <= avail ? len : 0;
}

/* p points at 0f 01; "reg" is the ModRM.reg value to match (1: SIDT before the rewrite, 3: after). */
static bool
um_sidt_site(const uint8_t *p, size_t avail, unsigned reg)
{
	unsigned olen;

	if (avail < 3 || p[0] != 0x0f || p[1] != 0x01 || ((p[2] >> 3) & 7) != reg) {
		return false;
	}
	olen = um_sidt_modrm_len(p + 2, avail - 2);
	if (olen == 0) {
		return false;
	}
	for (size_t i = 2 + olen; i + 4 <= avail && i < 2 + olen + UM_SIDT_WINDOW; i++) {
		if (p[i] == 0xff && p[i + 1] == 0x0f && p[i + 2] == 0x00 && p[i + 3] == 0x00) {
			return true;
		}
	}
	return false;
}

/* P-S4 (um_dax.c): does the page hold a site to rewrite? (window pages are read-only, so they get a RAM copy) */
bool um_sidt_page_has_site(const uint8_t *pg);
bool
um_sidt_page_has_site(const uint8_t *pg)
{
	if (!um_sidt_rewrite) {
		return false;
	}
	for (size_t i = 0; i + 3 <= PAGE_SIZE; i++) {
		if (__probable(pg[i] != 0x0f || pg[i + 1] != 0x01)) {
			continue;
		}
		if (um_sidt_site(pg + i, PAGE_SIZE - i, 1)) {
			return true;
		}
	}
	return false;
}

/* Called by pmap_enter_options (with the page's physmap address) for a page, not of the DAX window, entered executable into a user pmap. */
void
um_sidt_rewrite_page(uint8_t *pg)
{
	if (!um_sidt_rewrite) {
		return;
	}
	for (size_t i = 0; i + 3 <= PAGE_SIZE; i++) {
		if (__probable(pg[i] != 0x0f || pg[i + 1] != 0x01)) {
			continue;
		}
		if (um_sidt_site(pg + i, PAGE_SIZE - i, 1)) {
			if (um_sidt_rewrite == 2) {
				/*
				 * um_sidt=2: no trap at all. "0f 01 /1 m" (SIDT m) becomes "83 /4 m 00" (ANDL $0, m32): same
				 * ModRM/SIB/displacement, one opcode byte less, one imm8 byte more, so the length is unchanged.
				 * The limit the site then reads is 0: every thread reports CPU 0, which is in range for
				 * every per-CPU table (libdispatch, libmalloc), at the price of sharing CPU 0's slot.
				 * The #GP round trip of mode 1 costs about 30 us and runs ~20k times a second while booting.
				 */
				pg[i] = 0x83;
				pg[i + 1] = (uint8_t)((pg[i + 2] & 0xc7) | (4 << 3));
				unsigned olen = um_sidt_modrm_len(pg + i + 2, PAGE_SIZE - i - 2);
				memmove(pg + i + 2, pg + i + 3, olen - 1);
				pg[i + 1 + olen] = 0x00;
			} else {
				pg[i + 2] |= (3 << 3);  /* SIDT /1 -> LIDT /3 */
			}
			os_atomic_inc(&um_sidt_stat_rewritten, relaxed);
		}
	}
}

static uint64_t
um_sidt_reg(x86_saved_state64_t *ss, unsigned r)
{
	switch (r) {
	case 0: return ss->rax;
	case 1: return ss->rcx;
	case 2: return ss->rdx;
	case 3: return ss->rbx;
	case 4: return ss->isf.rsp;
	case 5: return ss->rbp;
	case 6: return ss->rsi;
	case 7: return ss->rdi;
	case 8: return ss->r8;
	case 9: return ss->r9;
	case 10: return ss->r10;
	case 11: return ss->r11;
	case 12: return ss->r12;
	case 13: return ss->r13;
	case 14: return ss->r14;
	default: return ss->r15;
	}
}

/*
 * user_trap T_GENERAL_PROTECTION: if the faulting instruction is a rewritten SIDT, store what XNU's
 * IDTR holds for this CPU and step over it. Returns UM_SIDT_HANDLED when done, UM_SIDT_NOTSITE for
 * any other #GP, and UM_SIDT_STOREFAULT (*fault_ea = the operand address) when the store fails: a
 * real SIDT would have raised a page fault there, so the caller raises what an unresolvable user page
 * fault raises (EXC_BAD_ACCESS, KERN_INVALID_ADDRESS, address). The common case is a thread of an
 * exiting task (seen at shutdown: the map is already torn down while the thread still had user code
 * to run); a thread already marked for termination just goes back and terminates at its AST.
 */
int
um_sidt_emulate(x86_saved_state64_t *ss, uint64_t *fault_ea)
{
	uint8_t b[2 + 1 + 1 + 4 + UM_SIDT_WINDOW + 4];
	unsigned rex = 0, off = 0, olen, mod, rm, len;
	uint64_t rip = ss->isf.rip, ea;
	struct __attribute__((packed)) {
		uint16_t limit;
		uint64_t base;
	} idtr;

	if (copyin(rip, b, sizeof(b)) != 0) {
		/* the window may run off the end of the mapping: retry with just the instruction */
		bzero(b, sizeof(b));
		if (copyin(rip, b, 9) != 0) {
			return UM_SIDT_NOTSITE;
		}
	}
	if ((b[0] & 0xf0) == 0x40) {
		rex = b[0];
		off = 1;
	}
	if (!um_sidt_site(b + off, sizeof(b) - off, 3)) {
		if (b[off] == 0x0f && b[off + 1] == 0x01 && os_atomic_inc(&um_sidt_stat_nomatch, relaxed) <= 4) {
			printf("xnu-um sidt: #GP at 0x%llx on 0f 01 %02x %02x %02x %02x %02x %02x: not a rewritten site\n",
			    rip, b[off + 2], b[off + 3], b[off + 4], b[off + 5], b[off + 6], b[off + 7]);
		}
		return UM_SIDT_NOTSITE;
	}
	olen = um_sidt_modrm_len(b + off + 2, sizeof(b) - off - 2);
	len = off + 2 + olen;
	mod = b[off + 2] >> 6;
	rm = b[off + 2] & 7;

	const uint8_t *d = b + off + 3;
	if (rm == 4) {
		uint8_t sib = *d++;
		unsigned base = (sib & 7) | ((rex & 1) << 3);
		unsigned index = ((sib >> 3) & 7) | ((rex & 2) << 2);

		ea = (mod == 0 && (sib & 7) == 5) ? 0 : um_sidt_reg(ss, base);
		if (index != 4) {
			ea += um_sidt_reg(ss, index) << (sib >> 6);
		}
		if (mod == 0 && (sib & 7) == 5) {
			ea += (uint64_t)(int64_t)*(const int32_t *)(const void *)d;
		}
	} else if (mod == 0 && rm == 5) {
		ea = rip + len;
	} else {
		ea = um_sidt_reg(ss, rm | ((rex & 1) << 3));
	}
	if (mod == 1) {
		ea += (uint64_t)(int64_t)*(const int8_t *)d;
	} else if (mod == 2 || (mod == 0 && rm == 5)) {
		ea += (uint64_t)(int64_t)*(const int32_t *)(const void *)d;
	}

	idtr.limit = (uint16_t)(0x1000 + cpu_number());     /* cpu_desc_load() */
	idtr.base = 0;                                      /* no kernel address is handed out */
	if (copyout(&idtr, ea, sizeof(idtr)) != 0) {
		os_atomic_inc(&um_sidt_stat_storefault, relaxed);
		if (!current_thread()->active) {
			return UM_SIDT_HANDLED;     /* terminating: the AST on the way out ends it; rip unchanged */
		}
		*fault_ea = ea;
		return UM_SIDT_STOREFAULT;
	}
	ss->isf.rip = rip + len;
	os_atomic_inc(&um_sidt_stat_emulated, relaxed);
	return UM_SIDT_HANDLED;
}
