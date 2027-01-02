/*
 * xnu-um: shape B host interface additions (struct um_slot_ops_b1).
 *
 * The base part is in include/um/hostops.h: struct um_slot_ops (size .. set_slot_entry), the um_boot_ext fields
 * nslots / allow_cpus / slot_ops, UM_SLOT_NOWAIT / NONE / KIND_TIMER, UM_HOSTOPS_SLOTS. This file only carries what is
 * appended to it. struct um_slot_ops is append-only with a size field, so the added fields are described here as
 * struct um_slot_ops_b1: the base struct's fields at the same offsets, then the added ones. A host fills a
 * struct um_slot_ops_b1 and hands it over as const struct um_slot_ops *; the kernel casts it back and checks size
 * before it touches an added field.
 * struct um_slot_ops itself stays the 32-byte base part: kernels test size < sizeof(struct um_slot_ops) for the base,
 * so growing it would make them refuse hosts that have only the base. New fields go to struct um_slot_ops_b1 only.
 *
 * Both halves stay opt-in: the host fills the fields only with XNU_UM_SHAPE_B=1, the kernel uses them only with the
 * boot-arg um_shape_b=N (N >= 1); the added fields need N >= 2. With one of the two missing, the kernel behaves
 * exactly as without them.
 *
 * Host and kernel both include this file; there is no other copy. The tag beside each entry is its context, see
 * hostops.h.
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#ifndef UM_HOSTOPS_B_H
#define UM_HOSTOPS_B_H

#include <um/hostops.h>

#ifndef UM_HOSTOPS_SLOTS
#error "hostops_b.h: include/um/hostops.h has no slot interface (UM_HOSTOPS_SLOTS)"
#endif

#define UM_SLOT_LOCKED  2u           /* the caller holds a kernel mutex / rw lock /
                                        turnstile inheritance or is a kernel_task thread: it may take one of the
                                        last UM_SLOT_RESERVE slots, and waits in the reserved class */
#define UM_SLOT_RESERVE 2u           /* reserved slots when nslots - ncpus > UM_SLOT_RESERVE, else none */
#define UM_SLOT_KIND_STRESS 1u       /* entry test: XNU_UM_SLOT_STRESS host threads (boot-arg um_slot_stress=1) */

/* In-process mode: a guest process has the kernel window and the host's own mappings in [UM_KWIN_BASE, UM_IP_END). No
   user map of such a process may use an address there. */
#define UM_IP_END 0x1c000000000ull

