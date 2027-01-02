/* SPDX-License-Identifier: BSD-2-Clause-Patent
 * xnu-um host, mode "inproc" (scratch, off by default): one host program shared by the server and every guest process.
 * The image is linked statically at IP_HOST; its data, bss and heap are shared memory, so a guest process that runs
 * host or kernel code works on the same state as the server. */
#ifndef UM_INPROC_H
#define UM_INPROC_H
#include <stdint.h>
#include <stddef.h>
#include <pthread.h>
#include <signal.h>
#include <um/hostops_b.h>
#define IP_PHYS   0x18000000000ull   /* physmap and the windows after it (right above the kernel window) */
#define IP_HOST   0x1a000000000ull   /* the host program: text, data, bss */
#define IP_VDSO   0x1a03f000000ull   /* vdso + vvar, moved here so that a guest process can keep them */
#define IP_HEAP   0x1a040000000ull   /* malloc */
#define IP_HEAPSZ 0x100000000ull
#define IP_KTAB   0x1a200000000ull   /* kernel mapping table: one word per 4 KiB of kernel window */
#define IP_KTABSZ (((UM_KWIN_END - UM_KWIN_BASE) >> 12) * 8)
#define IP_SHM    0x1a280000000ull   /* other shared host mappings: mailboxes */
#define IP_SHMSZ  0x100000000ull
#define IP_MBX    0x1a400000000ull   /* the server's mailbox mappings of ring processes, 1 MiB each */
#define IP_NMBX   65536u
#define IP_UPG    0x1b800000000ull   /* one page per thread of a guest process that user code may read: the return frame */
#define IP_TRIM   0x1b900000000ull   /* mappings while a trim replaces them (klk) */
#define IP_HOA    0x1ba00000000ull   /* host-owned pages on their way in or out (as->lock) */
#define IP_KTMP   0x1bc00000000ull   /* kernel mappings while they are made (inproc.c um_ip_kmmap) */
#define IP_END    UM_IP_END          /* user maps must stay out of [UM_KWIN_BASE, IP_END) */

/* first thing in main: data and bss become shared memory; argv and the environment are copied to the shared heap */
void um_ip_share_self(int argc, char ***argv);
#if defined(UM_FAST)
extern int um_ip_on;                 /* XNU_UM_INPROC=1 */
#else
/* Fast mode exists only in the `make fast` build (UM_FAST). Everywhere else every
   um_ip_on branch is dead code the compiler drops. The normal x86_64 build still links inproc.c, ipload.c,
   ipentry.S and inproc_arch.c, dormant (skas calls into them, um_ip_self stays NULL);
   the normal arm64 build links none of them. */
#define um_ip_on 0
#endif

