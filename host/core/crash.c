/*
 * xnu-um host runtime: host-text ranges (for IRQ deferral) and synchronous fault handling.
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#define _GNU_SOURCE
#include "loader.h"
#include "os.h"
#include "runtime_int.h"
#include <dlfcn.h>
#include <elf.h>
#include <errno.h>
#include <execinfo.h>
#include <fcntl.h>
#include <pthread.h>
#include <link.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/auxv.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <time.h>
#include <unistd.h>

#define MAX_HT 64
static struct { uint64_t lo, hi; } g_ht[MAX_HT];
static unsigned g_nht;

static void add_ht(uint64_t lo, uint64_t hi)
{
	for (unsigned i = 0; i < g_nht; i++)
		if (g_ht[i].lo == lo)
			return;
	if (g_nht < MAX_HT) {
		g_ht[g_nht].lo = lo;
		g_ht[g_nht].hi = hi;
		g_nht++;
	}
}

static int phdr_cb(struct dl_phdr_info *info, size_t sz, void *d)
{
	(void)sz; (void)d;
	for (int i = 0; i < info->dlpi_phnum; i++) {
		const ElfW(Phdr) *p = &info->dlpi_phdr[i];
		if (p->p_type == PT_LOAD && (p->p_flags & PF_X))
			add_ht(info->dlpi_addr + p->p_vaddr, info->dlpi_addr + p->p_vaddr + p->p_memsz);
	}
	return 0;
}

void um_host_text_init(void)
{
	dl_iterate_phdr(phdr_cb, NULL);
	const ElfW(Ehdr) *vdso = (const ElfW(Ehdr) *)getauxval(AT_SYSINFO_EHDR);
	if (vdso) {
		const ElfW(Phdr) *ph = (const ElfW(Phdr) *)((const uint8_t *)vdso + vdso->e_phoff);
		uint64_t load = 0;
		for (int i = 0; i < vdso->e_phnum; i++)
			if (ph[i].p_type == PT_LOAD) {
				load = (uint64_t)(uintptr_t)vdso - ph[i].p_vaddr + ph[i].p_offset;
				break;
			}
		for (int i = 0; i < vdso->e_phnum; i++)
			if (ph[i].p_type == PT_LOAD && (ph[i].p_flags & PF_X))
				add_ht(load + ph[i].p_vaddr, load + ph[i].p_vaddr + ph[i].p_memsz);
	}
}

int um_addr_is_host_text(uint64_t pc)
{
	for (unsigned i = 0; i < g_nht; i++)
		if (pc >= g_ht[i].lo && pc < g_ht[i].hi)
			return 1;
	return 0;
}

/* one crash report per process: um_crash_claim / um_crash_wait are in abort.c */

/* async-signal-safe formatting for the SIGABRT handler (no stdio) */
static size_t put_s(char *b, size_t k, size_t cap, const char *s)
{
	while (s && *s && k + 1 < cap)
		b[k++] = *s++;
	return k;
}

static size_t put_u(char *b, size_t k, size_t cap, uint64_t v, int hex)
{
	char t[24];
	int n = 0;
	do {
		unsigned d = (unsigned)(v % (hex ? 16u : 10u));
		t[n++] = (char)(d < 10 ? '0' + d : 'a' + d - 10);
		v /= hex ? 16u : 10u;
	} while (v && n < (int)sizeof(t));
	if (hex)
		k = put_s(b, k, cap, "0x");
	while (n && k + 1 < cap)
		b[k++] = t[--n];
	return k;
}

static size_t put_i(char *b, size_t k, size_t cap, int64_t v)
{
	if (v < 0) {
		k = put_s(b, k, cap, "-");
		return put_u(b, k, cap, (uint64_t)(-(v + 1)) + 1, 0);
	}
	return put_u(b, k, cap, (uint64_t)v, 0);
}

/* ---------------- faults ---------------- */

#define MAX_HOOKS 8
static um_fault_hook_t g_hooks[MAX_HOOKS];
static _Atomic unsigned g_nhooks;

void um_add_fault_hook(um_fault_hook_t h)
{
	unsigned n = atomic_load(&g_nhooks);
	if (n < MAX_HOOKS) {
		g_hooks[n] = h;
		atomic_store(&g_nhooks, n + 1);
	}
}

