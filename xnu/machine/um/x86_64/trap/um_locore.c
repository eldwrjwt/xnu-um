/*
 * xnu-um x86_64: C replacements for the non-trap parts of osfmk/x86_64/locore.s.
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 *
 * link.sh drops locore.o once um_cpuregs.c defines rdmsr_carefully/pmap_safe_read/
 * hw_lck_ticket_reserve_orig_allow_invalid, so everything else locore.s exported is provided here
 * (thread_exception_return/thread_bootstrap_return belong to the return-to-user loop, um_trap.c).
 *
 * The copy primitives are plain memory copies: in xnu-um the kernel never dereferences a user VA
 * (user memory lives in the stub process; um_copyio.c goes through pmap_um + physmap), so the only
 * callers that reach these with a valid pointer are kernel-to-kernel copies. A bad kernel pointer is
 * a host SIGSEGV of the kernel process (no recovery table: recover_table is empty).
 */
#include <mach/mach_types.h>
#include <sys/errno.h>
#include <stdint.h>

int _bcopy(const void *src, void *dst, vm_size_t len);
int _bcopy2(const void *src, void *dst);
int _bcopy4(const void *src, void *dst);
int _bcopy8(const void *src, void *dst);
int _bcopystr(const void *src, void *dst, vm_size_t maxlen, vm_size_t *lencopied);
int _copyin_atomic32(const char *src, uint32_t *dst);
int _copyin_atomic64(const char *src, uint64_t *dst);
int _copyout_atomic32(const uint32_t *u32, char *dst);
int _copyout_atomic64(const uint64_t *u64, char *dst);
int dtrace_nofault_copy8(const char *src, uint8_t *dst);
int dtrace_nofault_copy16(const char *src, uint16_t *dst);
int dtrace_nofault_copy32(const char *src, uint32_t *dst);
int dtrace_nofault_copy64(const char *src, uint64_t *dst);
void vstart_trap_handler(void) __attribute__((noreturn));

int
_bcopy(const void *src, void *dst, vm_size_t len)
{
	__builtin_memmove(dst, src, len);
	return 0;
}

int
_bcopy2(const void *src, void *dst)
{
	*(volatile uint16_t *)dst = *(const volatile uint16_t *)src;
	return 0;
}

int
_bcopy4(const void *src, void *dst)
{
	*(volatile uint32_t *)dst = *(const volatile uint32_t *)src;
	return 0;
}

int
_bcopy8(const void *src, void *dst)
{
	*(volatile uint64_t *)dst = *(const volatile uint64_t *)src;
	return 0;
}

/* locore.s semantics: dst may be NULL (count only); *lencopied includes the NUL */
int
_bcopystr(const void *src, void *dst, vm_size_t maxlen, vm_size_t *lencopied)
{
	const char *s = src;
	char *d = dst;
	vm_size_t n = 0;
	int err = ENAMETOOLONG;

	while (n < maxlen) {
		char c = s[n];
		if (d != NULL) {
			d[n] = c;
		}
		n++;
		if (c == 0) {
			err = 0;
			break;
		}
	}
	if (lencopied != NULL) {
		*lencopied = n;
	}
	return err;
}

int
_copyin_atomic32(const char *src, uint32_t *dst)
{
	*dst = __c11_atomic_load((_Atomic uint32_t *)(uintptr_t)src, __ATOMIC_RELAXED);
	return 0;
}

int
_copyin_atomic64(const char *src, uint64_t *dst)
{
	*dst = __c11_atomic_load((_Atomic uint64_t *)(uintptr_t)src, __ATOMIC_RELAXED);
	return 0;
}

int
_copyout_atomic32(const uint32_t *u32, char *dst)
{
	__c11_atomic_store((_Atomic uint32_t *)(uintptr_t)dst, *u32, __ATOMIC_RELAXED);
	return 0;
}

int
_copyout_atomic64(const uint64_t *u64, char *dst)
{
	__c11_atomic_store((_Atomic uint64_t *)(uintptr_t)dst, *u64, __ATOMIC_RELAXED);
	return 0;
}

/* DTrace is stubbed in xnu-um (xnu/build md-policy): report failure so callers fall back */
int dtrace_nofault_copy8(const char *src, uint8_t *dst)   { (void)src; (void)dst; return EFAULT; }
int dtrace_nofault_copy16(const char *src, uint16_t *dst) { (void)src; (void)dst; return EFAULT; }
int dtrace_nofault_copy32(const char *src, uint32_t *dst) { (void)src; (void)dst; return EFAULT; }
int dtrace_nofault_copy64(const char *src, uint64_t *dst) { (void)src; (void)dst; return EFAULT; }

/* referenced only by i386_init.c's early IDT (replaced); keep the symbol for the link */
void
vstart_trap_handler(void)
{
	__builtin_trap();
}

/* empty recovery table: trap.c iterates [recover_table, recover_table_end) */
__asm__ (
	".section __DATA,__const\n"
	".p2align 3\n"
	".globl _recover_table\n"
	".globl _recover_table_end\n"
	"_recover_table:\n"
	"_recover_table_end:\n"
	".quad 0\n"
	".text\n");
