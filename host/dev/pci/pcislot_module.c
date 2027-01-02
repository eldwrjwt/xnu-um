/*
 * The generic PCI slot's host ops (pci_slot_info, pci_mmio, pci_msi_take) on top of umpci_host.c. Nothing in it
 * knows any particular device. Off by default: with no --pci-slot option the three ops stay NULL and nothing
 * changes (no process, no thread, no irq line, no boot layout change). The kernel side needs boot-arg um_pcislot=1.
 *
 *   --pci-slot dev=<device executable>[,arg=<one argument>][,mem32=<base>][,pref=<base>][,limit_ms=<ms>][,msi_trace=<n>]
 *              [,gpu=1[,render=/dev/dri/renderD<N>][,wsl=1]][,proto=vfio-user[,start_ms=<ms>]][,cache=<dir>]
 *              [,drv=<dir>][,pic=1][,guestram=1]
 *
 * The device program is not part of xnu-um: the user names it with dev=, there is no default. A key not in this
 * list, or an item that is not key=value, is refused with one line (slot stays empty): a typing error must not
 * start a device with other settings than asked.
 *
 * proto=vfio-user (umpci_vfu.c): the device speaks vfio-user (public spec) on its fd 4, a SOCK_STREAM socketpair end;
 * the slot reads its config space, regions and interrupts and shows the kernel the same info as for our own
 * message protocol (the default). start_ms (default 2000, at most 30000): the whole start's deadline
 * (a device's own start-up, e.g. Vulkan, may take longer than one access).
 *
 * Every device runs in a minimal root (umpci_host.h: its executable, the library directories, /etc/ld.so.cache, the
 * Vulkan ICD directory, drirc.d and /dev/null, read-only; nothing else). gpu=1 (off by default) is the real GPU
 * device only: its render node (render=, else the lowest /dev/dri/renderD<N>) and /dev/udmabuf when the host has
 * them, RLIMIT_NOFILE 4096; the dummy device's HELLO is then refused. render= without gpu=1 is refused.
 * wsl=1 (off by default, only with gpu=1; umpci_wsl.h): WSL2's GPU path too: /dev/dxg (required: without it the
 * device is not started), /usr/lib/wsl/lib and /usr/lib/wsl/drivers read-only, and LD_LIBRARY_PATH=/usr/lib/wsl/lib
 * in the environment. Not run on WSL2 by us.
 *
 * cache=<dir> (off by default): the device's one writable directory, at /cache in its root (read-write, nosuid,
 * nodev, noexec), for a device program's own cache (e.g. Mesa's shader cache). It must be ours, mode 0700, on a mount
 * that is not read-only. drv=<dir> (off by default): one more directory, read-only, nosuid, nodev, at its own path,
 * for a driver the device loads (e.g. a Vulkan driver and its loader file); never "/", the root of a mount, or a
 * directory group or others can write. Both: a plain absolute path (no symlink anywhere on it, no "." or ".."
 * component, no "//", no slash at the end); anything else refuses the start (slot stays empty). The checks and the
 * binds are core/helper.c's (um_helper.h rw_dir, ro_dir). Without both keys the device's root is as before.
 *
 * pic=1 (off by default, only with proto=vfio-user; include/um/picture.h): the picture memory, a memfd of fixed size
 * (sealed GROW, SHRINK, SEAL) the slot makes before the device starts and hands it as its fd 5. The device draws its
 * screen into it; the slot registers it with the runtime (um_picture_set) and display0 reads it with --display pic=1.
 * It stays mapped for the host's lifetime, also when the device ends.
 *
 * msi_trace (default 0, at most 64): log the first n MSI messages with the host CLOCK_MONOTONIC ns at which the
 * reader thread raised the line (to measure latency; the device and the kernel stamp the same clock).
 *
 * limit_ms (default UMPCI_ACCESS_LIMIT_MS, 250; fixed for the boot): one access's limit from its turn, send to answer;
 * past it the slot is dead. The slot is refused when vCPUs x limit_ms > UMPCI_TURNS_MAX_MS (2000: the worst sum of
 * turns, below the arm64 masked-interrupt panic, ~2.3 s, and the x86 fixed-tick lock timeout, 4 s on a 4 GHz TSC;
 * so up to 8 vCPUs with the default, more need a smaller limit_ms). It covers one access: drivers must not poll
 * registers in a loop inside one interrupts-off or spin-lock section. arm64 has no slot: --pci-slot is refused there
 * with one line.
 *
 * The device runs as a separate process, started by the runtime's sandboxed helper spawn (core/helper.c, through
 * pcislot_host.c): 0 /dev/null, 1-2 stderr, 3 one SOCK_SEQPACKET socketpair end (no path, no listening socket, no
 * TCP), nothing else; a fixed environment of four variables; PR_SET_PDEATHSIG(SIGKILL) on the helper's supervisor
 * thread with the parent check, so it dies with the host; RLIMIT_NOFILE 64, no core; its own user+net+ipc+mount
 * namespaces, required (no network), identity-mapped uid. It gets no guest RAM, unless guestram=1 (below). Windows
 * (guest-physical, below 4 GiB, under RAM, which starts at phys_base >= 4 GiB; both end below 0xd0000000, clear of the
 * 0xfec00000-4 GiB range): mem32 256 MiB at 0xc0000000 (UMPCI_MEM32_SPAN, the trapped BARs' limit in HELLO), pref 1
 * GiB at 0x80000000 (UMPCI_MEMORY_MAX, for the memory BAR); each overridable, aligned to its length, the two apart.
 * HELLO is checked whole before the slot exists (umpci_host.c hello_ok). The register BARs (UM_PCI_BAR_TRAP) are
 * placed in mem32 by the kernel. The slot's irq line is reserved from the device registry (um_dev_reserve_line), so
 * dev_open never hands it to another device.
 *
 * guestram=1 (off by default; only with gpu=1 and proto=vfio-user, else refused): the device gets the guest's RAM, so
 * that a GPU device can use the guest's own pages (an IOSurface's) in place instead of copies. The start sends it one
 * vfio-user DMA_MAP right after VERSION (umpci_vfu.c R8): all of guest RAM, the RAM memfd itself (mem/mem.c) from
 * offset 0, as readable and writable, never executable (the map's flags; how the device maps the file in its own
 * process is the device's: the shell maps it read-write). The device can then read and write ALL of the guest's memory:
 * every process's and the kernel's, the host-reserved device rings at the top of RAM, and, as it holds the file, the
 * file's other parts too (the slide window past the RAM, the guest's slid shared-region pages). The kernel image's
 * read-only pages are not in the file by default (main.c share_file, mem.c um_phys_alias_file punches them out), so
 * the device neither reads nor changes those; with XNU_UM_SHARE_KERNEL=0 they are, and it can. The image's writable
 * pages are in it. The map is made at the device's start, before the kernel is loaded, so it cannot leave out more
 * than that. The file gets F_SEAL_SEAL first, so the device cannot seal it (a write seal would stop every new mapping
 * of guest RAM). It is never taken back (no DMA_UNMAP); it ends with the device. The device's other rules are
 * unchanged (root, namespaces, no network). A device that refuses the map is not started.
 *
 * The memory BAR (BAR2: the device's own memfd, at most 1 GiB; never guest RAM): the memfd must be sealed
 * F_SEAL_SHRINK and F_SEAL_SEAL, not F_SEAL_WRITE or F_SEAL_FUTURE_WRITE, on tmpfs, at least the BAR's size
 * (umpci_host.c). It is mapped RW, never executable, at the base of the runtime's PCI memory window (mem/mem.c
 * um_pcimem_attach: guest pa 0x80000000 + 1 GiB, below 4 GiB and below RAM, at the VA the kernel's linear phystokv
 * gives: macOS's PCI configurator places no BAR above 4 GiB when CPUID reports a VMM), and every stub
 * holds it (skas STUB_FD_PCI; so this module runs at priority 90, before skas at 100). The info gives it as memfd_pa =
 * the window base, and the pref window = that 1 GiB; pref= is then not used, and mem32 must be clear of it. Cache
 * type: write-back, coherent, everywhere (one MAP_SHARED tmpfs file; the kernel's cache attributes are not applied),
 * so a WC or UC request gets WB. When the device ends (exits, dies, is killed or closed), the slot empties the whole
 * memfd once the device is reaped: every mapping reads zeros, nothing is unmapped, nothing gets SIGBUS. The exit
 * report gives its KiB now, at death and after the emptying. In fast mode the memory BAR is offered only with
 * XNU_UM_INPROC_PCIMEM=1 (default 0): the in-process engine then maps this one memfd within the window (mem.c),
 * and the info's flags carry UM_PCI_SLOT_IPMEM; without it, one log line. UM_PCI_SLOT_GONE is set once the slot is dead, before the emptying, and every info call reports it: the
 * kernel makes no new BAR2 mapping after that.
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include "runtime.h"
#include "umpci_host.h"
#include "umpci_wsl.h"
#include <um/picture.h>

#define PCISLOT_MEM32_LEN UMPCI_MEM32_SPAN
#define PCISLOT_PREF_LEN  UMPCI_MEMORY_MAX
#define PCISLOT_WIN_END   0xfec00000ull /* every window ends at or below it (the x86 APIC range up to 4 GiB stays clear) */