#ifdef __x86_64__
extern __thread struct ipp *um_ip_self;   /* inproc.c, linked on x86_64 only (NULL outside fast mode) */
#endif
static void describe(const char *what, uint64_t a)
{
	char buf[512];
#ifdef __x86_64__
	if (um_ip_self) {                /* a guest process has no symbol tables mapped: the address only */
		const int k = snprintf(buf, sizeof(buf), "  %s %#llx%s\n", what, (unsigned long long)a, um_addr_is_host_text(a) ? " (host code)" : "");
		(void)!write(2, buf, (size_t)k);
		return;
	}
#endif
	struct um_image *im = um_image_for_addr(a);
	uint64_t off = 0;
	const char *s = im ? um_image_addr_to_sym(im, a, &off) : NULL;
	int n;
	Dl_info di;
	if (im)
		n = snprintf(buf, sizeof(buf), "  %s %#llx = %s+%#llx (%s, vm %#llx)\n", what, (unsigned long long)a,
		             s ? s : "?", (unsigned long long)off, im->path, (unsigned long long)(a - im->slide));
	else if (dladdr((void *)(uintptr_t)a, &di) && di.dli_fname && di.dli_fbase)
		/* host code or a loaded library (the Vulkan driver, libc): file + offset, for addr2line -e FILE */
		n = snprintf(buf, sizeof(buf), "  %s %#llx = %s+%#llx (%s+%#llx)\n", what, (unsigned long long)a,
		             di.dli_sname ? di.dli_sname : "?",
		             (unsigned long long)(di.dli_saddr ? a - (uint64_t)(uintptr_t)di.dli_saddr : 0), di.dli_fname,
		             (unsigned long long)(a - (uint64_t)(uintptr_t)di.dli_fbase));
	else
		n = snprintf(buf, sizeof(buf), "  %s %#llx%s\n", what, (unsigned long long)a,
		             um_addr_is_host_text(a) ? " (host code)" : "");
	write(2, buf, (size_t)n);
}

static int safe_read(uint64_t addr, void *buf, size_t len);

/* faults nested in this handler on one thread (SA_NODEFER: a fault in a hook or in the kfault redirect re-enters
   at once). Before this guard, a fault loop ran until the alternate stack overflowed, and then the kernel killed the
   VM with no report. Depth counts handler frames in progress, so a kfault upcall that resolves and faults again later
   starts at 1 again. */
static __thread int t_fault_depth;

static void fault_handler_body(int sig, siginfo_t *si, void *uc);

static void fault_handler(int sig, siginfo_t *si, void *uc)
{
	if (++t_fault_depth > 3) {
		char m[160];
		int k = snprintf(m, sizeof(m), "\nxnu-um: recursive fault (depth %d): signal %d code %d addr %p pc %#llx tid %ld\n",
		                 t_fault_depth, sig, si->si_code, si->si_addr, (unsigned long long)um_arch_uc_pc(uc),
		                 (long)syscall(SYS_gettid));
		if (k > 0)
			(void)!write(2, m, (size_t)k);
		_exit(128 + sig);
	}
	fault_handler_body(sig, si, uc);
	t_fault_depth--;
}

void um_fault_entry(int sig, siginfo_t *si, void *uc);
void um_fault_entry(int sig, siginfo_t *si, void *uc) { fault_handler(sig, si, uc); }

