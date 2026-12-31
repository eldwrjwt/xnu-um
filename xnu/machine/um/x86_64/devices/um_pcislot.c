/*
 * xnu-um x86_64: the generic PCI slot's kernel half. The register decoder is um_mmio_dec.h. arm64 has no
 * slot: its start code refuses the boot-arg um_pcislot with one line.
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * UM-COMPONENT: osfmk
 *
 * What it does: a kernel load or store to a register BAR (no host page) faults; um_kfault_entry_regs calls
 * um_pcislot_kfault before anything else. A pa in no window: the usual path. A pa in a window: the instruction is
 * decoded, checked (address = fault address, load/store = the fault's access, mapping rights, alignment, inside the
 * window) and done through pci_mmio; or refused, which is fatal (um_kfault_fail), never vm_fault (a device mapping
 * "succeeds" there and the instruction would fault for ever). No lock and no vm call on this path: it runs with
 * spin locks held and interrupts off as the driver's register reads do; pci_mmio stops the vCPU for its turn behind the
 * other vCPUs' accesses plus at most the host's limit (default 250 ms from the turn, the host's limit_ms, fixed
 * for the boot; vCPUs x limit <= 2 s, below the arm64 masked-interrupt panic (~2.3 s) and the x86 fixed-tick lock
 * timeout (4 s at 4 GHz); one access only: no register polling loop inside one spin-lock section), then the slot is
 * dead and reads give all-ones. The kernel does not know the limit: max_wait_ns shows what the accesses really took.
 * Not here (the bridge kext's part, later): config space, the MSI line handler (one pci_msi_take per interrupt, one
 * right after um_irq_register).
 */
#include <mach/mach_types.h>
#include <mach/vm_param.h>
#include <kern/clock.h>
#include <kern/misc_protos.h>
#include <vm/pmap.h>
#include <machine/machine_routines.h>
#include <pexpert/pexpert.h>
#include <string.h>
#include <i386/cpu_data.h>
#include "um_private.h"
#include "um_mmio_dec.h"
#include "um_pcislot.h"

#define UM_PCI_ENXIO 6                  /* Darwin ENXIO: pci_mmio's "dead slot" (all-ones read, write dropped) */
#define UM_PCISLOT_WINS UM_PCI_BARS     /* one slot for now: at most one window per BAR */

struct um_pciwin {
	uint64_t pa, len;
	uint32_t slot, bar;
};

bool um_pcislot_on;
static uint32_t um_pciwin_n;
static struct um_pci_slot_info um_pcislot_si;
static uint64_t um_pcislot_bars[UM_PCI_BARS];

/*
 * The memory BAR (BAR2 of a GPU device; backed by the device's memfd, ordinary host memory): um_pcislot_init takes it
 * as a candidate, um_pcimem_early_window (um_vm_init) places it below guest RAM or as the last physmap window, so
 * phystokv of its pa is linear like RAM's (the user-copy paths copy through phystokv of every mirrorable pa; below
 * RAM the linear VA physmap - (phys_base - pa) lies below the physmap), or withdraws it. Only once placed is it
 * mirrorable (um_pmap.c). Set before IOKit, read-only after; 0/0 without one.
 */
uint64_t um_pcimem_base, um_pcimem_size;

/*
 * BAR2 in fast mode. Flag bits of um_pci_slot_info.flags, defined here and in the host's slot until hostops.h has
 * them:
 *   IPMEM: the host maps memfd_pa into in-process tasks (fast mode and XNU_UM_INPROC_PCIMEM=1 only). Without it the
 *          memory BAR is withdrawn in fast mode as before.
 *   GONE:  the device has ended; the file keeps its size and reads zeros; no new mappings of it.
 * um_pcimem_ip: set once in um_pcimem_early_window, before IOKit; read-only after. um_pmap.c keeps no X on a BAR2
 * page in every mode (whenever um_pcimem_size != 0), and no new user host page of it after GONE while it is set.
 */
#ifndef UM_PCI_SLOT_IPMEM
#define UM_PCI_SLOT_IPMEM 1u
#endif
#ifndef UM_PCI_SLOT_GONE
#define UM_PCI_SLOT_GONE 2u
#endif
bool um_pcimem_ip;

/* counters (machdep.um.pcislot); max_ns is the longest pci_mmio seen from here */
enum { UM_PS_HITS, UM_PS_DEC, UM_PS_CHK, UM_PS_DEAD, UM_PS_HOSTERR, UM_PS_USER, UM_PS_CIO, UM_PS_POLL, UM_PS_N };
static uint64_t um_pcislot_st[UM_PS_N];
static uint64_t um_pcislot_max_ns, um_pcislot_reads, um_pcislot_writes;