#include "inproc.h"

/* um_pci_slot_info.flags bits, host and kernel side (the kernel's um_pcislot.c), until hostops.h has them */
#ifndef UM_PCI_SLOT_IPMEM
#define UM_PCI_SLOT_IPMEM 1u    /* fast mode: the in-process engine maps the memory BAR (no withdrawal) */
#endif
#ifndef UM_PCI_SLOT_GONE
#define UM_PCI_SLOT_GONE  2u    /* the device is gone: BAR2 reads zeros, no new mapping may be made */
#endif

static struct umpci_slot g_slot;
static struct um_pci_slot_info g_info;
static uint32_t g_line;
static int g_on;
static uint32_t g_trace_left;    /* msi_trace: messages still to log */
static uint64_t g_mmio_vcpu, g_mmio_slot, g_mmio_other;   /* pci_mmio calls on a vCPU / a borrowed slot / else */

static int64_t UM_HCALL op_pci_slot_info(uint32_t slot, struct um_pci_slot_info *out)
{
	if (!out)
		return -UM_DARWIN_EINVAL;
	if (slot != 0 || !g_on)
		return -UM_DARWIN_ENOENT;
	if (__atomic_load_n(&g_slot.dead, __ATOMIC_SEQ_CST))
		__atomic_fetch_or(&g_info.flags, UM_PCI_SLOT_GONE, __ATOMIC_SEQ_CST);
	return umpci_info_copy(&g_info, out);   /* -22 is EINVAL in Darwin and Linux */
}