static void fault_handler_body(int sig, siginfo_t *si, void *uc)
{
	/* a file-backed image range (loader/imgcache.c): the file under it was truncated or replaced in place */
	const char *bus_file = sig == SIGBUS ? um_filemap_find((uint64_t)(uintptr_t)si->si_addr) : NULL;
	if (bus_file) {
		char m[768];
		int l = snprintf(m, sizeof(m), "\nxnu-um: kernel image file truncated/replaced under running VM: %s "
		                 "(SIGBUS at %p on vCPU %d). Replace images with a temp file + mv, never in place; with the "
		                 "snapshot cache (XNU_UM_IMGCACHE) running VMs map a private read-only copy.\n",
		                 bus_file, si->si_addr, (int)um_cpu_self());
		write(2, m, (size_t)l);
		_exit(75);
	}
	unsigned n = atomic_load(&g_nhooks);
	for (unsigned i = 0; i < n; i++)
		if (g_hooks[i](sig, si, uc))
			return;
#if defined(__aarch64__)
	if (sig == SIGTRAP && um_arch_trap_ret(uc))
		return;
#endif
	/* of kernel code: on the interrupted kernel stack to the kernel's kfault (a page of kernel VA) or ktrap (#UD, #BP,
	   #DE) */
	struct os_fault f;
	if (os_fault_of(sig, si, uc, &f)) {
#if defined(__aarch64__)
		const uint64_t pc = um_arch_uc_pc(uc);   /* it may read the instruction, so only where there is one */
		if (f.kind == OS_FAULT_MEMORY && !um_addr_is_host_text(pc) && (um_image_for_addr(pc) || um_kva_is_kernel(pc)))
			f.access = (int)um_arch_fault_access(uc, si);
#endif
		if (um_kernel_fault(uc, &f))
			return;
	}
	int claim = um_crash_claim();
	if (claim == 2) {
		static const char m[] = "xnu-um: fault while dumping a fault\n";
		write(2, m, sizeof(m) - 1);
		_exit(128 + sig);
	}
	if (claim == 0) {   /* another thread is writing the crash report */
		char m[200];
		size_t q = put_s(m, 0, sizeof(m), "\nxnu-um: fatal signal ");
		q = put_i(m, q, sizeof(m), sig);
		q = put_s(m, q, sizeof(m), " on vCPU ");
		q = put_i(m, q, sizeof(m), (int)um_cpu_self());
		q = put_s(m, q, sizeof(m), " pc ");
		q = put_u(m, q, sizeof(m), um_arch_uc_pc(uc), 1);
		q = put_s(m, q, sizeof(m), " while another thread reports a crash; this thread waits\n");
		(void)!write(2, m, q);
		um_crash_wait(128 + sig);
	}
	char buf[256];
	/* say whose fault it is. A pc in guest kernel text is a guest kernel bug that the kfault/ktrap upcalls did
	   not take (for example a NULL dereference); anything else is a host bug. The thread name points at the backend
	   (vcpuN, umdisp-vsync, um-helper-sup, llvmpipe-N, skas-*) */
	uint64_t fpc = um_arch_uc_pc(uc);
	int guest = !um_addr_is_host_text(fpc) && (um_image_for_addr(fpc) || um_kva_is_kernel(fpc));
	char tn[20] = "?";
	prctl(PR_GET_NAME, (unsigned long)tn, 0, 0, 0);
	int k = snprintf(buf, sizeof(buf), "\nxnu-um: fatal signal %d (%s) code %d addr %p on vCPU %d, thread %ld '%s': %s\n",
	                 sig, strsignal(sig), si->si_code, si->si_addr, (int)um_cpu_self(), (long)syscall(SYS_gettid), tn,
	                 guest ? "GUEST KERNEL fault (pc in kernel text; a guest bug, not a host crash)" : "HOST fault");
	write(2, buf, (size_t)k);
	if (si->si_code <= 0) {   /* SI_USER, SI_TKILL, SI_QUEUE: sent, not a fault */
		k = snprintf(buf, sizeof(buf), "xnu-um: signal sent by pid %d uid %d (not a fault)\n", (int)si->si_pid,
		             (int)si->si_uid);
		write(2, buf, (size_t)k);
	}
	um_arch_dump(uc);
	describe("pc", um_arch_uc_pc(uc));
	describe("fault", (uint64_t)(uintptr_t)si->si_addr);
	{
		char hb[160];
		if (um_hstack_describe((uint64_t)(uintptr_t)si->si_addr, hb, sizeof(hb))) {
			int hk = snprintf(buf, sizeof(buf), "xnu-um: %s\n", hb);
			if (hk > 0) (void)!write(2, buf, (size_t)hk);
		}
	}
	if (um_arch_uc_pc(uc) == (uint64_t)(uintptr_t)si->si_addr) {
		/* instruction-fetch fault (jump/call through a bad pointer, e.g. NULL): the frame chain starts
		   at the caller's caller, so name the immediate caller from the return address */
		uint64_t ra = 0;
#if defined(__x86_64__)
		if (safe_read(um_arch_uc_sp(uc), &ra, sizeof(ra)))
			ra = 0;
#else
		ra = ((ucontext_t *)uc)->uc_mcontext.regs[30] & 0x0000ffffffffffffull;
#endif
		if (ra)
			describe("caller", ra);
	}
	/* walk the frame-pointer chain of the faulting context (kernel images keep frame pointers) */
	uint64_t fp;
#if defined(__x86_64__)
	fp = (uint64_t)((ucontext_t *)uc)->uc_mcontext.gregs[REG_RBP];
#else
	fp = ((ucontext_t *)uc)->uc_mcontext.regs[29];
#endif
	um_backtrace(fp, um_arch_uc_sp(uc), 24);
	um_kernel_logs_dump();
	um_crash_flush_console();
	_exit(128 + sig);
}

