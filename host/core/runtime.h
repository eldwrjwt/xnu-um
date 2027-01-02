/*
 * xnu-um host runtime: API for the other host modules (skas, hostfs, block, net, display, gpu, ...).
 * The kernel never sees this header; it only sees include/um/hostops.h.
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#ifndef UM_RUNTIME_H
#define UM_RUNTIME_H
#include <stddef.h>
#include <stdint.h>
#include <um/hostops.h>

/* ---------- module registration ----------
 * Every host module (one per directory under host/, e.g. host/user/skas, host/dev/hostfs) defines
 *
 *     static void my_install(struct um_hostops *ops) { ops->as_create = my_as_create; ... }
 *     UM_HOST_MODULE(skas, 100, my_install);
 *
 * in any of its .c files. main() collects all modules linked into the binary (linker section
 * "um_modules", no central list to edit), sorts them by priority (low first) and calls install()
 * after the runtime has filled every slot with its own implementation or an -ENOSYS stub and after
 * physmem/options are set up, but before the kernel image is loaded. A module overrides exactly
 * the slots it owns. install() may call um_opt_*(), um_physmem_*(), um_dev_register(), ... */
struct um_module {
	const char *name;
	int prio;
	void (*install)(struct um_hostops *ops);
};
#define UM_HOST_MODULE(name_, prio_, fn_) \
	__attribute__((used, section("um_modules"), aligned(8))) \
	static const struct um_module um_module_##name_ = { #name_, (prio_), (fn_) }

/* ---------- command line options ----------
 * Unknown "--name value" / "--name=value" options are kept for modules: --hostfs root=/srv/macos
 * gives um_opt_get("hostfs", 0) == "root=/srv/macos" (--fs is an alias of --hostfs).
 * Repeated options get increasing idx. */
const char *um_opt_get(const char *name, unsigned idx);
unsigned um_opt_count(const char *name);
/* "key=value[,key=value...]" helper: finds key in s, copies value to buf. 1 found, 0 not. */
int um_opt_kv(const char *s, const char *key, char *buf, size_t len);

/* ---------- errno ---------- */
/* Linux errno (positive) -> Darwin errno (positive). Unknown values map to EIO (5). */
int um_errno_linux_to_darwin(int linux_errno);
/* convenience: returns -(darwin errno) for a Linux errno, for int64_t hostops results */
static inline int64_t um_err(int linux_errno) { return -(int64_t)um_errno_linux_to_darwin(linux_errno); }
#define UM_DARWIN_ENOSYS 78
#define UM_DARWIN_EINVAL 22
#define UM_DARWIN_ENOMEM 12
#define UM_DARWIN_EPERM 1
#define UM_DARWIN_ENOENT 2

/* ---------- guest RAM ---------- */
int um_physmem_fd(void);              /* the memfd (not O_CLOEXEC: inherited by clone()d stubs) */
void *um_physmem_map(void);           /* == boot_info.physmap */
uint64_t um_physmem_base(void);       /* == boot_info.phys_base */
uint64_t um_physmem_size(void);
static inline void *um_phys_to_host(uint64_t pa) { return (uint8_t *)um_physmem_map() + (pa - um_physmem_base()); }
static inline uint64_t um_phys_fdoff(uint64_t pa) { return pa - um_physmem_base(); }
/* Host-reserved RAM (top of RAM, outside the range the kernel may allocate from; size --host-mem).
   For device rings/shared windows. Returns pa or 0 when exhausted. */
uint64_t um_phys_host_alloc(uint64_t size, uint64_t align);

/* ---------- DAX window (mem/dax.c): host files mapped read-only right above RAM ---------- */
#define UM_HAVE_DAX 1                                    /* host/user/skas/skas_module.c uses the window when set */
struct um_dax_ref { uint64_t id, foff, len;
	uint64_t xoff;                  /* offset of pa in its extent */ int fd;
	int own; };   /* id: unique per extent, never reused; own: the file is ours, so mincore tells the truth */
int um_dax_window(uint64_t *pa, uint64_t *size);         /* 1 if there is a window */
int64_t um_dax_map_fd(int fd, uint64_t off, uint64_t size, uint64_t *pa);  /* hfs_dax_map back end (dups fd) */
int64_t UM_HCALL um_dax_unmap(uint64_t pa, uint64_t size);        /* hfs_dax_unmap */
int um_dax_lookup(uint64_t pa, uint64_t len, struct um_dax_ref *r);       /* 0: found */
int64_t UM_HCALL um_dax_resident(uint64_t pa, uint32_t n, uint64_t *bits);        /* hostops_b.h dax_resident */
/* the pa-adjacent extents [pa, pa+len) runs through, from one lock hold: parts (1..max), -1 gap, -2 > max */
int um_dax_lookup_range(uint64_t pa, uint64_t len, struct um_dax_ref *r, uint32_t max);
/* slide window: guest-physical [pa, pa+size), RAM memfd at [memfd_off, memfd_off+size), linear in the physmap
   after the DAX window. 1 if there is a window (XNU_UM_SLIDE=0: none). host/user/skas/skas_module.c passes it to skas. */