/* ---- inproc.c ---- */
#include <signal.h>
struct um_uregs;
struct ipp;                          /* one process that has the kernel mapped: [0] the server, then guest processes */
struct ipthr {                       /* base of a guest process thread's alternate signal stack (64 KiB aligned) */
	uint64_t fs, ksp;                /* offsets 0..47: x86_64/ipentry.S */
	volatile uint32_t in_user, pad0;
	_Atomic uint32_t *kickp;
	uint64_t ufs;
	uint64_t upg;                    /* offset 40: this thread's page at IP_UPG */
	int sig, early;                  /* the event that ended the user run; early = user code did not start */
	struct um_uregs *u;              /* where the handler stores the user registers */
	uint8_t *fpimg;                  /* and the FP image */
	uint64_t ts[3];                  /* offset 72: rdtsc after XRSTOR, after the trampoline opened the key, after XSAVE */
	uint32_t xt;                     /* offset 96: take them */
	uint32_t trf, pad1;              /* offset 100: XNU_UM_INPROC_TRF bits: 1 vector state on demand, 2 return by a jump, 4 timers */
	uint32_t fast;                   /* offset 108: this run may leave by a jump: a trampoline call returns to its site */
	uint64_t g[23];                  /* the signal frame's registers */
	siginfo_t si;
	struct ipp *pp;
	struct ipthr *next;
	void (*fn)(void *);
	void *arg;
	void *tcb;
	uint8_t *stk;
	int slot;                        /* its index: control block, record, stacks, user page */
	uint64_t tr_va;                  /* sig -1: address of the syscall instruction the trampoline stood in for */
	int tid;                         /* cleared by Linux when the thread is gone */
};
extern __thread struct ipp *um_ip_self;        /* NULL in the server */
extern __thread struct ipthr *um_ip_thr;
void um_ip_init(void);                         /* after um_runtime_init, before the kernel runs */
/* skas: a guest process for one address space. run(arg) is its main loop (the helper thread) */
struct ipp *um_ip_new(void *as, int fresh);   /* fresh: never one that another address space had */
int um_skas_ip_room(void *as);                /* skas: this process has no room for one more mapping. 1: it has now */
int um_ip_asked(const struct ipp *p);         /* the helper: leave the address space, it is over (return from run) */
void um_ip_reuse_set(int on);                 /* the kernel's switch, with every address space it makes */
void um_ip_reuse_drain(void);                 /* reaper: end the processes that wait, when the switch is off */
long um_ip_spawn(struct ipp *p, void (*run)(void *), void *arg);   /* on the spawner thread: pid or -errno */
int  um_ip_pid(const struct ipp *p);
int  um_ip_pidfd(const struct ipp *p);
void um_ip_bell(struct ipp *p);                /* the helper has work */
/* wait until p's helper has set *done to s; ops: what it was asked for. A wait of over a second gets into the log (iplate.h) */
void um_ip_far_wait(struct ipp *p, const uint64_t (*ops)[7], uint32_t n, _Atomic uint32_t *done, uint32_t s);
void um_ip_wait_bell(struct ipp *p, uint32_t seen);
uint32_t um_ip_bell_seq(struct ipp *p);
int  um_ip_wait_idle(struct ipp *p, uint32_t seen);   /* the same, 1 = idle long enough to trim */
void um_ip_trim(struct ipp *p);
int  um_ip_trim_old(void);
void um_ip_trim_steps(struct ipp *p, pthread_mutex_t *mlk, uint32_t seen);
void um_ip_serve(struct ipp *p);               /* helper: apply a pending kernel unmap */
int  um_ip_thread(struct ipp *p, void (*fn)(void *), void *arg);   /* in p: new host thread; 0 or errno */
void um_ip_lazy_mark(struct ipp *p);            /* it gave memory up with MADV_FREE */
double um_ip_lazy_mib(void);                    /* what all such processes have of it, or -1 */
int64_t um_ip_lazy_of(int pid);                 /* bytes, or a negative errno */
int64_t um_ip_anon(struct ipp *p);               /* private anonymous memory of its process, bytes, or a negative errno */
void um_ip_ucopy_range(const void *lo, const void *hi, const void *fix);
int um_ip_own(struct ipp *p);                  /* not used again; 1: nor before */
struct ipp *um_ip_new_slot(void *as);         /* for um_ip_fork */
/* the caller runs in the process that forks: p becomes a clone of it that has only the n ranges of its user memory. 0 or an errno;
   *pid 0: no process was made and p is free again */
int um_ip_fork(struct ipp *p, void (*run)(void *), void *arg, const uint64_t (*r)[2], uint32_t n, int *pid);
void um_ip_finish(struct ipp *p);              /* reaper: wait for its kernel work, kill, free */
/* one run of user code on the calling thread: 0 = h->sig etc. are the event, 1 = a kick came first */
int  um_ip_enter(struct ipthr *h, const struct um_uregs *u, const void *xsave, uint64_t rfbm);
/* kernel window */
uint64_t um_ip_kset(uint64_t va, uint64_t pa, uint64_t size, uint32_t prot, int valid, int lazy, int *had);
int  um_ip_kreprot(uint64_t va, uint64_t size, uint32_t prot);     /* klk held; 1 = some page lost a right */
int  um_ip_kmmap(uint64_t va, uint64_t size, int pr, int fd, uint64_t off);   /* klk held: 0 or errno */
void um_ip_stray(uint64_t addr, uint64_t pc);
#if defined(__aarch64__)
void um_ip_kpages(uint64_t va, uint64_t size);                     /* map what of the range this process lacks */
#endif
void um_ip_map_wait(uint64_t va, uint64_t size);                   /* the wait of um_ip_premap, before the kernel's pmap lock */
void um_ip_premap(uint64_t va, uint64_t size, int map);            /* before klk and any change of the window */
void um_ip_lz_wake(uint64_t va, uint64_t size, uint64_t n);
void um_ip_out(void);                          /* this thread leaves kernel code (user code, park) ... */
void um_ip_in(void);                           /* ... and is back: serves pending kernel unmaps first */
int64_t um_kmem_unmap_lazy(void *va, uint64_t size);              /* mem.c */
int  um_dax_fault(uint64_t addr);              /* dax.c, klk held */
void um_ip_hot(uint64_t addr);                 /* a guest process had to map this kernel address by a fault */
void um_ip_klock(void);
void um_ip_kunlock(void);
void um_ip_zap(uint64_t va, uint64_t size);    /* every other process drops [va, va + size) and the caller waits */
void um_ip_kprot(uint64_t va, uint64_t size, uint32_t prot);
int  um_ip_backing(uint64_t pa, int *fd, uint64_t *off);           /* mem.c */
uint64_t um_ip_ram_va(uint64_t pa, uint64_t size);                 /* mem.c: its address in the RAM window, 0 = not RAM */
void um_ip_dax_base(uint64_t va);
void um_ip_dax_see(uint64_t va, uint64_t size);         /* klk held, before um_dax_lookup */
/* k = 0 dev_open, 1 dev_close, 2 cpu_start; counts only calls from a guest process (um_ip_self set) */
void um_ip_guest_op(unsigned k);
void um_ip_guest_ops_say(void);                /* VM end: the three totals, also when all are 0 */
void um_dax_drop(void);                        /* dax.c, klk held: this process unmaps every extent */
/* the heap file: a range of the kernel window with its own file, offset = address - base, one mapping per process */
#define IP_HFA    0x1b400000000ull             /* its read-only part once more, writable, up to IP_UPG */
#define IP_HFPA   0x40000000000ull             /* its guest-physical window: no RAM, no other window */
/* up to IP_HFN ranges (the zones, the compressor's region), one after the other in the file and in the window. Size 0 = not in use;
   it is stored last, with release */