/* inproc: a range of kernel memory (zones, the compressor's region) that lives in the heap file */
struct um_heap_region {
	uint64_t va, size;       /* in */
	uint64_t ro, ro_size;    /* in: this part is read-only at va; ro_size 0 = none */
	uint64_t moved;          /* in: pages of [va, va + moved) may be in use already: the host copies them */
	uint64_t pa;             /* out: guest-physical window address of va */
	uint64_t ro_alias;       /* out: a writable mapping of the read-only part */
};
/* fs_maps: [va, end) maps pa (as in the map op) with the UM_PROT_* rights prot */
struct um_fs_map {
	uint64_t va, end, pa, prot;
};
/* slot_where: what the host thread that has a CPU slot does, in Linux's terms */
#define UM_WHERE_PC 20u
struct um_slot_where {
	uint32_t slot;           /* in: a slot, or a vCPU's number */
	int32_t cpu;             /* the Linux CPU it is or was last on, -1: not known */
	uint64_t lo, hi;         /* in: the kernel stack of the thread that has the slot */
	uint64_t who;            /* process << 32 | thread. 0: not known, or the slot has changed hands between the two calls */
	uint64_t look_ns;        /* time between the two calls, and in it: */
	uint64_t run_ns, ready_ns, faults;   /* on a CPU; ready to run without one; page faults */
	uint64_t call_ns;        /* it is in the call named in call for so long */
	uint64_t ask_ns;         /* n != 0: it answered after so long; n == 0: it has not answered for so long, 0: was not asked */
	uint64_t host;           /* where the host program is loaded, to name addresses of its own code in pc */
	uint64_t pc[UM_WHERE_PC];            /* its call chain when it answered, the innermost first; host code too */
	uint32_t n;
	uint8_t state;           /* R runs or is ready, S sleeps, D sleeps and cannot be interrupted, '?' not known */
	char call[27];           /* the change of a memory map it is in, "": none */
};
struct um_slot_ops_b1 {
	/* = struct um_slot_ops (include/um/hostops.h) */
	uint32_t size;                   /* sizeof(struct um_slot_ops_b1) as built by the host */
	uint32_t reserved;
	uint32_t (UM_HCALL *slot_claim)(uint32_t flags); /* [SLEEP; IRQ with UM_SLOT_NOWAIT] */
	void     (UM_HCALL *slot_release)(uint32_t slot); /* [SPIN] */
	void     (UM_HCALL *set_slot_entry)(void (UM_HCALL *entry)(uint32_t slot, uint32_t kind)); /* [BOOT] */
	/* Present when size covers it: give the host CPU away once (sched_yield). XNU's spin loops call it after
	   spinning 5 us so that a lock holder Linux preempted gets to run. */
	void     (UM_HCALL *host_yield)(void); /* [SPIN] */
	/* Kernel halves (present when size covers kb_futex_wake). kb_thread_create starts a host thread
	   that is not a vCPU and holds no slot, with an alternate signal stack and a hostops host stack, named "um-kb",
	   and calls fn(arg) on it; the thread ends when fn returns. 0 = started, else an errno. The kernel half claims a
	   slot itself (slot_claim) before it runs kernel code, and releases it before it parks. */
	int      (UM_HCALL *kb_thread_create)(void (UM_HCALL *fn)(void *arg), void *arg); /* [SLEEP] */
	/* Park the calling host thread while *word == val, until a kb_futex_wake on word or deadline_ns (host now_ns
	   clock, UINT64_MAX = none). 0 = woken or the value had changed, 1 = deadline. Must be called without a slot. */
	/* [SLEEP, no slot] */
	int      (UM_HCALL *kb_futex_wait)(volatile uint32_t *word, uint32_t val, uint64_t deadline_ns);
	/* Wake up to n threads parked on word (the caller changes *word first). Callable from any thread. */
	void     (UM_HCALL *kb_futex_wake)(volatile uint32_t *word, uint32_t n); /* [SPIN] */
	/* User halves (present when size covers uthread_run_b): uthread_run for a caller that is a
	   kernel half holding no slot (not a vCPU): no vCPU spin while the stub runs (futex wait at once: the half has
	   nothing else to run and a spin would burn the CPU its stub needs), no per-vCPU kick / cur (only the per-thread
	   uthread_kick reaches it). flags: 0 (reserved). Same return values and events as uthread_run. */
	int64_t  (UM_HCALL *uthread_run_b)(um_uthread_t t, struct um_uregs *regs, struct um_uevent *ev, uint32_t flags); /* [SLEEP] */
	/* Slot keep (prototype; present when size covers slot_reclaim): keep = the caller's
	   slot goes USER(caller) instead of FREE (any claimer that finds no FREE slot may take it); reclaim = take it
	   back: 1 = still the caller's (no claim), 0 = taken (claim normally). Every keep is followed by one reclaim
	   before the caller's next slot op. */
	void     (UM_HCALL *slot_keep)(uint32_t slot); /* [SPIN] */
	int      (UM_HCALL *slot_reclaim)(uint32_t slot); /* [SPIN] */
	/* inproc (prototype; NULL unless the host runs with XNU_UM_INPROC=1). ip_as_create: an address space whose
	   process has the kernel and the host mapped; its uthreads run only on halves made by kb_thread_create_as with
	   the same as (uthread_run_b then enters user code by a stack switch). Destroy, map, batch: as any other. */
	int64_t  (UM_HCALL *ip_as_create)(um_as_t *out); /* [SLEEP] */
	int      (UM_HCALL *kb_thread_create_as)(void (UM_HCALL *fn)(void *arg), void *arg, um_as_t as); /* [SLEEP] */
	/* inproc: kmem_unmap of an address range that kernel code will not use again before it is mapped anew (its owner freed
	   it): other processes drop it later. Not for page-out or protection changes */
	int64_t (UM_HCALL *ip_kmem_unmap_lazy)(void *va, uint64_t size); /* [SPIN] */
	/* Prototype; present when size covers uthread_cpu_ns: the on-CPU ns the host thread
	   that runs t (its stub thread) has used so far, monotonic; UINT64_MAX = not available (N:M ring uthread, /proc
	   not readable). Each call is a pread of /proc/PID/task/TID/schedstat (on an fd the host opens at the first call
	   and closes at uthread_destroy: one fd per uthread asked): call it at most every ms per thread. Only from the
	   thread that runs t (the call must not race uthread_destroy of t). */
	uint64_t (UM_HCALL *uthread_cpu_ns)(um_uthread_t t); /* [SLEEP] */
	/* inproc: [va, va + size) lives in the heap file from now on, in one piece. *pa: its window address. A second call adds a
	   second range (no ro, no moved), right after the first in the file and in the window; a host that has one range only
	   refuses it (-22) */
	int64_t (UM_HCALL *ip_heap_region)(struct um_heap_region *r); /* [BOOT] */
	/* test: how many of these RAM pages hold host memory */
	int64_t (UM_HCALL *ip_heap_probe)(const uint64_t *pa, uint32_t n); /* [SLEEP, test] */
	/* inproc: waits until no other process can still use an old mapping of [va, va + size), which the caller is about to
	   map: before the pmap lock, so that kmem_map_phys under the lock finds nothing to wait for. May sleep */
	void (UM_HCALL *ip_kmem_map_wait)(uint64_t va, uint64_t size); /* [SLEEP] */
	/* host-owned private memory (prototype): an as_batch map op whose pa is at or above UM_HOSTED_PA maps
	   private anonymous memory of the process of as. hosted_take moves [va, va + size), one such mapping or part of one, out of
	   the user's reach and copies every page that is not all zero to the guest page pa[i]; bit i of *present: copied. At most
	   UM_HOSTED_TAKE pages. Any caller; the process's own helper does it when the caller is another one. The caller has sent all
	   earlier ops of as. 0 or a negative errno (then nothing is lost: the memory is still at va) */
	/* *present is 1 on entry: a private mapping of a file. Then a bit says that the program changed the page (zeros too), others are not copied */
	int64_t (UM_HCALL *hosted_take)(um_as_t as, uint64_t va, uint64_t size, const uint64_t *pa, uint32_t *present); /* [SLEEP] */
	/* 1: the calling host thread runs in the process of as, so kernel code may use its user addresses directly */
	int (UM_HCALL *ip_self)(um_as_t as); /* [SPIN] */
	/* bytes of private anonymous memory the host holds in n ranges { start, end } of as (in RAM or swapped, zero pages left out),
	   or a negative errno. Any caller, also when the process is stopped: it reads the process's page map and waits for no thread of
	   it. May sleep. Shared memory in a range is not counted. Linux before 6.7 can not tell zero pages: there they count */
	int64_t (UM_HCALL *hosted_present)(um_as_t as, const uint64_t (*r)[2], uint32_t n); /* [SLEEP] */
	/* ip_as_create with flags. UM_IP_AS_REUSE: a finished process may be cleaned and used again (also from now on, for those that
	   end; without it none is). UM_IP_AS_FRESH: not for this one, and it is not used again either */
	int64_t (UM_HCALL *ip_as_create2)(um_as_t *out, uint32_t flags); /* [SLEEP] */
	/* fork: a new address space whose host process is a clone of from's, made by the calling thread, which must run in from
	   (ip_self). It has the private anonymous memory of the n ranges { start, end } (sorted, apart), copied on write by Linux, and
	   nothing else of from's user memory: that is checked from outside before this returns. 0, or a negative errno: then *out is 0
	   when nothing was made, else an address space that never ran and only wants as_destroy. May sleep; no spin lock may be held */
	int64_t (UM_HCALL *ip_as_clone)(um_as_t *out, um_as_t from, const uint64_t (*r)[2], uint32_t n); /* [SLEEP] */
	/* hosted_present, but only the pages no other process shares (after ip_as_clone). A page the kernel is moving counts. It can be a
	   few pages off either way while others write: a caller that acts on it asks twice. May sleep */
	int64_t (UM_HCALL *hosted_unshared)(um_as_t as, const uint64_t (*r)[2], uint32_t n); /* [SLEEP] */
	/* as (from ip_as_create, not run yet) is for one program only: its process is not used again. 1: and no program had it before.
	   0: one had, or not known: the caller wants another one */
	int (UM_HCALL *ip_as_own)(um_as_t as); /* [SPIN] */
	/* host-owned memory [va, va + size) of as, which the calling thread runs in: UM_HA_FREE: the pages may go when
	   the host is short, until they are written again; UM_HA_DROP: they go now and read zero; UM_HA_SETTLE: those
	   given up by UM_HA_FREE and not written since go now, the others keep their data. UM_HA_MAP_RW, UM_HA_MAP_R:
	   new memory that reads zero, over whatever is there; UM_HA_UNMAP: it goes, and the addresses are free;
	   UM_HA_PROT | rights: it has these rights. 0 or a negative errno */
	int64_t (UM_HCALL *hosted_advise)(um_as_t as, uint64_t va, uint64_t size, uint32_t how); /* [SLEEP] */
	/* bytes of as given up by UM_HA_FREE, still in memory and not written since; or a negative errno. Any caller. May sleep */
	int64_t (UM_HCALL *hosted_lazy)(um_as_t as); /* [SLEEP] */
	/* TEST builds of the host only. The calling host thread: v[0] in: 0 start, 1 end; out: ns on a CPU so far, v[1] times it gave the CPU
	   up itself (it waited), v[2] times the host took it away */
	void (UM_HCALL *self_cpu)(uint64_t v[3]); /* [SLEEP, test] */
	/* TEST: ns the calling host thread has slept for [0] another process's helper to do a map operation, [1] a new process,
	   [2] the map lock of its process, [3] the others when a kernel mapping goes or changes */
	void (UM_HCALL *self_slept)(uint64_t v[4]); /* [SLEEP, test] */
	/* test hosts: ns this thread was asleep in its own Linux map calls, by kind (host iplk.h), with XNU_UM_INPROC_LK=1 */
	void (UM_HCALL *self_lk)(uint64_t v[18]); /* [SLEEP, test] */
	/* hosted_present that also says which pages: bit (address - base) / 4096 of bits is set for each one it counts, none is cleared.
	   The ranges lie at or above base, page aligned, and the caller's bits reach to the end of the last one */
	int64_t (UM_HCALL *hosted_pages)(um_as_t as, const uint64_t (*r)[2], uint32_t n, uint64_t base, uint64_t *bits); /* [SLEEP] */
	/* all private anonymous memory of as's process in bytes, or a negative errno. Linux's own count, without a scan. On
	   some Linux versions it lacks a few pages of each running thread (before 6.2) or CPU. But for these it is never less
	   than hosted_present over all its ranges: the program's private copies of file pages, the host's few private pages in that process and
	   what UM_HA_FREE gave up and is still there are in it as well. Zero pages are not, but hosted_present has them on Linux
	   before 6.7. Pages in swap are not: an error when the host has swap. Any caller; waits for nothing */
	int64_t (UM_HCALL *hosted_anon)(um_as_t as); /* [SPIN] */
	/* a fault on a user address by kernel code between lo and hi, in a thread that runs in that user's process, goes on at fix with the other
	   registers as they are. Set once, at boot */
	void (UM_HCALL *ucopy_range)(const void *lo, const void *hi, const void *fix); /* [BOOT] */
	/* [va, va + size) of as, where nothing is mapped, becomes private memory of its process with the contents of the guest pages pa[i] (0: zero).
	   It appears at va complete. prot: UM_PROT_READ, with or without WRITE. Any caller; earlier ops of as have been sent. 0 or a negative errno: nothing is there */
	/* [SLEEP] */
	int64_t (UM_HCALL *hosted_give)(um_as_t as, uint64_t va, uint64_t size, uint32_t prot, const uint64_t *pa);
	/* bytes of n ranges { start, end } of as that its own page table has present, whatever memory they map, or a negative errno. For
	   window memory that several processes map: what this one has touched (a read can bring up to 15 neighbours). Any caller. May sleep */
	int64_t (UM_HCALL *mapped_present)(um_as_t as, const uint64_t (*r)[2], uint32_t n); /* [SLEEP] */
	/* the n = size / 4096 <= UM_HOSTED_TAKE guest pages pa[i] become fresh private read/write memory of as's process at
	   [va, va + size), in one step: a copy is made at a spare place first and then moved over va, so no thread of the process ever sees the
	   range half made. What was mapped at va before is gone. 1: done, 0: refused (no memory or no map left: nothing at va changed),
	   a negative errno: bad arguments, or as is gone. The caller has taken every other mapping of the pages away. Any caller; may sleep */
	int64_t (UM_HCALL *hand_give)(um_as_t as, uint64_t va, uint64_t size, const uint64_t *pa); /* [SLEEP] */
	/* [va, va + size) of as, host-owned private memory with the rights prot, at most UM_HOSTED_FOLD pages: those that hold nothing of their own
	   (never written, or given up) are unmapped; bit i of *bits: page i stays. The program cannot write between the look and the unmap: it
	   has no access meanwhile, and a fault it takes for that waits in the caller's locks. 0 or a negative errno: nothing changed */
	/* [SLEEP] */
	int64_t (UM_HCALL *hosted_fold)(um_as_t as, uint64_t va, uint64_t size, uint32_t prot, uint64_t *bits);
	/* Linux-owned file mappings (prototype): an as_batch map op whose pa has UM_FS_PA set maps the file of a
	   slot, never executable: UM_FS_PA | slot << UM_FS_SLOT_SHIFT | file offset, MAP_SHARED; with UM_FS_PRIV too: MAP_PRIVATE, the program's own
	   copy on write. Only in-process address spaces. A mapping does not need the slot once it is made.
	   fs_open: a slot with an fd of its own on f. write: open for writing too, so an overlay file is copied up here; *copied: 1 if it was. The
	   slot, or a negative errno. May sleep. fs_close: the slot is free again; no map op with it may be under way */
	int64_t (UM_HCALL *fs_open)(um_hfd_t f, uint32_t write, uint32_t *copied); /* [SLEEP] */
	int64_t (UM_HCALL *fs_close)(uint32_t slot); /* [SLEEP] */
	/* TEST (um_fs_check): what as's process maps of the files of open slots, and all its private file mappings (pa: UM_FS_PA | UM_FS_PRIV | va),
	   by address. How many, or a negative errno. May sleep */
	int64_t (UM_HCALL *fs_maps)(um_as_t as, struct um_fs_map *out, uint32_t max); /* [SLEEP, test] */
	/* For the waiter of a spin lock: the calling host thread sleeps while *word == val, until kb_futex_wake on word
	   or deadline_ns (now_ns clock). It keeps its slot and its interrupt state; a signal may end the sleep early.
	   The caller looks again in every case */
	void (UM_HCALL *lock_wait)(volatile uint32_t *word, uint32_t val, uint64_t deadline_ns); /* [SPIN] */
	/* bytes that Linux can still give before it has to end a process: the container's limit or the machine's memory,
	   whichever is nearer; swap and file cache that can go count. A negative errno: not known. One caller at
	   a time */
	int64_t (UM_HCALL *mem_room)(void); /* [SLEEP] */
	/* how many mappings Linux allows one process. The host gives back those that the kernel can ask for again (its own
	   pages) when a process reaches it, so only the pieces of host-owned memory have to stay well below it */
	uint64_t (UM_HCALL *map_limit)(void);
	/* For the record of long waits. ask 1: take the first look at the n slots of w and ask their threads for their call chains, by a
	   signal. Then, after some milliseconds, the same w with ask 0 for the answers. The first call ever turns the marks on
	   that slots need for it; n can be 0. One caller at a time. 0 or a negative errno */
	int64_t (UM_HCALL *slot_where)(struct um_slot_where *w, uint32_t n, uint32_t ask); /* [SLEEP] */
	/* bit i of *bits: page i of the n <= 64 host pages at pa in the DAX window is in Linux's page cache now, so reading it starts no I/O. Nothing
	   is read or mapped. A page that this process has not mapped counts as absent. A negative errno: Linux does not tell (the file belongs
	   to someone else, where it calls every page present), or the pages are not all in one extent */
	int64_t (UM_HCALL *dax_resident)(uint64_t pa, uint32_t n, uint64_t *bits);
	/* of the calling host thread, since it began: u[0] processor time in ns (may lag by a tick), u[1] times it waited, u[2] times it was put
	   aside for another, u[3] faults that read from a disk */
	void (UM_HCALL *thread_use)(uint64_t u[4]);
};
#define UM_FS_PA         (1ull << 52)
#define UM_FS_PRIV       (1ull << 53)
#define UM_FS_SLOT_SHIFT 40
#define UM_FS_SLOTS      4096u
#define UM_HOSTED_PA    (1ull << 51)
#define UM_HA_FREE   0u
#define UM_HA_DROP   1u
#define UM_HA_SETTLE 2u
#define UM_HA_FILL   3u         /* hosted_advise: each page gets memory of its own now */
#define UM_HA_MAP_RW 4u
#define UM_HA_MAP_R  5u
#define UM_HA_UNMAP  6u
#define UM_HA_PROT   8u         /* and UM_PROT_READ, UM_PROT_WRITE */
#define UM_HOSTED_FOLD 64u
#define UM_IP_AS_REUSE  1u
#define UM_IP_AS_FRESH  2u
#define UM_HOSTED_TAKE  16u
#define UM_IP_CLONE_MAX 1024u        /* ranges of one clone */
#ifndef __cplusplus
_Static_assert(__builtin_offsetof(struct um_slot_ops_b1, slot_claim) == __builtin_offsetof(struct um_slot_ops, slot_claim) &&
    __builtin_offsetof(struct um_slot_ops_b1, slot_release) == __builtin_offsetof(struct um_slot_ops, slot_release) &&
    __builtin_offsetof(struct um_slot_ops_b1, set_slot_entry) == __builtin_offsetof(struct um_slot_ops, set_slot_entry) &&
    __builtin_offsetof(struct um_slot_ops_b1, host_yield) == sizeof(struct um_slot_ops),
    "um_slot_ops_b1: the struct um_slot_ops prefix, then the added fields");
#endif
/* the um_slot_ops_b1 field f is present in o (built by a host that knows it) */
#define UM_SLOT_OPS_HAS(o, f) ((o)->size >= __builtin_offsetof(struct um_slot_ops_b1, f) + sizeof(void *) && (o)->f != 0)

#endif
