/*
 * xnu-um x86_64: user <-> kernel copy engine.
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * Derived from Apple's osfmk/x86_64/copyio.c (argument validation, return codes, copypv chunking):
 *   Copyright (c) 2009-2020 Apple Inc. All rights reserved.
 *   @APPLE_OSREFERENCE_LICENSE_HEADER_START@ ... (APSL 2.0, see the stock file) @APPLE_OSREFERENCE_LICENSE_HEADER_END@
 *
 * Replaces copyio.o. In xnu-um the user address space is a separate host process (SKAS stub), so the
 * kernel cannot dereference user VAs. Every user access walks page by page: um_pmap_user_access() looks
 * up the user mapping in the pmap_um radix table and runs the copy on the physmap alias of the page
 * while the pmap lock pins it. If the page is not mapped with the needed access, vm_fault() is run on
 * the thread's map (only when blocking is allowed) and the lookup is retried, for as long as vm_fault()
 * succeeds (see um_cio_fault), as stock does; EFAULT when vm_fault() fails.
 * Copies whose "user" side is a kernel address (kernel threads, cppvKmap) are plain memcpy after a
 * translation check (EFAULT instead of a recoverable kernel fault).
 */
#include <mach_assert.h>
#include <string.h>
#include <sys/errno.h>
#include <i386/param.h>
#include <i386/misc_protos.h>
#include <i386/cpu_data.h>
#include <i386/machine_cpu.h>
#include <i386/machine_routines.h>
#include <vm/pmap.h>
#include <vm/vm_map.h>
#include <vm/vm_map_xnu.h>
#include <vm/vm_kern.h>
#include <vm/vm_fault.h>
#include <kern/sched_prim.h>
#include <kern/locks.h>
#include <kern/thread.h>
#include <kern/copyout_shim.h>
#include <kern/zalloc_internal.h>

#include "um_private.h"
#include "um_pmap_core.h"
#include "um_shm.h"
#include "um_hosted.h"
#include "um_ho_adopt.h"
#include "um_pcislot.h"
#include "um_fs.h"

#undef copyin
#undef copyout

/* um_pmap.c */
bool um_pmap_user_access(struct pmap *pmap, uint64_t va, uint32_t access,
    void (*fn)(void *kva, void *ctx), void *ctx);
int um_pmap_user_access_k(struct pmap *pmap, uint64_t va, uint32_t access, const void *kbuf, uint64_t klen,
    bool kwrite, void (*fn)(void *kva, void *ctx), void *ctx);
bool um_pmap_user_access_fast(struct pmap *pmap, uint64_t va, uint32_t access, const void *kbuf, uint64_t klen,
    bool kwrite, void (*fn)(void *kva, void *ctx), void *ctx);
uint64_t um_pmap_kslot_peek(uint64_t va);
void um_pmap_khist_dump(uint64_t va);
extern uint64_t um_kfault_count[UM_MAX_CPUS];   /* um_kfault.c */

/* the kernel side of a copy stays absent after every re-touch: say what the kernel pmap holds, then panic */
static void __attribute__((noreturn, noinline))
um_cio_kside_lost(int type, const char *k, vm_size_t len, bool write)
{
	uint64_t kf = 0;

	for (uint32_t i = 0; i < UM_MAX_CPUS; i++) {
		kf += um_kfault_count[i];
	}
	um_pmap_khist_dump((uint64_t)(uintptr_t)k);
	panic("xnu-um copyio: kernel buffer %p (+0x%lx) keeps going away: type %d write %d slot 0x%llx last-page slot "
	    "0x%llx kfaults %llu", k, len, type, (int)write, um_pmap_kslot_peek((uint64_t)(uintptr_t)k),
	    um_pmap_kslot_peek((uint64_t)(uintptr_t)k + len - 1), kf);
}

const int copysize_limit_panic = (64 * MB);

#define COPYIN          0       /* from user virtual to kernel virtual */
#define COPYOUT         1       /* from kernel virtual to user virtual */
#define COPYINSTR       2       /* string variant of copyin */
#define COPYINPHYS      3       /* from user virtual to kernel physical */
#define COPYOUTPHYS     4       /* from kernel physical to user virtual */
#define COPYINATOMIC32  5
#define COPYINATOMIC64  6
#define COPYOUTATOMIC32 7
#define COPYOUTATOMIC64 8

