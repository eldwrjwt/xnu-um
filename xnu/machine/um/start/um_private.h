/*
 * xnu-um machine layer: private declarations shared by all um machine-dependent files.
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 *
 * Kernel-side only (compiled with the XNU kernel flags). Arch-neutral; arch specifics live in
 * x86_64/um_x86_private.h (primary) and arm64/ (secondary).
 */
#ifndef _UM_PRIVATE_H_
#define _UM_PRIVATE_H_

#include <stdint.h>
#include <stdbool.h>
#include <um/hostops.h>
#include <mach/kern_return.h>

__BEGIN_DECLS

/*
 * ---------- stable in-kernel driver KPI ----------
 * Drivers (drivers/UM*, linked into the image or built as kexts) may use exactly these, with these names
 * and signatures; they are the driver interface of docs/drivers.md:
 *   um_ops               the host-ops table (include/um/hostops.h), valid from entry
 *   um_irq_register()    install handler for interrupt line `line` (the irq line ops->dev_open returned,
 *                        >= UM_IRQ_DEVICE, < 64); 0 = ok, -1 = bad line / NULL handler. The handler runs in
 *                        interrupt context with the soft mask set, on the vCPU the host delivered the line to;
 *                        it may call IOInterruptEventSource::interruptOccurred (both drivers do) or
 *                        thread_call_enter, and must not block.
 *   um_irq_unregister()  remove it; a handler already running on another vCPU may still complete
 *   um_phystokv()        kernel VA (physmap) of a guest-physical address, e.g. a dev_open shared region
 *   um_framedone_attach(), um_framedone_viewer(), um_framedone_detach()
 *                        the display driver alone (devices/um_framedone.c). attach: dev_id is display0, shm its shared
 *                        memory (dev_display.h); false = switched off, do not call the others.
 *                        viewer: does somebody look (UMDISP_HOST_VIEWER)? From the work loop, as often as you like.
 *                        detach: may sleep; afterwards shm is not read any more.
 * Everything else in this header is machine-layer private.
 */

/* ---------- host-ops table and boot info (um_hostops.c) ---------- */
extern const struct um_hostops   *um_ops;
/* a v6 (optional) host-ops entry, or NULL when the host is older (hostops.h: NULL or ops->version < 6 = absent) */
#define um_hostop_v6(field) (um_ops->version >= 6u ? um_ops->field : NULL)
/* an op appended after reserved[1] (the table grows; older hosts have a smaller ops->size): NULL when absent */
#define um_hostop_sz(field) (um_ops->size >= __builtin_offsetof(struct um_hostops, field) + sizeof(um_ops->field) ? \
	um_ops->field : NULL)
/* um_hostops.c: the host's extended boot parameters, NULL on a host without hostops.boot_ext. A field may be
   read only when UM_BEXT_HAS(field): the struct is append-only and ext->size says how much the host built. */
extern const struct um_boot_ext *um_bext;
#define UM_BEXT_HAS(f) (um_bext != NULL && um_bext->size >= __builtin_offsetof(struct um_boot_ext, f) + sizeof(um_bext->f))
/* boot_ext tunables as one space-separated "key=value ..." string (pexpert PE_parse_boot_argn looks there before
   the boot-args; xnu/patches/um/pexpert-boot-ext-tunables.patch), or NULL */
char *um_boot_ext_args(void);
extern struct um_boot_info        um_bi;          /* copy taken at entry */
extern uint32_t                   um_ncpus;
extern uint32_t                   um_ip_on;     /* in-process mode, 0 or 1; read it with __improbable on hot paths */

/* Validates the table (version/size, mandatory entries) and stores it. Never returns on error. */
void um_hostops_attach(const struct um_hostops *ops, const struct um_boot_info *bi);

/* Early console: works before kprintf/printf are initialised. */
void um_early_puts(const char *s);
void um_early_putx(const char *label, uint64_t v);
__attribute__((noreturn)) void um_fatal(const char *msg);

/* host errno (negative Darwin errno, see hostops.h) -> kern_return_t / errno helpers */
int  um_host_errno(int64_t r);   /* r < 0 ? -r : 0 */