static struct um_pciwin um_pciwin[UM_PCISLOT_WINS];
static uint32_t um_pcimem_bar = UM_PCI_BARS;    /* the candidate's BAR index; UM_PCI_BARS: none */
#define UM_PCIMEM_MAX (1ull << 30)              /* UMPCI_MEMORY_MAX on the host */
#define UM_PCIMEM_GPU_HOST_MAX (1ull << 30)     /* = um_pmap.c UM_GPU_HOST_MAX: the GPU window's claim beyond its size */
static int64_t (*um_pci_mmio)(uint32_t, uint32_t, uint64_t, uint32_t, uint64_t *, uint32_t);
static bool um_pcimem_dead;                     /* sticky: GONE seen, or the slot died (pci_mmio -ENXIO) */
static int64_t (*um_pci_info)(uint32_t, struct um_pci_slot_info *);

uint64_t um_pmap_kpa_prot(uint64_t va, uint32_t *prot);        /* um_pmap.c: pa and UM_PROT_* rights of the kernel leaf, no lock */
uint32_t um_pmap_kcode_read(uint64_t va, uint8_t *buf, uint32_t n);    /* um_pmap.c: kernel code bytes through RAM only */

static inline void
um_ps_add(uint32_t i)
{
	__atomic_fetch_add(&um_pcislot_st[i], 1, __ATOMIC_RELAXED);
}

static const struct um_pciwin *
um_pciwin_find(uint64_t pa)
{
	if (!__atomic_load_n(&um_pcislot_on, __ATOMIC_ACQUIRE)) {
		return NULL;
	}
	for (uint32_t i = 0; i < um_pciwin_n; i++) {
		if (pa - um_pciwin[i].pa < um_pciwin[i].len) {
			return &um_pciwin[i];
		}
	}
	return NULL;
}

static bool
um_pcislot_pow2(uint64_t v)
{
	return v != 0 && (v & (v - 1)) == 0;
}

/* [a, a + la) and [b, b + lb) share a byte; callers have checked that neither sum wraps */
static bool
um_pcislot_overlap(uint64_t a, uint64_t la, uint64_t b, uint64_t lb)
{
	return la != 0 && lb != 0 && a < b + lb && b < a + la;
}

/* refuse the whole slot: say why once, publish nothing */
static void
um_pcislot_refuse(const char *why, uint64_t v)
{
	um_early_puts("xnu-um pcislot: slot 0 not used: ");
	um_early_putx(why, v);
}