struct um_cio {
	int        type;
	char      *kaddr;      /* kernel side of this chunk (virtual; physmap alias for *PHYS) */
	vm_size_t  len;        /* chunk length */
	vm_size_t  done;       /* COPYINSTR: bytes copied in this chunk */
	bool       nul;        /* COPYINSTR: terminator copied */
};

/* runs under the pmap lock: must not fault on the kernel side (callers pre-touch it) */
static void
um_cio_fn(void *uva, void *ctx)
{
	struct um_cio *c = ctx;

	switch (c->type) {
	case COPYIN:
	case COPYINPHYS:
		memcpy(c->kaddr, uva, c->len);
		break;
	case COPYOUT:
	case COPYOUTPHYS:
		memcpy(uva, c->kaddr, c->len);
		break;
	case COPYINATOMIC32:
		*(uint32_t *)(void *)c->kaddr = __atomic_load_n((uint32_t *)uva, __ATOMIC_RELAXED);
		break;
	case COPYINATOMIC64:
		*(uint64_t *)(void *)c->kaddr = __atomic_load_n((uint64_t *)uva, __ATOMIC_RELAXED);
		break;
	case COPYOUTATOMIC32:
		__atomic_store_n((uint32_t *)uva, *(uint32_t *)(void *)c->kaddr, __ATOMIC_RELAXED);
		break;
	case COPYOUTATOMIC64:
		__atomic_store_n((uint64_t *)uva, *(uint64_t *)(void *)c->kaddr, __ATOMIC_RELAXED);
		break;
	case COPYINSTR: {
		const char *s = uva;
		vm_size_t i;
		for (i = 0; i < c->len; i++) {
			c->kaddr[i] = s[i];
			if (s[i] == '\0') {
				i++;
				c->nul = true;
				break;
			}
		}
		c->done = i;
		break;
	}
	}
}

static inline bool
um_cio_is_atomic(int type)
{
	return type >= COPYINATOMIC32 && type <= COPYOUTATOMIC64;
}

static inline bool
um_cio_is_in(int type)
{
	return type == COPYIN || type == COPYINSTR || type == COPYINPHYS ||
	       type == COPYINATOMIC32 || type == COPYINATOMIC64;
}

/*
 * Fault the kernel side of a chunk in before the copy runs under the pmap spin lock
 * (pageable kernel memory). Writes use an atomic add of 0 so concurrent writers are not lost. It is an asm
 * `lock addb`: clang deletes an idempotent __atomic_fetch_add(p, 0) whose result is unused, which left the
 * destination of every copyin untouched (P1 2026-12-23: the first write then faulted inside the pmap lock,
 * where vm_fault refuses to run, in ipc_kmsg_copyin_body's pageable ipc_kernel_copy_map buffer).
 */
static void
um_cio_touch_kernel(char *k, vm_size_t len, bool write)
{
	char *last = k + len - 1;

	for (char *p = k;; p = (char *)trunc_page((uintptr_t)p) + PAGE_SIZE) {
		if (p > last) {
			break;
		}
		if (write) {
			__asm__ volatile ("lock addb $0, %0" : "+m" (*p) : : "memory", "cc");
		} else {
			(void)*(volatile char *)p;
		}
	}
}

static inline bool
um_cio_can_fault(void)
{
	return preemption_enabled() && ml_get_interrupts_enabled() && current_thread() != THREAD_NULL;
}

#include "um_fs_copyio.h"       /* file mappings that belong to Linux */

static uint64_t
um_cio_kfaults(void)
{
	uint64_t kf = 0;

	for (uint32_t i = 0; i < UM_MAX_CPUS; i++) {
		kf += um_kfault_count[i];
	}
	return kf;
}

/*
 * The kernel side is pageable kernel memory (ipc_kernel_map, IOMallocPageable) that pageout keeps unmapping between
 * the re-touch and the pmap lock (seen in msgstress under memory pressure: page on the inactive queue, kernel slot 0).
 * Copy through a wired bounce buffer instead: the pmap lock only covers the user side, the kernel side is copied with
 * faults allowed. Same result as the direct copy; only taken after several lost re-touches.
 * um_cio_bounce_st: bounces, bounces where the re-touches took no kernel fault (would mean a stale host mapping).
 */