static int64_t UM_HCALL op_pci_mmio(uint32_t slot, uint32_t bar, uint64_t off, uint32_t size, uint64_t *val,
	uint32_t write)
{
	if (slot != 0 || !g_on)
		return -UMPCI_ENXIO;
	if (!val || bar >= UM_PCI_BARS || !(g_info.bar_flags[bar] & UM_PCI_BAR_TRAP) ||
	    (size != 1 && size != 2 && size != 4 && size != 8) || (off & (size - 1)) != 0 ||
	    off >= g_info.bar_size[bar] || size > g_info.bar_size[bar] - off)
		return -UM_DARWIN_EINVAL;
	/* which kind of host thread makes the access (shows pci_mmio on a borrowed slot) */
	const uint32_t c = um_cpu_self();
	__atomic_fetch_add(c < um_ncpus() ? &g_mmio_vcpu : c != UINT32_MAX ? &g_mmio_slot : &g_mmio_other, 1,
	    __ATOMIC_RELAXED);
	return umpci_mmio(&g_slot, bar, off, size, val, write != 0);
}

static uint64_t UM_HCALL op_pci_msi_take(uint32_t slot)
{
	return slot == 0 && g_on ? umpci_msi_take(&g_slot) : 0;
}

/* the reader thread, after the vector's bit is set: the kick (any host thread may raise a line); once more, from
   whoever found the slot dead, with UMPCI_VECTOR_GONE */
static void pcislot_on_msi(struct umpci_slot *s, uint32_t vector, void *ctx)
{
	(void)s;
	(void)ctx;
	um_irq_raise(0, g_line);
	if (vector == UMPCI_VECTOR_GONE)
		um_log("pci-slot: the slot died: its line raised once, so the guest's bridge ends the device");
	if (__builtin_expect(__atomic_load_n(&g_trace_left, __ATOMIC_RELAXED) != 0, 0)) {
		const uint64_t t = um_now_ns();
		if (__atomic_fetch_sub(&g_trace_left, 1, __ATOMIC_RELAXED) != 0)
			um_log("pci-slot: msi trace: vector %u line raised at %llu ns", vector, (unsigned long long)t);
	}
}