/* frame-pointer walk from fp; frames stay in [sp, sp + 64 MiB) (one kernel or host stack), except that up to two stack
   switches are followed (um_host_abort runs on the hostops host stack, hstack.c, and its caller chain continues
   on the vCPU's kernel stack; the ap4 vCPU 1 backtrace stopped after the 2 host frames). Frames are read with
   safe_read, so a bad link ends the walk instead of faulting. */
void um_backtrace(uint64_t fp, uint64_t sp, int max)
{
	int sw = 0;
	for (int depth = 0; depth < max && fp && !(fp & 7); depth++) {
		uint64_t f[2];
		if (fp < sp || fp > sp + (64u << 20)) {
			if (depth == 0 || sw >= 2)
				break;
			sw++;
			sp = fp;
		}
		if (safe_read(fp, f, sizeof(f)))
			break;
		uint64_t ret = f[1];
#if defined(__aarch64__)
		ret &= 0x0000ffffffffffffull; /* strip PAC */
#endif
		if (!ret)
			break;
		describe("frame", ret);
		if (f[0] <= fp) {
			if (!f[0] || (f[0] & 7) || sw >= 2)
				break;
			sw++;
			sp = f[0];
		}
		fp = f[0];
	}
}

/* ---- kernel in-memory logs (XNU debug_buf = panic/paniclog text, msgbuf = printf/kprintf ring) ---- */
struct um_image *um_kernel_image;

/* Fault-free copies to/from possibly unmapped memory (async-signal-safe). process_vm_readv/writev
   normally; where they are missing (ENOSYS, e.g. qemu-user) bounce through a pipe: read()/write()
   on a bad address fail with EFAULT instead of raising a signal. len must fit in a pipe (<= 64 KiB). */
static int pipe_copy(void *dst, const void *src, size_t len)
{
	int fd[2];
	if (len > 65536 || syscall(SYS_pipe2, fd, O_CLOEXEC))
		return -1;
	int ok = write(fd[1], src, len) == (ssize_t)len && read(fd[0], dst, len) == (ssize_t)len;
	close(fd[0]);
	close(fd[1]);
	return ok ? 0 : -1;
}

static int safe_read(uint64_t addr, void *buf, size_t len)
{
	struct iovec l = { buf, len }, r = { (void *)(uintptr_t)addr, len };
	long n = syscall(SYS_process_vm_readv, getpid(), &l, 1UL, &r, 1UL, 0UL);
	if (n < 0 && errno == ENOSYS)
		return pipe_copy(buf, (const void *)(uintptr_t)addr, len);
	return n == (long)len ? 0 : -1;
}

int um_safe_write(uint64_t addr, const void *buf, size_t len)
{
	int saved = errno;
	struct iovec l = { (void *)(uintptr_t)buf, len }, r = { (void *)(uintptr_t)addr, len };
	long n = syscall(SYS_process_vm_writev, getpid(), &l, 1UL, &r, 1UL, 0UL);
	int rc = n == (long)len ? 0 : -1;
	if (n < 0 && errno == ENOSYS)
		rc = pipe_copy((void *)(uintptr_t)addr, buf, len);
	errno = saved;
	return rc;
}

static void write_clean(const char *p, size_t n)
{
	char out[512];
	size_t k = 0;
	for (size_t i = 0; i < n; i++) {
		char c = p[i];
		if (!c)
			continue;
		out[k++] = (c == '\n' || c == '\t' || (c >= 0x20 && c < 0x7f)) ? c : '.';
		if (k == sizeof(out)) {
			write(2, out, k);
			k = 0;
		}
	}
	if (k)
		write(2, out, k);
}

static void dump_tail(const char *title, uint64_t base, uint64_t len)
{
	static char buf[4096];
	if (!base || !len)
		return;
	uint64_t n = len > sizeof(buf) ? sizeof(buf) : len;
	if (safe_read(base + len - n, buf, n))
		return;
	char h[96];   /* no stdio: the SIGABRT handler calls this */
	size_t k = put_s(h, 0, sizeof(h), "--- kernel ");
	k = put_s(h, k, sizeof(h), title);
	k = put_s(h, k, sizeof(h), " (last ");
	k = put_u(h, k, sizeof(h), n, 0);
	k = put_s(h, k, sizeof(h), " bytes) ---\n");
	write(2, h, k);
	write_clean(buf, n);
	write(2, "\n--- end ---\n", 13);
}