void
um_pcislot_init(void)
{
	int64_t (*info)(uint32_t, struct um_pci_slot_info *) = um_hostop_sz(pci_slot_info);
	int64_t (*mmio)(uint32_t, uint32_t, uint64_t, uint32_t, uint64_t *, uint32_t) = um_hostop_sz(pci_mmio);
	uint64_t (*take)(uint32_t) = um_hostop_sz(pci_msi_take);
	struct um_pci_slot_info *si = &um_pcislot_si;
	const uint64_t lim4g = 1ull << 32;
	const uint64_t limpa = ptoa_64((uint64_t)PPNUM_MAX + 1);        /* ppnum_t is 32-bit: 16 TiB */

	/* a slot only with the registers op, else a register access could not be completed */
	if (info == NULL || mmio == NULL || take == NULL || um_hostop_sz(set_kfault_entry_regs) == NULL) {
		return;
	}
	/* the size rule (staged header): we say how big our buffer is, the host fills at most that and says how much */
	memset(si, 0, sizeof(*si));
	si->size = sizeof(*si);
	if (info(0, si) != 0) {
		return;                         /* -ENOENT: no slot, nothing changes */
	}
	if (si->size != sizeof(*si)) {
		um_pcislot_refuse("info size ", si->size);      /* shorter: fields we need are missing; longer: broke the rule */
		return;
	}
	/*
	 * mem32 below 4 GiB; pref (64-bit: the memory BAR may sit behind the last physmap window) below the ppnum
	 * limit. No sum may wrap; apart from each other and from guest RAM.
	 */
	if (si->mem32_len == 0 || si->mem32_len > lim4g || si->mem32_base > lim4g - si->mem32_len ||
	    si->pref_len > limpa || si->pref_base > limpa - si->pref_len) {
		um_pcislot_refuse("mem32 not below 4 GiB or pref not below the pa limit, mem32_base ", si->mem32_base);
		return;
	}
	/* pa 0 means "not mapped" to the pmap: a window there would never be found */
	if (si->mem32_base == 0 || (si->pref_len != 0 && si->pref_base == 0)) {
		um_pcislot_refuse("window at physical address 0, pref_len ", si->pref_len);
		return;
	}
	if ((si->pref_len != 0 && um_pcislot_overlap(si->mem32_base, si->mem32_len, si->pref_base, si->pref_len)) ||
	    um_pcislot_overlap(si->mem32_base, si->mem32_len, um_bi.phys_base, um_bi.phys_size) ||
	    (si->pref_len != 0 && um_pcislot_overlap(si->pref_base, si->pref_len, um_bi.phys_base, um_bi.phys_size))) {
		um_pcislot_refuse("windows overlap each other or guest RAM, mem32_base ", si->mem32_base);
		return;
	}
	if (si->vectors > UM_PCI_MAX_VECTORS || si->irq_line < UM_IRQ_DEVICE || si->irq_line >= 64) {
		um_pcislot_refuse("vectors/irq_line ", (uint64_t)si->vectors << 32 | si->irq_line);
		return;
	}
	uint64_t cur = si->mem32_base;
	uint32_t nw = 0;
	for (uint32_t b = 0; b < UM_PCI_BARS; b++) {
		const uint64_t sz = si->bar_size[b];
		const uint32_t fl = si->bar_flags[b];
		if (sz == 0) {
			continue;
		}
		if (!um_pcislot_pow2(sz) || ((fl & UM_PCI_BAR_TRAP) != 0) == ((fl & UM_PCI_BAR_MEMORY) != 0) ||
		    ((fl & UM_PCI_BAR_64) && (b + 1 >= UM_PCI_BARS || si->bar_size[b + 1] != 0))) {
			um_pcislot_refuse("bar ", b);
			return;
		}
		if (fl & UM_PCI_BAR_TRAP) {
			if (sz < PAGE_SIZE || sz > si->mem32_len) {
				um_pcislot_refuse("register bar below a page or above the window ", b);
				return;
			}
			cur = (cur + sz - 1) & ~(sz - 1);       /* cur < 4 GiB and sz <= mem32_len <= 4 GiB: no wrap */
			if (cur + sz > si->mem32_base + si->mem32_len) {
				um_pcislot_refuse("mem32 window too small for bar ", b);
				return;
			}
			um_pcislot_bars[b] = cur;
			um_pciwin[nw++] = (struct um_pciwin){ .pa = cur, .len = sz, .slot = 0, .bar = b };
			cur += sz;
		} else {
			/* inside the prefetchable window, by subtraction (no sum can wrap) */
			if (sz != si->memfd_len || si->memfd_pa < si->pref_base || si->memfd_len > si->pref_len ||
			    si->memfd_pa - si->pref_base > si->pref_len - si->memfd_len || (si->memfd_pa & (sz - 1)) != 0) {
				um_pcislot_refuse("memory bar outside the prefetchable window ", b);
				return;
			}
			if (um_pcimem_bar != UM_PCI_BARS || sz > UM_PCIMEM_MAX) {
				um_pcislot_refuse("second memory bar, or one above 1 GiB ", b);
				return;
			}
			/* a candidate only: um_pcimem_early_window places it behind the last window, or withdraws it */
			um_pcislot_bars[b] = si->memfd_pa;
			um_pcimem_bar = b;
		}
		if (fl & UM_PCI_BAR_64) {
			b++;                    /* the upper half */
		}
	}
	if (nw == 0) {
		um_pcislot_refuse("no register bar ", 0);
		return;
	}
	um_pci_mmio = mmio;
	um_pci_info = info;
	um_pciwin_n = nw;
	/* the table before the flag, release; readers acquire; windows never removed */
	__atomic_store_n(&um_pcislot_on, true, __ATOMIC_RELEASE);
	um_early_putx("xnu-um pcislot: slot 0 on, vendor:device ", (uint64_t)si->vendor << 16 | si->device);
}

/* the memory BAR is not offered after all: the bridge kext sees no BAR there (um_pcislot_bar_pa 0); registers stay */
static uint64_t
um_pcimem_withdraw(const char *why, uint64_t v)
{
	um_pcislot_bars[um_pcimem_bar] = 0;
	um_pcimem_bar = UM_PCI_BARS;
	um_pcimem_ip = false;
	um_early_puts("xnu-um pcislot: memory BAR not offered: ");
	um_early_putx(why, v);
	return 0;
}