uint64_t um_cio_bounce_st[2];

/*
 * Fault retry. Stock copyio takes a recoverable #PF and restarts the copy for as long as vm_fault succeeds, so a
 * page that changes again between the fault and the access (another thread's mmap MAP_FIXED or munmap + mmap over
 * the buffer, pageout, a native range clip) is simply faulted again. xnu-um used to give up after one fault round:
 * read() into a mapping another thread kept replacing failed with EFAULT on a valid address. Now every round goes
 * through the ordinary vm_fault path, so the stock protection and validity checks decide each time: EFAULT as soon
 * as vm_fault fails or the context cannot fault. No lock is held across rounds (the pmap lock is dropped before the
 * fault). After um_cio_ftries rounds every further round first leaves the loop if the thread is being aborted
 * (termination: the thread never becomes unkillable) and yields (mutex_pause blocks briefly, a preemption point),
 * so a writer that keeps changing the page gets to finish.
 * um_cio_ef_st: [0] chunks that passed um_cio_ftries rounds (a livelock shows here), [1] EFAULT, context cannot
 * fault, [2] EFAULT from vm_fault, [3] chunks that needed a second fault round, [4] EFAULT, thread aborted,
 * [5] kernel-map pages that needed a second fault round. boot-arg um_cio_ftries [16].
 */
uint64_t um_cio_ef_st[6];
static TUNABLE(uint32_t, um_cio_ftries, "um_cio_ftries", 16);

/* one fault round for va (round 0 = the first); 0, or EFAULT when the copy must fail */
static int
um_cio_fault(vm_map_t map, vm_map_offset_t va, vm_prot_t prot, uint32_t round, bool kmap)
{
	/* a device register window has no host page, and vm_fault "succeeds" on it: EFAULT, not a retry */
	if (__improbable(um_pcislot_on) && um_pcislot_user_hit(vm_map_pmap(map), (uint64_t)va, true)) {
		return EFAULT;
	}
	if (!um_cio_can_fault()) {
		os_atomic_inc(&um_cio_ef_st[1], relaxed);
		return EFAULT;
	}
	if (round == 1) {
		os_atomic_inc(&um_cio_ef_st[kmap ? 5 : 3], relaxed);
	}
	if (round >= um_cio_ftries) {
		if (round == um_cio_ftries) {
			os_atomic_inc(&um_cio_ef_st[0], relaxed);
		}
		if (thread_should_abort(current_thread())) {
			os_atomic_inc(&um_cio_ef_st[4], relaxed);
			return EFAULT;
		}
		mutex_pause(0);
	}
	/* private memory that Linux comes to own on the first touch (um_ho_adopt_map.h); 0: stock's fault */
	const int ht = kmap || __probable(!um_hosted_on) ? 0 : um_hosted_touch(map, va, prot);
	if (ht == 1) {
		return 0;
	}
	if (ht == 2 && thread_should_abort(current_thread())) {
		return EFAULT;                  /* the task is being ended, and waits for memory no longer. An ordinary signal: stock's fault below */
	}
	if (vm_fault(map, va, prot, FALSE, VM_KERN_MEMORY_NONE, THREAD_UNINT, NULL, 0) != KERN_SUCCESS) {
		os_atomic_inc(&um_cio_ef_st[2], relaxed);
		return EFAULT;
	}
	return 0;
}

static int
um_cio_bounce(pmap_t pmap, user_addr_t va, uint32_t access, struct um_cio *c, bool touch_faulted)
{
	char *k = c->kaddr, *b = kalloc_data(c->len, Z_WAITOK | Z_NOFAIL);
	int r;

	if (c->type == COPYOUT) {
		memcpy(b, k, c->len);
	}
	c->kaddr = b;
	r = um_pmap_user_access_k(pmap, va, access, NULL, 0, false, um_cio_fn, c);
	c->kaddr = k;
	if (r > 0 && (c->type == COPYIN || c->type == COPYINSTR)) {
		memcpy(k, b, c->type == COPYINSTR ? c->done : c->len);
	}
	kfree_data(b, c->len);
	um_cio_bounce_st[0]++;
	if (!touch_faulted) {
		um_cio_bounce_st[1]++;
	}
	return r;
}

/*
 * va is mapped, and for a write its kernel pmap entry allows writing. No lock. The kernel image and physmap aliases
 * have no entry (0): mapped is all that is known about them, as before.
 */