void um_kernel_logs_dump(void)
{
	struct um_image *k = um_kernel_image;
	if (!k)
		return;
	uint64_t a, base = 0, ptr = 0;
	if ((a = um_image_sym(k, "_debug_buf_base")) && !safe_read(a, &base, 8) &&
	    (a = um_image_sym(k, "_debug_buf_ptr")) && !safe_read(a, &ptr, 8) && ptr > base && ptr - base < (16u << 20))
		dump_tail("debug_buf", base, ptr - base);
	/* struct msgbuf { int magic, size, bufx, bufr; char *bufc; } (bsd/sys/msgbuf.h) */
	uint64_t mp = 0;
	struct { int32_t magic, size, bufx, bufr; uint64_t bufc; } mb;
	if ((a = um_image_sym(k, "_msgbufp")) && !safe_read(a, &mp, 8) && mp && !safe_read(mp, &mb, sizeof(mb)) &&
	    mb.magic == 0x063061 && mb.size > 0 && mb.bufx >= 0 && mb.bufx < mb.size) {
		static char ring[8192];
		uint64_t n = (uint64_t)mb.size < sizeof(ring) ? (uint64_t)mb.size : sizeof(ring);
		/* oldest-to-newest: last n bytes ending at bufx */
		uint64_t start = ((uint64_t)mb.bufx + (uint64_t)mb.size - n) % (uint64_t)mb.size;
		uint64_t first = (uint64_t)mb.size - start < n ? (uint64_t)mb.size - start : n;
		int any = 0;
		if (!safe_read(mb.bufc + start, ring, first) && !safe_read(mb.bufc, ring + first, n - first))
			for (uint64_t i = 0; i < n && !any; i++)
				any = ring[i] != 0;
		if (any) {
			write(2, "--- kernel msgbuf ---\n", 22);
			write_clean(ring, n);
			write(2, "\n--- end ---\n", 13);
		}
	}
}

/* ---- state dump of every vCPU: kill -USR2 <pid> (or timeout -s USR2) ---- */
static _Atomic int g_dump_ack;

static void vcpu_dump_handler(int sig, siginfo_t *si, void *uc)
{
	(void)sig; (void)si;
	char buf[96], tn[20] = "?";
	prctl(PR_GET_NAME, (unsigned long)tn, 0, 0, 0);
	tn[sizeof(tn) - 1] = 0;
	int n = strncmp(tn, "um-kb", 5) ? snprintf(buf, sizeof(buf), "\n--- vCPU %d state ---\n", (int)um_cpu_self())
	        : snprintf(buf, sizeof(buf), "\n--- shape B half tid %ld (slot %d) state ---\n", (long)syscall(SYS_gettid),
	                   (int)um_cpu_self());
	write(2, buf, (size_t)n);
	um_arch_dump(uc);
	describe("pc", um_arch_uc_pc(uc));
	uint64_t fp;
#if defined(__x86_64__)
	fp = (uint64_t)((ucontext_t *)uc)->uc_mcontext.gregs[REG_RBP];
#else
	fp = ((ucontext_t *)uc)->uc_mcontext.regs[29];
#endif
	um_backtrace(fp, um_arch_uc_sp(uc), 24);
	atomic_store(&g_dump_ack, 1);
}

/* shape B halves: every thread of this process named um-kb (at most 64 dumped), same handler as a vCPU. Raw
   syscalls only (signal context). */