#define UM_HAVE_SLIDE 1
int um_slide_window(uint64_t *pa, uint64_t *size, uint64_t *memfd_off);
/* phys_discard on slide-window pa punches those RAM-memfd pages (the kernel gives back a freed run);
   they read zero afterwards, and stubs that still map them see zero too (shared memfd mapping). */
int     um_slide_pa_in_window(uint64_t pa, uint64_t len);
int64_t um_slide_discard(uint64_t pa, uint64_t size);

/* GPU memory window : guest-physical, backed by its own memfd (never the RAM memfd), linear in
   the physmap after the slide window. um_gpu_window: the whole span (kernel part + host part), memfd offset =
   pa - *pa; 1 if present (XNU_UM_GPU_MB=0: none). um_gpu_kernel_window: the kernel allocator's part only (boot_ext).
   um_gpu_host_alloc: zero (never-touched memfd pages), from the host part (device shared windows); 0 if full or no window.
   um_gpu_discard: punch [pa, pa+size) out of the GPU memfd (phys_discard on window pa). This memfd, and nothing
   else of guest memory, is what a GPU helper process may receive. */
#define UM_HAVE_GPU_WINDOW 1
int      um_gpu_window(uint64_t *pa, uint64_t *size, int *memfd);
int      um_gpu_kernel_window(uint64_t *pa, uint64_t *size);
int      um_gpu_pa_in_window(uint64_t pa, uint64_t len);
uint64_t um_gpu_host_alloc(uint64_t size, uint64_t align);
int64_t  um_gpu_discard(uint64_t pa, uint64_t size);

/* PCI slot memory window (x86_64, only with --pci-slot; fast mode also needs XNU_UM_INPROC_PCIMEM=1): 1 GiB of guest-physical space at 0x80000000,
   below RAM, VA reserved at physmap + (pa - phys_base) (linear phystokv). um_pcimem_reserved: where (before the slot
   opens). um_pcimem_attach: maps the slot device's memfd there, RW, once, before skas installs; the caller keeps the
   fd. um_pcimem_window: the attached part (memfd offset = pa - *pa), 1 if attached. Never executable, never the RAM
   memfd. */
#define UM_HAVE_PCIMEM_WINDOW 1
void     um_pcimem_request(int on);     /* before um_physmem_init; runtime.c sets it from --pci-slot */
int      um_pcimem_reserved(uint64_t *pa, uint64_t *size);
int      um_pcimem_attach(int memfd, uint64_t len);
int      um_pcimem_window(uint64_t *pa, uint64_t *size, int *memfd);
int      um_pcimem_pa_in_window(uint64_t pa, uint64_t len);
int      um_pcimem_ip_ok(void);         /* may the memory BAR be offered: 1 in normal mode; in fast mode only with XNU_UM_INPROC_PCIMEM=1 */

/* native window : guest-physical, its own memfd ("xnu-um-nat"), linear in the
   physmap after the GPU window, sparse (XNU_UM_NAT_MB, default 4x RAM, 0 = none). um_nat_window: 1 if present, memfd
   offset = pa - *pa. um_nat_alloc / um_nat_free / um_nat_mincore back the hostops nat_* calls; um_nat_discard is
   phys_discard on window pa. */
#define UM_HAVE_NAT_WINDOW 1
int      um_nat_window(uint64_t *pa, uint64_t *size, int *memfd);
int      um_nat_pa_in_window(uint64_t pa, uint64_t len);
int64_t  UM_HCALL um_nat_alloc(uint64_t size, uint64_t *pa);
int64_t  UM_HCALL um_nat_free(uint64_t pa, uint64_t size);
int64_t  um_nat_discard(uint64_t pa, uint64_t size);
int64_t  UM_HCALL um_nat_mincore(uint64_t pa, uint64_t size, uint8_t *vec);
int64_t  UM_HCALL um_nat_resident(void);   /* the window's allocated host bytes (memfd st_blocks * 512) */
/* swapstate.c: can this process's memory be swapped out? 0 no, 1 yes, -UM_DARWIN_EIO unknown. _init reads
   the files once (and sets *why to the deciding rule); _eval is the pure rule set (NULL text = unreadable);
   um_nat_swap_state is the op: the cached answer, -UM_DARWIN_EIO before _init. */
int64_t  um_swap_state_eval(const char *swapmax, const char *meminfo, const char *swaps, const char **why);
int64_t  um_swap_state_init(const char **why);
int64_t  UM_HCALL um_nat_swap_state(void);
void     um_nat_stats(uint64_t *allocs, uint64_t *frees, uint64_t *live, uint64_t *discards, uint64_t *alloc_bytes);