/*
 * um_vm_init, after the native window (the last of the chain), before kalloc and IOKit: place the memory BAR. Two
 * layouts, both only checked here (the host chooses):
 *   below RAM: inside a pref window below 4 GiB (IOPCIFamily places no BAR above 4 GiB when
 *      CPUID reports a VMM). init already keeps pref apart from mem32 (so from every register BAR) and from RAM; every
 *      other window lies above RAM. The host maps the memfd at the linear VA physmap - (phys_base - pa), which XNU's
 *      own PHYSMAP_PTOV gives too (it checks only the upper bound); physmap_max does not grow.
 *   behind the last window: the floor is the end of everything the physmap and the mirrorable test already claim:
 *      prev_end (the native window's end, or of the last window there is) and the GPU window plus its full
 *      UM_GPU_HOST_MAX host part. physmap_max grows to pa + size.
 * Returns what physmap_max grows by (behind the last window: the gap included); 0 below RAM, when there is no BAR
 * or it is withdrawn.
 */
uint64_t um_pcimem_early_window(uint64_t prev_end);
uint64_t
um_pcimem_early_window(uint64_t prev_end)
{
	extern uint64_t um_gpumem_base, um_gpumem_size;
	const struct um_pci_slot_info *si = &um_pcislot_si;
	char kbu[8];
	uint32_t ipm = 0;

	if (um_pcimem_bar >= UM_PCI_BARS || !__atomic_load_n(&um_pcislot_on, __ATOMIC_ACQUIRE)) {
		return 0;
	}
	const uint64_t pa = si->memfd_pa, s = si->memfd_len;
	uint64_t floor = prev_end;
	if (um_gpumem_size != 0 && um_gpumem_base + um_gpumem_size + UM_PCIMEM_GPU_HOST_MAX > floor) {
		floor = um_gpumem_base + um_gpumem_size + UM_PCIMEM_GPU_HOST_MAX;
	}
	/* fast mode (asked for by boot-args): only when the host maps it into in-process tasks (IPMEM); else withdrawn */
	if (PE_parse_boot_arg_str("um_kb_user", kbu, sizeof(kbu)) && kbu[0] != 0 &&
	    PE_parse_boot_argn("um_inproc", &ipm, sizeof(ipm)) && ipm != 0) {
		if ((si->flags & UM_PCI_SLOT_IPMEM) == 0) {
			return um_pcimem_withdraw("not in inproc mode (no mapping path), pa ", pa);
		}
		um_pcimem_ip = true;    /* before placing: um_pmap.c's rules hold from the first mapping on */
		um_early_putx("xnu-um pcislot: memory BAR in fast mode (host IPMEM; no X, none new once gone), pa ", pa);
	}
	/* init checked: a power of two up to 1 GiB, aligned to its size, inside pref, pref below the pa limit and apart
	   from mem32 and RAM, pa != 0 */
	if (si->pref_base + si->pref_len <= um_bi.phys_base) {
		/* below RAM: the linear VA must not wrap below 0 */
		if ((uint64_t)(uintptr_t)um_bi.physmap < um_bi.phys_base - pa) {
			return um_pcimem_withdraw("below RAM but the physmap is too low for it, pa ", pa);
		}
		um_pcimem_base = pa;
		um_pcimem_size = s;
		um_early_putx("xnu-um pcislot: memory BAR placed below RAM, pa ", pa);
		return 0;
	}
	if (pa < floor || si->pref_base < floor) {
		return um_pcimem_withdraw("below the end of the last window, pa ", pa);
	}
	if (atop_64(pa + s) - 1 > (uint64_t)PPNUM_MAX) {
		return um_pcimem_withdraw("above the ppnum range, pa ", pa);
	}
	um_pcimem_base = pa;
	um_pcimem_size = s;
	um_early_putx("xnu-um pcislot: memory BAR placed behind the last window, pa ", pa);
	return pa + s - prev_end;       /* physmap_max = pa + s; the gap before it stays unmirrored */
}