/* ---------- per-vCPU state ---------- */
struct um_vcpu {
	struct um_cpu_shared *sh;        /* host shared page: pending bits + soft irq mask */
	uint32_t              index;
	uint32_t              started;
	uint64_t              timer_deadline_abs;  /* last deadline programmed with timer_arm (abstime) */
	um_uthread_t          running_uthread;     /* uthread currently inside uthread_run, 0 if none */
};
extern struct um_vcpu um_vcpus[UM_MAX_CPUS];

/* index of the calling vCPU; valid from any context (uses the host's thread-local) */
static inline uint32_t
um_cpu_self(void)
{
	return um_ops->cpu_self();
}

/* ---------- soft interrupt mask (um_intr.c / arch) ---------- */
/* Returns the previous state (TRUE = enabled). Unmasking drains pending lines via irq_poll. */
bool um_irq_set_enabled(bool enable);
bool um_irq_enabled(void);
/* entry the host calls (signal handler or irq_poll); returns 1 to request the preempt trampoline (hostops v2) */
int  um_irq_entry(uint32_t cpu, uint64_t lines);
/* registered with ops->set_preempt_trampoline; saves all GPRs + flags, calls um_preempt_from_irq() (um_intr.c) */
void um_preempt_trampoline(void);

/* ---------- device interrupt lines ---------- */
/* handler for device interrupt line `line` (>= UM_IRQ_DEVICE); called in interrupt context (driver KPI, above) */
typedef void (*um_irq_handler_t)(void *refcon, uint32_t line);
int  um_irq_register(uint32_t line, um_irq_handler_t handler, void *refcon);
void um_irq_unregister(uint32_t line);

/* ---------- frame done (devices/um_framedone.c; driver KPI, above) ---------- */
struct umdisp_shm;
bool um_framedone_attach(uint32_t dev_id, const volatile struct umdisp_shm *shm);
void um_framedone_viewer(bool on);
void um_framedone_detach(void);

/* ---------- time (um_rtclock.c) ---------- */
uint64_t um_host_now_ns(void);
void     um_timer_arm_abs(uint64_t deadline_abs);   /* abstime deadline for the calling cpu */

/* ---------- pmap_um hooks used by the trap/copyio code (um_pmap.c) ---------- */
struct pmap;
/* address space handle of a user pmap, created on first activation */
um_as_t um_pmap_as(struct pmap *pmap);   /* 0: no AS (host creation failed); the caller kills the task */
/* fork / exec: make the host AS now; KERN_RESOURCE_SHORTAGE if the host cannot (osfmk/vm/vm_map.c, bsd mach_loader.c) */
int     um_pmap_prepare(struct pmap *pmap);
/* in-process mode */
um_as_t um_pmap_ip(struct pmap *pmap);              /* the address space if it is a guest process, else 0 */
bool    um_pmap_ip_any(struct pmap *pmap);          /* um_pmap_ip, or prepared to be one */
bool    um_pmap_ip_no(struct pmap *pmap, bool set); /* this program stays on the ring */
bool    um_pmap_inproc(struct pmap *pmap);          /* replace a ring address space by a guest process */
struct um_slot_ops_b1;
/* the mode is on: how the waits for um_pmap_lock differ in it */
void    um_pmap_ip_waits(const struct um_slot_ops_b1 *ops);
extern uint32_t um_ip_ring;     /* address spaces of the ring engine made while the mode is on */
/* resolve a host fault that is only a ref/mod emulation or a stale host mirror: true = retry user. let: a mark of the
   calling thread, 0 at first (um_add_spurious) */
bool    um_pmap_fast_fault(struct pmap *pmap, uint64_t va, uint32_t access, uint64_t *let);
void    um_pmap_nested_fault_done(struct pmap *pmap, uint64_t va, uint32_t access);
/*
 * Translate a user VA for a kernel access of 'access' (UM_PROT_*) without faulting.
 * On success returns the physical address and marks the page referenced (and modified for a
 * write). Returns 0 if the page is not mapped with that access (caller runs vm_fault and retries).
 */
uint64_t um_pmap_user_pa(struct pmap *pmap, uint64_t va, uint32_t access);
/* kernel VA of physical address (physmap) (driver KPI, above) */
void    *um_phystokv(uint64_t pa);

/* ---------- user threads (um_trap.c) ---------- */
struct thread;
void um_thread_terminate_self(struct thread *thread);
void um_execve_return(struct thread *thread);

__END_DECLS

#endif /* _UM_PRIVATE_H_ */