static inline bool
um_cio_kernel_mapped(vm_offset_t va, bool write)
{
	if (pmap_find_phys(kernel_pmap, va) == 0) {
		return false;
	}
	if (write) {
		umpt_entry_t e = um_pmap_kslot_peek(va);
		return !(e & UMPT_VALID) || (umpt_prot(e) & UMP_W);
	}
	return true;
}

/*
 * translation check for the kernel-map case (fault it in if pageable and allowed). A present page that is not writable
 * is treated like an absent one: vm_fault decides (copy-on-write), and a read-only page gives EFAULT, not a fatal fault
 */
static bool
um_cio_kernel_ok(vm_map_t map, vm_offset_t va, vm_size_t len, bool write)
{
	vm_offset_t end = va + len, p;

	for (p = trunc_page(va); p < end; p += PAGE_SIZE) {
		/* the page can be taken away again after the fault (pageable kernel memory): fault again, as stock */
		for (uint32_t round = 0; !um_cio_kernel_mapped(p, write); round++) {
			if (um_cio_fault(map, p, VM_PROT_READ | (write ? VM_PROT_WRITE : 0), round, true) != 0) {
				return false;
			}
		}
	}
	return true;
}

static int
um_copyio_kernel(int copy_type, vm_map_t map, user_addr_t uaddr, char *kaddr, vm_size_t nbytes,
    vm_size_t *lencopied)
{
	bool in = um_cio_is_in(copy_type);
	char *src, *dst;

	if (copy_type == COPYINPHYS || copy_type == COPYOUTPHYS) {
		kaddr = um_phystokv((uint64_t)(uintptr_t)kaddr);
	}
	if (copy_type == COPYINSTR) {
		vm_size_t i = 0;
		const char *s = (const char *)uaddr;
		while (i < nbytes) {
			if ((i == 0 || ((uaddr + i) & PAGE_MASK) == 0) &&
			    !um_cio_kernel_ok(map, (vm_offset_t)(uaddr + i), 1, false)) {
				return EFAULT;
			}
			kaddr[i] = s[i];
			if (s[i++] == '\0') {
				*lencopied = i;
				return 0;
			}
		}
		*lencopied = i;
		return ENAMETOOLONG;
	}
	if (!um_cio_kernel_ok(map, (vm_offset_t)uaddr, nbytes, !in)) {
		return EFAULT;
	}
	src = in ? (char *)uaddr : kaddr;
	dst = in ? kaddr : (char *)uaddr;
	memmove(dst, src, nbytes);
	return 0;
}