/* exit report: what the slot's accesses really took */
static void pcislot_exit_report(void)
{
	/* no lock: plain relaxed reads of two maxima a vCPU may still be raising */
	const unsigned long long t = __atomic_load_n(&g_slot.max_turn_ns, __ATOMIC_RELAXED),
	    a = __atomic_load_n(&g_slot.max_answer_ns, __ATOMIC_RELAXED);
	um_log("pci-slot: exit: max_turn_ns %llu max_answer_ns %llu limit_ms %u msi_messages %llu dead %u%s%s", t, a,
	    g_slot.limit_ms, (unsigned long long)__atomic_load_n(&g_slot.msi_messages, __ATOMIC_RELAXED),
	    (unsigned)g_slot.dead, g_slot.dead ? ": " : "", g_slot.dead ? g_slot.dead_why : "");
	um_log("pci-slot: exit: register accesses %llu on vCPUs, %llu on borrowed slots (cpu >= %u), %llu on other "
	    "threads", (unsigned long long)__atomic_load_n(&g_mmio_vcpu, __ATOMIC_RELAXED),
	    (unsigned long long)__atomic_load_n(&g_mmio_slot, __ATOMIC_RELAXED), um_ncpus(),
	    (unsigned long long)__atomic_load_n(&g_mmio_other, __ATOMIC_RELAXED));
	if (g_info.memfd_len) {
		const int pu = __atomic_load_n(&g_slot.punched, __ATOMIC_ACQUIRE);
		um_log("pci-slot: exit: memory BAR %llu MiB: %llu KiB allocated now; device ended %s, %llu KiB at its end, "
		    "%llu KiB right after emptying", (unsigned long long)(g_info.memfd_len >> 20),
		    (unsigned long long)umpci_mem_kib(&g_slot), pu ? "yes" : "no",
		    (unsigned long long)(pu ? g_slot.kib_at_death : 0), (unsigned long long)(pu ? g_slot.kib_after_punch : 0));
		if (pu && g_slot.size_at_death > g_info.memfd_len)
			um_log("pci-slot: exit: the device grew its memory file to %llu MiB, past its %llu MiB BAR",
			    (unsigned long long)(g_slot.size_at_death >> 20), (unsigned long long)(g_info.memfd_len >> 20));
	}
	/* the device is told to leave and given 200 ms, so it ends by itself (its own end line) rather than by PDEATHSIG */
	const int er = umpci_slot_end_at_exit(&g_slot, 200);
	um_log("pci-slot: exit: device %s", er == 2 ? "had ended before" : er == 1 ? "told to leave: ended by itself" :
	    er == 0 ? "told to leave: still running after 200 ms, it ends with the host" : "none");
}

static int parse_base(const char *o, const char *key, uint64_t len, uint64_t *v)
{
	char b[32];
	if (!um_opt_kv(o, key, b, sizeof(b)))
		return 0;
	char *e = NULL;
	const unsigned long long x = strtoull(b, &e, 0);
	if (!e || *e || x == 0 || (x & (len - 1)) || x > PCISLOT_WIN_END - len) {
		um_log("pci-slot: %s=%s refused (nonzero, %llu MiB aligned, window ending at or below 0xfec00000)", key, b,
		    (unsigned long long)(len >> 20));
		return -1;
	}
	*v = x;
	return 0;
}

/* every item of the option is key=value with a key named in the head comment, else one line and 0 */
static int pcislot_keys_ok(const char *o)
{
	static const char *const known[] = { "dev", "arg", "mem32", "pref", "limit_ms", "msi_trace", "gpu", "render",
		"proto", "start_ms", "cache", "drv", "wsl", "pic", "guestram" };
	const size_t nk = sizeof(known) / sizeof(known[0]);

	for (;;) {
		const char *e = strchr(o, ',');
		const size_t l = e ? (size_t)(e - o) : strlen(o);
		const char *q = memchr(o, '=', l);
		size_t i = 0;

		if (q == NULL) {
			um_log("pci-slot: \"%.*s\" refused (not key=value): slot stays empty", (int)l, o);
			return 0;
		}
		while (i < nk && !((size_t)(q - o) == strlen(known[i]) && strncmp(o, known[i], (size_t)(q - o)) == 0))
			i++;
		if (i == nk) {
			um_log("pci-slot: unknown key \"%.*s\" refused (known: dev arg mem32 pref limit_ms msi_trace gpu render "
			    "proto start_ms cache drv wsl pic guestram): slot stays empty", (int)(q - o), o);
			return 0;
		}
		if (e == NULL)
			return 1;
		o = e + 1;
	}
}