/* ---------- vCPUs / interrupts ---------- */
struct um_cpu_shared *um_cpu_shared(uint32_t cpu);
uint32_t um_ncpus(void);
uint32_t um_cpu_self(void);           /* UINT32_MAX on non-vCPU threads */
int um_cpu_tid(uint32_t cpu);         /* Linux tid of the vCPU thread, 0 if not started */
/* raise a line on a vCPU from any host thread (backends: device interrupts) */
void um_irq_raise(uint32_t cpu, uint32_t line);
/* Signals owned by the runtime. Other modules must not install handlers for them. */
int um_sig_irq(void);                 /* IRQ kick (SIGRTMIN+2) */
int um_sig_iret(void);                /* arm64 only: IRQ return (SIGRTMIN+3) */
/* also runtime-owned: SIGRTMIN+4 (per-vCPU state dump), SIGUSR2 (dump all vCPUs; SIGTERM too if
   XNU_UM_DUMP_ON_TERM is set) */
/* Called after every um_irq_raise(cpu, ...) (timer expiry, cpu_kick, device IRQs), from whatever
   thread raised it, possibly in signal context: async-signal-safe calls only. SKAS installs
   um_skas_kick_cpu here so a vCPU blocked in uthread_run returns UM_UEV_INTERRUPT. */
void um_cpu_set_kick_hook(void (*hook)(uint32_t cpu));
/* PR_SET_TIMERSLACK of the timer thread and the vCPU threads, ns (0 = Linux default). Call before the first
   cpu_start (the skas module does, for --skas tslack=). */
void um_cpu_set_timerslack(unsigned long ns);
/* shape B user halves: the user backend's uthread_run without the vCPU spin, for kernel halves (slot ops
   uthread_run_b). Registered by the backend at install. */
void um_slots_set_urun_b(int64_t (*fn)(um_uthread_t t, struct um_uregs *regs, struct um_uevent *ev));
/* the user backend's per-uthread on-CPU ns (slot ops uthread_cpu_ns) and its counters (calls, opens, open
   failures, fds open now) */
void um_slots_set_ucpu(uint64_t (*fn)(um_uthread_t t), void (*stats)(uint64_t out[4]));
/* Synchronous fault hook (SIGSEGV/SIGBUS/SIGILL/SIGTRAP/SIGFPE on any thread): return 1 if handled
   (ucontext may be modified, e.g. privileged-instruction emulation), 0 to fall through to the crash dump. */
typedef int (*um_fault_hook_t)(int sig, void *siginfo, void *ucontext);
void um_add_fault_hook(um_fault_hook_t hook);

/* ---------- devices ---------- */
struct um_dev_backend {
	const char *name;      /* matched against dev_open(name): exact, e.g. "block0" */
	uint32_t type;         /* protocol id (include/um/dev_*.h) */
	uint32_t nqueues;
	uint64_t shm_size;     /* shared window allocated from host-reserved RAM at open (0 = none) */
	int64_t (*open)(void *ctx, struct um_dev_info *info);  /* info prefilled (dev_id, irq_line, shm) */
	void (*notify)(void *ctx, uint32_t queue);
	int64_t (*close)(void *ctx);
	void *ctx;
	uint32_t shm_where;    /* UM_DEV_SHM_RAM (0): host-reserved RAM; UM_DEV_SHM_GPU: the GPU window's host part
	                          (falls back to RAM, with a log line, when there is no window) */
};
#define UM_DEV_SHM_RAM 0u
#define UM_DEV_SHM_GPU 1u
int um_dev_register(const struct um_dev_backend *be);
int um_exit_report_register(void (*fn)(void));   /* exitrep.c */
/* raise the irq line assigned to an opened device (delivered to vCPU 0) */
void um_dev_irq(uint32_t dev_id);
/* reserve a free irq line for a device outside the registry (the PCI slot): never handed to dev_open,
   never notified or closed by the registry. 0 when none is free. */
uint32_t um_dev_reserve_line(void);
/* the picture memory (include/um/picture.h, --pci-slot pic=1): the memfd and the host's shared RW mapping of it, the
   eventfd the device wakes the host with (-1: none), and the device's memory BAR (where its scanout lies): its memfd
   (-1: none), the BAR's offset in that file and its length. The fds stay the slot's: a user dups or maps them.
   set: once (the PCI slot at install), 0 or -1; get: 0 once set, else -1 (display0 at its open, pic=1) */
struct um_picture {
	int fd, efd;
	int hefd;                      /* the eventfd the display wakes the device with (picture.h frames), or -1 */
	void *map;
	uint64_t size;
	int bar_fd;
	uint64_t bar_off, bar_len;
};
int um_picture_set(const struct um_picture *p);
int um_picture_get(struct um_picture *p);

/* ---------- boot info ---------- */
/* modules may provide an Apple device tree before the kernel starts */
void um_boot_set_device_tree(const void *adt, uint64_t size);
/* modules may append "key=value" words to the kernel boot-args */
void um_boot_append_arg(const char *word);

/* ---------- misc ---------- */
uint64_t um_now_ns(void);
void um_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));  /* stderr, "xnu-um: " prefix */
/* exit report: fn runs once at the host's normal exit (um_host_exit: platform halt, reboot), before the memory
   report; never on a crash or a kill. It must not block or take a lock another thread may hold: read, print, return.
   Call from install(); 0, or -1 when the table (8) is full. */
int um_exit_report_register(void (*fn)(void));
extern int um_verbose;

#endif