static int
copyio(int copy_type, user_addr_t user_addr, char *kernel_addr,
    vm_size_t nbytes, vm_size_t *lencopied, int use_kernel_map)
{
	thread_t        thread = current_thread();
	vm_map_t        map;
	pmap_t          pmap;
	bool            in = um_cio_is_in(copy_type);
	bool            phys = (copy_type == COPYINPHYS || copy_type == COPYOUTPHYS);
	uint32_t        access = in ? UM_PROT_READ : UM_PROT_WRITE;
	vm_size_t       copied = 0;

	if (__improbable(nbytes > copysize_limit_panic)) {
		return EINVAL;
	}
	if (__improbable(nbytes == 0)) {
		return 0;
	}

	map = thread->map;
	pmap = map->pmap;

	if (!phys) {
		if (__improbable((vm_offset_t)kernel_addr < VM_MIN_KERNEL_AND_KEXT_ADDRESS)) {
			panic("Invalid copy parameter, copy type: %d, kernel address: %p", copy_type, kernel_addr);
		}
		zone_element_bounds_check((vm_offset_t)kernel_addr, nbytes);
	}

	/* Sanity and security check for addresses to/from a user */
	if (__improbable(((pmap != kernel_pmap) && (use_kernel_map == 0)) &&
	    ((nbytes && (user_addr + nbytes <= user_addr)) || ((user_addr + nbytes) > vm_map_max(map))))) {
		return EFAULT;
	}
	if (copy_type >= COPYINATOMIC32 && copy_type <= COPYOUTATOMIC64) {
		if (__improbable(pmap == kernel_pmap)) {
			return EFAULT;
		}
	}

	if (use_kernel_map || pmap == kernel_pmap) {
		return um_copyio_kernel(copy_type, use_kernel_map ? kernel_map : map, user_addr, kernel_addr,
		           nbytes, lencopied);
	}

	while (copied < nbytes) {
		struct um_cio c;
		user_addr_t va = user_addr + copied;
		vm_size_t chunk = MIN(nbytes - copied, PAGE_SIZE - (va & PAGE_MASK));
		int tries, ktries, ftries = 0;
		uint64_t kf0 = 0;

		c.type = copy_type;
		c.len = chunk;
		c.done = 0;
		c.nul = false;
		if (phys) {
			/* the physical side is chunked by copypv to one physical page */
			c.kaddr = (char *)um_phystokv((uint64_t)(uintptr_t)kernel_addr + copied);
		} else {
			c.kaddr = kernel_addr + copied;
		}

		/* P-PERF10 (b): no pmap lock when both sides are resident (wired kernel side, ref/mod already set) */
		for (tries = 0, ktries = 0;
		    !um_pmap_user_access_fast(pmap, va, access, phys ? NULL : c.kaddr, chunk, in, um_cio_fn, &c); tries++) {
			if (__improbable(um_fs_on) && um_fs_direct(pmap, va, access, &c, phys, in)) {
				break;
			}
			if (tries == 0 && !phys) {
				um_cio_touch_kernel(c.kaddr, chunk, in);
			}
			if (__improbable(um_fs_on)) {
				const int fr = um_fs_copyio(map, pmap, va, access, &c, phys, in, &ftries);
				if (fr == UM_FS_CIO_DONE) {
					break;
				}
				if (fr == UM_FS_CIO_EFAULT) {
					return EFAULT;
				}
				if (fr == UM_FS_CIO_AGAIN) {
					tries--;
					continue;
				}
			}
			int r = um_pmap_user_access_k(pmap, va, access, phys ? NULL : c.kaddr, chunk, in, um_cio_fn, &c);
			if (r > 0) {
				break;
			}
			if (r < 0) {
				/* the kernel side (pageable kernel memory) went away after the pre-touch: touch it again */
				if (++ktries == 1) {
					kf0 = um_cio_kfaults();
				}
				if (ktries <= 4 || um_cio_is_atomic(copy_type) || !um_cio_can_fault()) {
					if (ktries > 64) {
						um_cio_kside_lost(copy_type, c.kaddr, chunk, in);
					}
					um_cio_touch_kernel(c.kaddr, chunk, in);
					tries--;
					continue;
				}
				/* still lost after 4 re-touches: copy through a wired bounce buffer */
				r = um_cio_bounce(pmap, va, access, &c, um_cio_kfaults() != kf0);
				if (r > 0) {
					break;
				}
				/* r == 0: the user side is not accessible; fault it in below */
			}
			/* shared or purgeable memory that Linux owns; after eight rounds stock's fault decides */
			if (__improbable(um_shm_on) && tries < 8 && !um_cio_is_atomic(copy_type) && um_cio_can_fault() && um_shm_fault(map, va, access)) {
				continue;
			}
			/* only in the first round: when the host's copy failed on such a range, vm_fault has to look at the page */
			if (__improbable(um_fs_on) && tries == 0 && !um_cio_is_atomic(copy_type) && um_fs_fault(map, va, access)) {
				continue;
			}
			if (um_cio_fault(map, vm_map_trunc_page(va, PAGE_MASK),
			    in ? VM_PROT_READ : (VM_PROT_READ | VM_PROT_WRITE), (uint32_t)tries, false) != 0) {
				/* lencopied is not updated on EFAULT (stock semantics) */
				return EFAULT;
			}
		}

		if (copy_type == COPYINSTR) {
			copied += c.done;
			if (c.nul) {
				*lencopied = copied;
				return 0;
			}
			continue;
		}
		copied += chunk;
	}

	if (copy_type == COPYINSTR) {
		/* no more room in the buffer and no NUL terminator seen */
		*lencopied = copied;
		return ENAMETOOLONG;
	}
	return 0;
}