static void pcislot_install(struct um_hostops *ops)
{
	const char *o = um_opt_get("pci-slot", 0);
	char dev[512], arg[128];
	uint64_t mem32 = 0xc0000000ull, pref = 0x80000000ull;

	if (!o)
		return;                         /* the default: no slot */
#if !defined(__x86_64__)
	um_log("pci-slot: refused: no PCI slot on arm64 (its kernel has none): slot stays empty");
	return;
#endif
	if (!pcislot_keys_ok(o))
		return;
	if (!um_opt_kv(o, "dev", dev, sizeof(dev)) || dev[0] != '/') {
		um_log("pci-slot: needs dev=<absolute path>: slot stays empty");
		return;
	}
	uint32_t limit = UMPCI_ACCESS_LIMIT_MS;
	char lb[16];
	if (um_opt_kv(o, "limit_ms", lb, sizeof(lb))) {
		char *e = NULL;
		const unsigned long x = strtoul(lb, &e, 10);
		if (!e || *e || !umpci_limit_ok(1, (uint32_t)(x > UMPCI_TURNS_MAX_MS ? 0 : x))) {
			um_log("pci-slot: limit_ms=%s refused (1..%u): slot stays empty", lb, UMPCI_TURNS_MAX_MS);
			return;
		}
		limit = (uint32_t)x;
	}
	char tb[16];
	if (um_opt_kv(o, "msi_trace", tb, sizeof(tb))) {
		const unsigned long x = strtoul(tb, NULL, 10);
		g_trace_left = (uint32_t)(x > 64 ? 64 : x);
	}
	if (!umpci_limit_ok(um_ncpus(), limit)) {
		um_log("pci-slot: %u vCPUs x limit %u ms > %u ms (worst sum of turns): slot stays empty; with %u vCPUs give "
		    "limit_ms=%u or less", um_ncpus(), limit, UMPCI_TURNS_MAX_MS, um_ncpus(), UMPCI_TURNS_MAX_MS / um_ncpus());
		return;
	}
	if (parse_base(o, "mem32", PCISLOT_MEM32_LEN, &mem32) < 0 || parse_base(o, "pref", PCISLOT_PREF_LEN, &pref) < 0)
		return;
	if (mem32 < pref + PCISLOT_PREF_LEN && pref < mem32 + PCISLOT_MEM32_LEN) {
		um_log("pci-slot: mem32 and pref windows overlap: slot stays empty");
		return;
	}
	if (um_physmem_base() < (1ull << 32)) {
		um_log("pci-slot: guest RAM starts below 4 GiB (%#llx): no room for the windows, slot stays empty",
		    (unsigned long long)um_physmem_base());
		return;
	}
	char gb[4], rb[256];
	struct umpci_open_opts oo = { 0, NULL, UMPCI_PROTO_OURS, 0, NULL, NULL, 0, 0, -1, 0, 0, 0 };
	if (um_opt_kv(o, "gpu", gb, sizeof(gb))) {
		if (strcmp(gb, "0") && strcmp(gb, "1")) {
			um_log("pci-slot: gpu=%s refused (0 or 1): slot stays empty", gb);
			return;
		}
		oo.gpu = gb[0] == '1';
	}
	if (um_opt_kv(o, "render", rb, sizeof(rb))) {
		if (!oo.gpu) {
			um_log("pci-slot: render= needs gpu=1: slot stays empty");
			return;
		}
		oo.render = rb;
	}
	char wb[4];
	if (um_opt_kv(o, "wsl", wb, sizeof(wb))) {
		if (umpci_wsl_key(wb, &oo.wsl) != 0 || (oo.wsl && !oo.gpu)) {
			um_log("pci-slot: wsl=%s refused (0 or 1; 1 needs gpu=1): slot stays empty", wb);
			return;
		}
	}
	char pb[16], sb[16];
	if (um_opt_kv(o, "proto", pb, sizeof(pb))) {
		if (strcmp(pb, "vfio-user") != 0) {
			um_log("pci-slot: proto=%s refused (vfio-user, or leave it out): slot stays empty", pb);
			return;
		}
		oo.proto = UMPCI_PROTO_VFU;
	}
	if (um_opt_kv(o, "start_ms", sb, sizeof(sb))) {
		char *e = NULL;
		const unsigned long x = strtoul(sb, &e, 10);
		if (!oo.proto || !e || *e || x < 1 || x > 30000) {
			um_log("pci-slot: start_ms=%s refused (1..30000, with proto=vfio-user): slot stays empty", sb);
			return;
		}
		oo.start_ms = (uint32_t)x;
	}
	char ib[4];
	if (um_opt_kv(o, "pic", ib, sizeof(ib))) {
		if ((strcmp(ib, "0") && strcmp(ib, "1")) || (ib[0] == '1' && !oo.proto)) {
			um_log("pci-slot: pic=%s refused (0 or 1; 1 needs proto=vfio-user): slot stays empty", ib);
			return;
		}
		oo.pic = ib[0] == '1';
	}
	char cb[4096], db[4096];                /* a value of 4095 bytes or more may be cut (um_opt_kv): refused */
	if (um_opt_kv(o, "cache", cb, sizeof(cb))) {
		if (cb[0] != '/' || strlen(cb) >= sizeof(cb) - 1) {
			um_log("pci-slot: cache=%.64s refused (an absolute path): slot stays empty", cb);
			return;
		}
		oo.cache = cb;
	}
	if (um_opt_kv(o, "drv", db, sizeof(db))) {
		if (db[0] != '/' || strlen(db) >= sizeof(db) - 1) {
			um_log("pci-slot: drv=%.64s refused (an absolute path): slot stays empty", db);
			return;
		}
		oo.drv = db;
	}
	char rab[4];
	if (um_opt_kv(o, "guestram", rab, sizeof(rab))) {
		if (strcmp(rab, "0") && strcmp(rab, "1")) {
			um_log("pci-slot: guestram=%s refused (0 or 1): slot stays empty", rab);
			return;
		}
		if (rab[0] == '1') {
			if (!oo.gpu || oo.proto != UMPCI_PROTO_VFU) {
				um_log("pci-slot: guestram=1 needs gpu=1 and proto=vfio-user: slot stays empty");
				return;
			}
			/* all of the guest's RAM, file offset 0 (mem/mem.c): the device can read and write every page of it */
			oo.ram_fd = um_physmem_fd();
			oo.ram_pa = um_physmem_base();
			oo.ram_off = 0;
			oo.ram_len = um_physmem_size();
			/* the device will hold the file: it must not add seals to it (a write seal would stop every new
			   mapping of guest RAM, the host's and the stubs'). Nothing seals it later (mem.c seals it once) */
			if (fcntl(oo.ram_fd, F_ADD_SEALS, F_SEAL_SEAL) != 0) {
				um_log("pci-slot: guestram=1: the guest RAM file cannot be sealed against new seals (%s): slot "
				    "stays empty", strerror(errno));
				return;
			}
		}
	}
	const int has_arg = um_opt_kv(o, "arg", arg, sizeof(arg));
	char *argv[3] = { dev, has_arg ? arg : NULL, NULL };
	const int rc = umpci_slot_open_opts(&g_slot, argv, &oo);
	if (rc != 0) {
		um_log("pci-slot: device %s did not start or sent no valid HELLO (%d): slot stays empty", dev, rc);
		return;
	}
	g_slot.limit_ms = limit;                /* before any access: the ops are not installed yet */
	g_line = um_dev_reserve_line();
	if (g_line == 0) {
		um_log("pci-slot: no free irq line: slot stays empty");
		umpci_slot_close(&g_slot);
		return;
	}
	/* the memory BAR, at the PCI memory window's base, or left out with one log line */
	const char *no_mem = NULL;
	uint64_t wpa = 0, wsz = 0;
	if (g_slot.memfd_map != NULL) {
		int arc = 0;
		if (!um_pcimem_ip_ok())
			no_mem = "fast mode without XNU_UM_INPROC_PCIMEM=1 (no in-process mapping of it)";
		else if (!um_pcimem_reserved(&wpa, &wsz))
			no_mem = "no PCI memory window was reserved";
		else if (g_slot.memfd_len > wsz)
			no_mem = "larger than the PCI memory window";
		else if (mem32 < wpa + wsz && wpa < mem32 + PCISLOT_MEM32_LEN)
			no_mem = "mem32= overlaps the PCI memory window";
		else if ((arc = um_pcimem_attach(g_slot.memfd, g_slot.memfd_len)) != 0)
			no_mem = "mapping it at the window failed";
		if (no_mem)
			um_log("pci-slot: memory BAR%u (%llu MiB) not offered: %s (%d)", g_slot.hello.memfd_bar,
			    (unsigned long long)(g_slot.memfd_len >> 20), no_mem, arc);
		if (arc != 0) {
			/* a failed later map (e.g. FUTURE_WRITE added after our checks) ends the slot */
			um_log("pci-slot: the memory BAR's map failed: slot closed, stays empty");
			umpci_slot_close(&g_slot);
			return;
		}
	}
	if (g_slot.memfd_map != NULL && !no_mem) {
		umpci_info_build(&g_slot, mem32, PCISLOT_MEM32_LEN, wpa, wsz, wpa, g_line, &g_info);
		if (um_ip_on)
			g_info.flags |= UM_PCI_SLOT_IPMEM;
		__atomic_store_n(&g_slot.bar2_offered, 1, __ATOMIC_RELEASE);
	} else {
		umpci_info_build(&g_slot, mem32, PCISLOT_MEM32_LEN, pref, PCISLOT_PREF_LEN, 0, g_line, &g_info);
		g_info.memfd_pa = 0;
		g_info.memfd_len = 0;
		for (uint32_t b = 0; b < UM_PCI_BARS; b++) {
			if (g_info.bar_flags[b] & UM_PCI_BAR_MEMORY) {
				g_info.bar_size[b] = 0;
				g_info.bar_flags[b] = 0;
			}
		}
	}
	/* the reader thread already runs: a vector raised before this only sets its bit, and later ones find the mask
	   nonempty and do not kick either; the kernel takes once after it registers the line's handler, which empties
	   the mask and re-arms the kick */
	__atomic_store_n(&g_slot.on_msi, pcislot_on_msi, __ATOMIC_RELEASE);
	ops->pci_slot_info = op_pci_slot_info;
	ops->pci_mmio = op_pci_mmio;
	ops->pci_msi_take = op_pci_msi_take;
	__atomic_store_n(&g_on, 1, __ATOMIC_RELEASE);
	(void)um_exit_report_register(pcislot_exit_report);
	if (g_slot.pic_map != NULL) {
		const int bar = g_slot.memfd_map != NULL && !no_mem;   /* the memory BAR the guest sees */
		const struct um_picture pp = { .fd = g_slot.pic_fd, .efd = g_slot.pic_efd, .hefd = g_slot.pic_hefd,
			.map = g_slot.pic_map, .size = UMPIC_SIZE, .bar_fd = bar ? g_slot.memfd : -1,
			.bar_off = bar ? g_slot.memfd_off : 0, .bar_len = bar ? g_slot.memfd_len : 0 };
		if (um_picture_set(&pp) == 0)
			um_log("pci-slot: pic=1: picture memory %llu MiB (%u buffers of at most %ux%u, cursor %ux%u) as the "
			    "device's fd %d, its wake eventfds as fds %d and %d, for --display pic=1; a scanout in the memory "
			    "BAR is %s", (unsigned long long)(UMPIC_SIZE >> 20), UMPIC_NBUF, UMPIC_MAX_W, UMPIC_MAX_H,
			    UMPIC_CURSOR_MAX, UMPIC_CURSOR_MAX, UMPIC_FD, UMPIC_EVFD, UMPIC_HEVFD,
			    bar ? "read in place" : "not shown (no memory BAR)");
		else
			um_log("pci-slot: pic=1: the picture memory could not be registered: the display will not show it");
	}
	if (g_slot.ram_given)
		um_log("pci-slot: guestram=1: the device holds all guest RAM (%llu MiB), read and write: it can read and "
		    "change any of the guest's memory", (unsigned long long)(g_slot.ram_given >> 20));
	um_log("pci-slot: slot 0 %04x:%04x, %u vectors, irq line %u, mem32 +256 MiB, pref +1 GiB%s, memory BAR %llu MiB "
	    "(write-back), limit %u ms", g_info.vendor, g_info.device, g_info.vectors, g_line,
	    g_info.memfd_len ? " (the memory BAR's window)" : "", (unsigned long long)(g_info.memfd_len >> 20), limit);
}
/* 90: before skas (100), so every stub inherits the memory BAR's memfd */
UM_HOST_MODULE(pcislot, 90, pcislot_install);