/* the fatal report: why, where, and the code bytes as read; the caller's um_kfault_fail follows */
static int
um_pcislot_fail(uint32_t cpu, uint64_t addr, uint64_t pa, const struct um_pciwin *w, uint64_t pc,
    const uint8_t *code, uint32_t n, const char *why)
{
	char hex[3 * UM_MMIO_INSN_MAX + 1];
	uint32_t k = 0;

	for (uint32_t i = 0; i < n && i < UM_MMIO_INSN_MAX; i++) {
		static const char dig[] = "0123456789abcdef";
		hex[k++] = dig[code[i] >> 4];
		hex[k++] = dig[code[i] & 15];
		hex[k++] = ' ';
	}
	hex[k] = 0;
	printf("xnu-um pcislot: refused cpu %u addr 0x%llx pa 0x%llx (slot %u bar %u off 0x%llx) pc 0x%llx: %s; code[%u] %s\n",
	    cpu, addr, pa, w->slot, w->bar, pa - w->pa, pc, why, n, hex);
	return 1;
}

int
um_pcislot_kfault(uint32_t cpu, uint64_t addr, uint32_t access, struct um_uregs *regs)
{
	uint32_t prot = 0;
	const uint64_t pa = um_pmap_kpa_prot(addr, &prot);
	const struct um_pciwin *w = pa != 0 ? um_pciwin_find(pa) : NULL;
	uint8_t code[UM_MMIO_INSN_MAX];
	struct um_mmio_op op;
	const char *why = NULL;

	if (w == NULL) {
		return -1;
	}
	const uint64_t pc = um_mmio_pc(regs);
	/* safe read through RAM pages only (image and boot kexts included; ml_nofault_copy refuses those as unmanaged):
	   the instruction may end on a page that is not mapped; n says how much was there */
	const uint32_t n = um_pmap_kcode_read(pc, code, sizeof(code));
	const int r = um_mmio_decode(code, n, regs, &op);
	if (r != 0) {
		um_ps_add(UM_PS_DEC);
		return um_pcislot_fail(cpu, addr, pa, w, pc, code, n, um_mmio_dec_why(r));
	}
	const uint64_t off = pa - w->pa;
	if (op.addr != addr) {
		why = "the registers give another address";
	} else if ((op.write != 0) != ((access & UM_PROT_WRITE) != 0)) {
		why = "load/store differs from the fault's access";
	} else if (!(prot & (op.write ? UM_PROT_WRITE : UM_PROT_READ))) {
		why = "the mapping does not allow the access";
	} else if ((off & (op.size - 1)) != 0) {
		why = "not aligned to its size";
	} else if (off + op.size > w->len) {
		why = "not inside the window";
	}
	if (why != NULL) {
		um_ps_add(UM_PS_CHK);
		return um_pcislot_fail(cpu, addr, pa, w, pc, code, n, why);
	}

	uint64_t val = op.value;
	const uint64_t t0 = mach_absolute_time();
	const int64_t hr = um_pci_mmio(w->slot, w->bar, off, op.size, &val, op.write);
	uint64_t ns;
	absolutetime_to_nanoseconds(mach_absolute_time() - t0, &ns);
	uint64_t m = __atomic_load_n(&um_pcislot_max_ns, __ATOMIC_RELAXED);
	while (ns > m && !__atomic_compare_exchange_n(&um_pcislot_max_ns, &m, ns, false, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
	}
	if (hr == -UM_PCI_ENXIO) {
		um_ps_add(UM_PS_DEAD);          /* all-ones (read) / dropped (write) is a completed access */
		__atomic_store_n(&um_pcimem_dead, true, __ATOMIC_RELEASE);     /* dead for the boot: no new BAR2 pages */
		if (!op.write) {
			val = ~0ull;            /* the host already did; not relied on */
		}
	} else if (hr != 0) {
		um_ps_add(UM_PS_HOSTERR);
		return um_pcislot_fail(cpu, addr, pa, w, pc, code, n, "pci_mmio failed");
	}
	__atomic_fetch_add(op.write ? &um_pcislot_writes : &um_pcislot_reads, 1, __ATOMIC_RELAXED);
	um_mmio_finish(regs, &op, val);
	um_ps_add(UM_PS_HITS);
	/*
	 * A line raised during the access (a device sends its MSI before the write's ack, while this vCPU is still in
	 * pci_mmio) only set a pending bit: the host does not deliver into host text and waits for its retry, about
	 * 1 ms. The access is complete here, so take the line now by the stock unmask path (irq_poll, then the
	 * preemption point), but only when the interrupted code had interrupts on and is no interrupt itself. Otherwise
	 * the later unmask drains it. regs live on this thread's kernel stack (host trampoline frame), so an interrupt
	 * or a thread switch here leaves them intact. Slot hits only: other kernel faults never come here. The vCPU is
	 * the current one, not `cpu` (where the fault began): with interrupts on the thread may have moved since; a
	 * move after this read is harmless, ml_set_interrupts_enabled looks its vCPU up again.
	 */
	const uint32_t now = (uint32_t)cpu_number();
	if (um_irq_enabled() && get_interrupt_level() == 0 && now < UM_MAX_CPUS &&
	    __atomic_load_n(&um_vcpus[now].sh->pending, __ATOMIC_RELAXED) != 0) {
		um_ps_add(UM_PS_POLL);
		(void)ml_set_interrupts_enabled(TRUE);
	}
	return 0;
}

bool
um_pcislot_user_hit(struct pmap *pmap, uint64_t va, bool cio)
{
	const ppnum_t pn = pmap_find_phys(pmap, (addr64_t)va);

	if (pn == 0 || um_pciwin_find(ptoa_64(pn) | (va & PAGE_MASK)) == NULL) {
		return false;
	}
	um_ps_add(cio ? UM_PS_CIO : UM_PS_USER);
	return true;
}

/*
 * Fast-mode BAR2: has the slot gone? Sticky once true. The host's GONE bit is read anew each time (pci_slot_info never
 * blocks and is callable with interrupts off and spin locks held); the call is the acquire. A failing call counts as
 * gone. Only with um_pcimem_ip (um_pmap.c asks for BAR2 pages only).
 */
bool
um_pcimem_gone(void)
{
	if (__atomic_load_n(&um_pcimem_dead, __ATOMIC_ACQUIRE)) {
		return true;
	}
	struct um_pci_slot_info t;
	memset(&t, 0, sizeof(t));
	t.size = sizeof(t);
	if (um_pci_info == NULL || um_pci_info(0, &t) != 0 || t.size != sizeof(t) || (t.flags & UM_PCI_SLOT_GONE) != 0) {
		if (!__atomic_exchange_n(&um_pcimem_dead, true, __ATOMIC_ACQ_REL)) {
			um_ps_add(UM_PS_DEAD);
		}
		return true;
	}
	return false;
}

/*
 * BAR2, user side: true when va in pmap maps a memory-BAR page and the access executes (every mode), or, in fast mode,
 * the slot is gone. um_pmap.c entered such a leaf without X / without a host page, so vm_fault would "succeed" for
 * ever; the user fault path answers with EXC_BAD_ACCESS instead. Counted as user_refused. Call only when
 * um_pcislot_on.
 */
bool
um_pcimem_user_hit(struct pmap *pmap, uint64_t va, bool exec)
{
	if (um_pcimem_size == 0 || (!exec && !um_pcimem_ip)) {
		return false;
	}
	const ppnum_t pn = pmap_find_phys(pmap, (addr64_t)va);
	const uint64_t pa = ptoa_64(pn);

	if (pn == 0 || pa - um_pcimem_base >= um_pcimem_size || (!exec && !um_pcimem_gone())) {
		return false;
	}
	um_ps_add(UM_PS_USER);
	return true;
}


uint64_t
um_pcislot_bar_pa(uint32_t slot, uint32_t bar)
{
	return slot == 0 && bar < UM_PCI_BARS && __atomic_load_n(&um_pcislot_on, __ATOMIC_ACQUIRE) ? um_pcislot_bars[bar] : 0;
}

const struct um_pci_slot_info *
um_pcislot_info(uint32_t slot)
{
	return slot == 0 && __atomic_load_n(&um_pcislot_on, __ATOMIC_ACQUIRE) ? &um_pcislot_si : NULL;
}

int
um_pcislot_snapshot(char *buf, int len)
{
	return snprintf(buf, (size_t)len,
	    "on %d windows %u hits %llu reads %llu writes %llu decode_refused %llu check_refused %llu dead %llu hostop_failed %llu "
	    "user_refused %llu copyio_refused %llu max_wait_ns %llu irq_polls %llu",
	    (int)__atomic_load_n(&um_pcislot_on, __ATOMIC_ACQUIRE), um_pciwin_n,
	    um_pcislot_st[UM_PS_HITS], um_pcislot_reads, um_pcislot_writes, um_pcislot_st[UM_PS_DEC], um_pcislot_st[UM_PS_CHK],
	    um_pcislot_st[UM_PS_DEAD], um_pcislot_st[UM_PS_HOSTERR], um_pcislot_st[UM_PS_USER], um_pcislot_st[UM_PS_CIO],
	    um_pcislot_max_ns, um_pcislot_st[UM_PS_POLL]);
}