static int
copyio_phys(addr64_t source, addr64_t sink, vm_size_t csize, int which)
{
	char        *paddr;
	user_addr_t vaddr;
	int         ctype;

	if (which & cppvPsnk) {
		paddr  = (char *)sink;
		vaddr  = (user_addr_t)source;
		ctype  = COPYINPHYS;
	} else {
		paddr  = (char *)source;
		vaddr  = (user_addr_t)sink;
		ctype  = COPYOUTPHYS;
		CALL_COPYOUT_SHIM_PHYS((void *)um_phystokv(source), sink, csize)
	}
	return copyio(ctype, vaddr, paddr, csize, NULL, which & cppvKmap);
}

int
copyinmsg(const user_addr_t user_addr, void *kernel_addr, mach_msg_size_t nbytes)
{
	return copyio(COPYIN, user_addr, kernel_addr, nbytes, NULL, 0);
}

int
copyin(const user_addr_t user_addr, void *kernel_addr, vm_size_t nbytes)
{
	return copyio(COPYIN, user_addr, kernel_addr, nbytes, NULL, 0);
}

int
copyin_atomic32(const user_addr_t user_addr, uint32_t *kernel_addr)
{
	if (user_addr & 3) {
		return EINVAL;
	}
	return copyio(COPYINATOMIC32, user_addr, (char *)(uintptr_t)kernel_addr, 4, NULL, 0);
}

int
copyin_atomic32_wait_if_equals(const user_addr_t user_addr, uint32_t value)
{
	uint32_t u32;
	int result = copyin_atomic32(user_addr, &u32);
	if (__improbable(result)) {
		return result;
	}
	if (u32 != value) {
		return ESTALE;
	}
	cpu_pause();
	return 0;
}

int
copyin_atomic64(const user_addr_t user_addr, uint64_t *kernel_addr)
{
	if (user_addr & 7) {
		return EINVAL;
	}
	return copyio(COPYINATOMIC64, user_addr, (char *)(uintptr_t)kernel_addr, 8, NULL, 0);
}

int
copyout_atomic32(uint32_t value, user_addr_t user_addr)
{
	if (user_addr & 3) {
		return EINVAL;
	}
	return copyio(COPYOUTATOMIC32, user_addr, (char *)&value, 4, NULL, 0);
}

int
copyout_atomic64(uint64_t value, user_addr_t user_addr)
{
	if (user_addr & 7) {
		return EINVAL;
	}
	return copyio(COPYOUTATOMIC64, user_addr, (char *)&value, 8, NULL, 0);
}

int
copyinstr(const user_addr_t user_addr, char *kernel_addr, vm_size_t nbytes, vm_size_t *lencopied)
{
	*lencopied = 0;

	return copyio(COPYINSTR, user_addr, kernel_addr, nbytes, lencopied, 0);
}

int
copyoutmsg(const void *kernel_addr, user_addr_t user_addr, mach_msg_size_t nbytes)
{
	CALL_COPYOUT_SHIM_MSG(kernel_addr, user_addr, (vm_size_t)nbytes)
	return copyio(COPYOUT, user_addr, (char *)(uintptr_t)kernel_addr, nbytes, NULL, 0);
}

int
copyout(const void *kernel_addr, user_addr_t user_addr, vm_size_t nbytes)
{
	CALL_COPYOUT_SHIM_NRML(kernel_addr, user_addr, nbytes)
	return copyio(COPYOUT, user_addr, (char *)(uintptr_t)kernel_addr, nbytes, NULL, 0);
}

#if (DEBUG || DEVELOPMENT)
/* stock: fault-recoverable kernel copy. xnu-um: checked translation, then a plain copy */
int
verify_write(const void *source, void *dst, size_t size)
{
	int rc = 0;

	disable_preemption();
	if (!um_cio_kernel_ok(kernel_map, (vm_offset_t)source, size, false) ||
	    !um_cio_kernel_ok(kernel_map, (vm_offset_t)dst, size, true)) {
		rc = EFAULT;
	} else {
		memmove(dst, source, size);
	}
	enable_preemption();
	return rc;
}
#endif