static void dump_halves(void)
{
	int d = open("/proc/self/task", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	if (d < 0)
		return;
	static char db[4096];
	int done = 0;
	long nr;
	while (done < 64 && (nr = syscall(SYS_getdents64, d, db, sizeof(db))) > 0) {
		for (long o = 0; o < nr && done < 64;) {
			struct { uint64_t ino; int64_t off; unsigned short len; unsigned char type; char name[]; } *e = (void *)(db + o);
			o += e->len;
			int tid = atoi(e->name);
			if (tid <= 0)
				continue;
			char pth[64], cm[20] = { 0 };
			snprintf(pth, sizeof(pth), "/proc/self/task/%d/comm", tid);
			int f = open(pth, O_RDONLY | O_CLOEXEC);
			if (f < 0)
				continue;
			long k = read(f, cm, sizeof(cm) - 1);
			close(f);
			if (k < 5 || strncmp(cm, "um-kb", 5))
				continue;
			done++;
			atomic_store(&g_dump_ack, 0);
			if (syscall(SYS_tgkill, getpid(), tid, SIGRTMIN + 4))
				continue;
			for (int i = 0; i < 500 && !atomic_load(&g_dump_ack); i++) { /* <= 0.5 s per half */
				struct timespec ts = { 0, 1000000 };
				nanosleep(&ts, NULL);
			}
		}
	}
	close(d);
	if (done)
		um_kb_mem_stats();
}

static void dump_all_handler(int sig, siginfo_t *si, void *uc)
{
	(void)si; (void)uc;
	/* one dump at a time: timeout(1) sends SIGTERM to the child and again to its process group, and
	   two concurrent dumps interleave their output */
	static _Atomic int dumping;
	if (atomic_exchange(&dumping, 1))
		return;
	static const char m[] = "\nxnu-um: state dump requested (SIGUSR2/SIGTERM)\n";
	write(2, m, sizeof(m) - 1);
	for (uint32_t c = 0; c < um_ncpus(); c++) {
		int tid = um_cpu_tid(c);
		if (!tid)
			continue;
		atomic_store(&g_dump_ack, 0);
		if (syscall(SYS_tgkill, getpid(), tid, SIGRTMIN + 4))
			continue;
		for (int i = 0; i < 2000 && !atomic_load(&g_dump_ack); i++) { /* <= 2 s per vCPU */
			struct timespec ts = { 0, 1000000 };
			nanosleep(&ts, NULL);
		}
	}
	dump_halves();
	um_cpu_irq_dump();
	um_cpu_stats();
	um_kernel_logs_dump();
	if (sig == SIGTERM)
		_exit(124);
	atomic_store(&dumping, 0);
}

/* a core dump reads every mapping it includes, and a read of a hole in a MAP_SHARED memfd allocates the page,
   so a dump of this process (guest RAM + slide + GPU windows + every SKAS mailbox, all sparse memfds) charges them all
   to the container at once, which ends in an OOM kill at shutdown (EXIT=137). A 64 MiB sparse memfd mapping is fully
   allocated by a default dump, 4 KiB with
   coredump_filter 0x31. Memfd mappings count as anonymous shared (filter bit 1), so drop that bit; private memory,
   ELF headers and private huge pages stay in the core. Inherited by the stubs, the zygote and helpers.
   XNU_UM_CORE_SHARED=1 keeps the kernel default. */
static void core_policy(void)
{
	const char *e = getenv("XNU_UM_CORE_SHARED");
	if (e && *e == '1')
		return;
	int fd = open("/proc/self/coredump_filter", O_WRONLY | O_CLOEXEC);
	if (fd < 0 || write(fd, "0x31", 4) != 4)
		um_log("coredump_filter: %s (a crash dump may allocate the sparse memory windows)", strerror(errno));
	if (fd >= 0)
		close(fd);
}

/* SIGABRT (a host assert(), a libc heap check, abort() in a backend). Before this, a host abort exited 134
   with the default action: the same status as um_host_abort's guest panic exit, and no report. Async-signal-safe
   only: write(2), syscalls, a stdio-free formatter, backtrace() (warmed up at init, so its first-call dlopen of the
   unwinder does not happen here; glibc marks backtrace_symbols_fd AS-safe) and the kernel log dump (safe_read,
   symbol-table lookups). It then re-raises with the default action, so the exit status stays 134 and a core dump,
   when enabled, follows the filter. */
static void abort_handler(int sig, siginfo_t *si, void *uc)
{
	(void)uc;
	char b[512], tn[20] = "?";
	int claim = um_crash_claim();
	prctl(PR_GET_NAME, (unsigned long)tn, 0, 0, 0);
	tn[sizeof(tn) - 1] = 0;
	size_t k = put_s(b, 0, sizeof(b), "\nxnu-um: HOST ABORT: SIGABRT on thread ");
	k = put_i(b, k, sizeof(b), (long)syscall(SYS_gettid));
	k = put_s(b, k, sizeof(b), " '");
	k = put_s(b, k, sizeof(b), tn);
	k = put_s(b, k, sizeof(b), "', vCPU ");
	k = put_i(b, k, sizeof(b), (int)um_cpu_self());
	if (si->si_code <= 0) {
		k = put_s(b, k, sizeof(b), ", sent by pid ");
		k = put_i(b, k, sizeof(b), si->si_pid);
		k = put_s(b, k, sizeof(b), si->si_pid == getpid() ? " (this process: abort/assert)" : " (another process)");
	}
	int ext = si->si_code <= 0 && si->si_pid != getpid();
	k = put_s(b, k, sizeof(b), claim == 0 ? "; another thread reports a crash, this thread waits\n"
	                           : ext ? "; sent from outside (kill -ABRT), not a host or guest bug\n"
	                                 : "; a host bug, not a guest panic: libc's message, if any, is above\n");
	(void)!write(2, b, k);
	if (claim == 0)
		um_crash_wait(128 + sig);
	if (claim == 1) {
		void *fr[32];
		int n = backtrace(fr, 32);
		static const char m[] = "xnu-um: host backtrace (addr2line -e FILE OFFSET):\n";
		(void)!write(2, m, sizeof(m) - 1);
		backtrace_symbols_fd(fr, n, 2);
		um_kernel_logs_dump();
		um_crash_flush_console();
		k = put_s(b, 0, sizeof(b), "xnu-um: HOST ABORT (SIGABRT) on thread '");
		k = put_s(b, k, sizeof(b), tn);
		k = put_s(b, k, sizeof(b), "' (exit 134): report above\n");
		(void)!write(2, b, k);
	}
	struct sigaction dfl;
	memset(&dfl, 0, sizeof(dfl));
	dfl.sa_handler = SIG_DFL;
	sigemptyset(&dfl.sa_mask);
	sigaction(SIGABRT, &dfl, NULL);
	sigset_t s;
	sigemptyset(&s);
	sigaddset(&s, SIGABRT);
	pthread_sigmask(SIG_UNBLOCK, &s, NULL);
	raise(SIGABRT);
	_exit(128 + sig);
}

void um_crash_handlers_init(void)
{
	core_policy();
	{   /* warm up backtrace() outside any signal handler (its first call loads the unwinder) */
		void *w[2];
		(void)backtrace(w, 2);
		struct sigaction ab;
		memset(&ab, 0, sizeof(ab));
		ab.sa_sigaction = abort_handler;
		ab.sa_flags = SA_SIGINFO | SA_ONSTACK;
		sigemptyset(&ab.sa_mask);
		sigaction(SIGABRT, &ab, NULL);
	}
	{   /* the calling (main) thread gets an alternate stack too (vCPU threads set their own, other threads get
	       one from core/hostthread.c): a stack overflow still reports */
		stack_t cur;
		if (!sigaltstack(NULL, &cur) && (cur.ss_flags & SS_DISABLE)) {
			void *p = mmap(NULL, 64 * 1024, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
			if (p != MAP_FAILED) {
				stack_t ss = { .ss_sp = p, .ss_size = 64 * 1024 };
				if (sigaltstack(&ss, NULL))
					munmap(p, 64 * 1024);
			}
		}
	}
	{
		struct sigaction sd;
		memset(&sd, 0, sizeof(sd));
		sd.sa_flags = SA_SIGINFO | SA_ONSTACK | SA_RESTART;
		sigemptyset(&sd.sa_mask);
		sd.sa_sigaction = vcpu_dump_handler;
		sigaction(SIGRTMIN + 4, &sd, NULL);
		sd.sa_sigaction = dump_all_handler;
		sigaction(SIGUSR2, &sd, NULL);
		if (getenv("XNU_UM_DUMP_ON_TERM")) /* e.g. under timeout(1): dump, then exit 124 */
			sigaction(SIGTERM, &sd, NULL);
	}
	static const int sigs[] = { SIGSEGV, SIGBUS, SIGILL, SIGFPE, SIGTRAP };
	struct sigaction sa;
	memset(&sa, 0, sizeof(sa));
	sa.sa_sigaction = fault_handler;
	sa.sa_flags = SA_SIGINFO | SA_ONSTACK | SA_NODEFER;
	sigemptyset(&sa.sa_mask);
	for (unsigned i = 0; i < sizeof(sigs) / sizeof(sigs[0]); i++)
		sigaction(sigs[i], &sa, NULL);
}