#define IP_HFN    2
extern uint64_t um_ip_hf_base[IP_HFN], um_ip_hf_size[IP_HFN];
static inline int um_ip_hf_at(uint64_t va)     /* 1 + the range's index, 0 = none; constant 0 outside the fast build */
{
	if (!um_ip_on)
		return 0;
	for (int i = 0; i < IP_HFN; i++) {
		const uint64_t s = __atomic_load_n(&um_ip_hf_size[i], __ATOMIC_ACQUIRE);    /* then base is the new one */
		if (va - um_ip_hf_base[i] < s)
			return i + 1;
	}
	return 0;
}
static inline int um_ip_hf(uint64_t va) { return um_ip_hf_at(va) != 0; }
struct um_heap_region;
int64_t um_ip_heap_region(struct um_heap_region *r);
int64_t um_ip_heap_probe(const uint64_t *pa, uint32_t n);
int um_ip_hf_fill(uint64_t va, uint64_t pa, uint64_t size, uint32_t prot);     /* make the pages exist: 0 or errno */
int um_ip_hf_punch(uint64_t va, uint64_t size);
int um_ip_hf_pa(uint64_t pa, uint64_t size, int *fd, uint64_t *off);   /* 1: a window page; its file and offset */
uint64_t um_ip_image_end(void);                                    /* mem.c */
void *um_ip_mbx_map(int fd, size_t len);       /* a mailbox mapping every process can fault in */
void um_ip_mbx_unmap(void *p, size_t len);
void um_ip_stats(void);
uint64_t um_ip_threads_ended(void);
/* Linux returns EFAULT for a kernel address this process has not mapped yet: touch it first */
static inline void *um_ip_touch(const void *b, size_t n)
{
	const uint64_t a = (uint64_t)(uintptr_t)b;
	if (um_ip_on && n && a >= 0xff80000000ull && a < IP_HOST)
		for (uint64_t p = a & ~4095ull; p < a + n; p += 4096)
			(void)*(const volatile char *)(uintptr_t)(p < a ? a : p);
	return (void *)(uintptr_t)a;
}
/* for a buffer Linux will write into: a write fault, so a page mapped here read-only (its kernel range gained write
   permission in place, which zaps nothing) is mapped again with the table's rights. Atomic, so a concurrent writer of
   the same word is not undone. */
static inline void *um_ip_touch_w(void *b, size_t n)
{
	const uint64_t a = (uint64_t)(uintptr_t)b;
	if (um_ip_on && n && a >= 0xff80000000ull && a < IP_HOST)
		for (uint64_t p = a & ~4095ull; p < a + n; p += 4096)
			__atomic_fetch_or((volatile char *)(uintptr_t)(p < a ? a : p), 0, __ATOMIC_RELAXED);
	return b;
}
#endif