kern_return_t
copypv(addr64_t src64, addr64_t snk64, unsigned int size, int which)
{
	unsigned int lop, csize;
	int bothphys = 0;

	KERNEL_DEBUG(0xeff7004c | DBG_FUNC_START, (unsigned)src64,
	    (unsigned)snk64, size, which, 0);

	if ((which & (cppvPsrc | cppvPsnk)) == 0) {
		panic("copypv: no more than 1 parameter may be virtual");
	}
	if ((which & (cppvPsrc | cppvPsnk)) == (cppvPsrc | cppvPsnk)) {
		bothphys = 1;
	}
	while (size) {
		if (bothphys) {
			lop = (unsigned int)(PAGE_SIZE - (snk64 & (PAGE_SIZE - 1)));
			if (lop > (unsigned int)(PAGE_SIZE - (src64 & (PAGE_SIZE - 1)))) {
				lop = (unsigned int)(PAGE_SIZE - (src64 & (PAGE_SIZE - 1)));
			}
		} else {
			if (which & cppvPsrc) {
				lop = (unsigned int)(PAGE_SIZE - (src64 & (PAGE_SIZE - 1)));
			} else {
				lop = (unsigned int)(PAGE_SIZE - (snk64 & (PAGE_SIZE - 1)));
			}
		}
		csize = size;
		if (lop < size) {
			csize = lop;
		}
		if (bothphys) {
			memmove(um_phystokv(snk64), um_phystokv(src64), csize);
		} else {
			if (copyio_phys(src64, snk64, csize, which)) {
				return KERN_FAILURE;
			}
		}
		size  -= csize;
		snk64 += csize;
		src64 += csize;
	}
	KERNEL_DEBUG(0xeff7004c | DBG_FUNC_END, (unsigned)src64,
	    (unsigned)snk64, size, which, 0);

	return KERN_SUCCESS;
}

/*
 * Boot selftest (2026-12-23, gpu agent's readBytes finding): copypv between a RAM page and the physmap alias of a
 * GPU-window page, in both directions, the way IOMemoryDescriptor::readBytes / writeBytes call it (one side
 * physical, the other a kernel VA, cppvKmap). Prints "xnu-um copypv selftest: PASS" or FAIL. Called by um_gpumem_start
 * with the first page of the window (not without a window). Before the fix kvtophys of a window alias was 0, so both
 * copies returned KERN_FAILURE and moved nothing.
 * Nothing else owns that page. The assert checks it: the window starts as zeros, and the test leaves zeros behind.
 */
#include <kern/assert.h>
#include <kern/kalloc.h>

void um_copypv_selftest(uint64_t pa);

void
um_copypv_selftest(uint64_t pa)
{
	uint8_t *ram, *win;
	kern_return_t k1, k2;
	unsigned bad1 = 0, bad2 = 0;

	ram = kalloc_data(PAGE_SIZE, Z_WAITOK | Z_ZERO);
	win = um_phystokv(pa);
	if (ram == NULL) {
		printf("xnu-um copypv selftest: skipped (no memory)\n");
		return;
	}
	for (unsigned i = 0; i < PAGE_SIZE; i++) {
		assertf(win[i] == 0, "um_copypv_selftest: page %#llx is in use (byte %u is %#x)", pa, i, win[i]);
		ram[i] = (uint8_t)(i * 7 + 1);
	}
	/* readBytes shape: source physical (RAM), sink = the window alias as a kernel VA */
	k1 = copypv(kvtophys((vm_offset_t)ram), (addr64_t)(uintptr_t)win, PAGE_SIZE,
	    cppvPsrc | cppvNoRefSrc | cppvFsnk | cppvKmap);
	for (unsigned i = 0; i < PAGE_SIZE; i++) {
		bad1 += win[i] != (uint8_t)(i * 7 + 1);
		win[i] = (uint8_t)(i * 13 + 5);
	}
	/* writeBytes shape: source = the window alias as a kernel VA, sink physical (RAM) */
	k2 = copypv((addr64_t)(uintptr_t)win, kvtophys((vm_offset_t)ram), PAGE_SIZE,
	    cppvPsnk | cppvFsnk | cppvNoModSnk | cppvKmap);
	for (unsigned i = 0; i < PAGE_SIZE; i++) {
		bad2 += ram[i] != (uint8_t)(i * 13 + 5);
	}
	printf("xnu-um copypv selftest: %s (window alias as sink: kr %d, %u bad bytes; as source: kr %d, %u bad bytes)\n",
	    k1 == KERN_SUCCESS && k2 == KERN_SUCCESS && bad1 == 0 && bad2 == 0 ? "PASS" : "FAIL", k1, bad1, k2, bad2);
	bzero(win, PAGE_SIZE);
	kfree_data(ram, PAGE_SIZE);
}
