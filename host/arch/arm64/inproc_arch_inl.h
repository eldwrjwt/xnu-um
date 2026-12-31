/* inproc_arch.h for arm64. Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef UM_INPROC_ARCH_INL_H
#define UM_INPROC_ARCH_INL_H
#define IP_PG        4096ull                  /* Linux's page; Darwin's 16 KiB are four of them. ia_check refuses another one */
#define IP_PGSH      12
#define IA_ASZ       65536ull
#define IA_TASK_TOP  0x1000000000000ull       /* 48 bits; more only for who asks mmap for it */
#define IA_RSEQ_SIG  0xd428bc00u              /* brk #0x45e0 */
static inline uint64_t ia_ticks(void)
{
	uint64_t t;
	__asm__ volatile("mrs %0, cntvct_el0" : "=r"(t));
	return t;
}
/* some 50 ns, as the spins that count it expect: yield alone is over at once on most CPUs */
static inline void ia_pause(void)
{
	uint64_t f;
	__asm__ ("mrs %0, cntfrq_el0" : "=r"(f));
	const uint64_t t = ia_ticks(), n = f / 20000000 + 1;
	do
		__asm__ volatile("yield");
	while (ia_ticks() - t < n);
}
static inline uint64_t ia_tp(void) { return (uint64_t)(uintptr_t)__builtin_thread_pointer(); }
/* IA_ bits of a fault from its ESR */
static inline uint32_t ia_esr_access(uint64_t esr)
{
	const uint32_t ec = (uint32_t)(esr >> 26) & 63, there = (esr & 0x3c) == 0x0c ? IA_THERE : 0;
	if (ec == 0x20 || ec == 0x21)
		return IA_EXEC | there;
	/* bit 6: a write; bit 8: cache maintenance, which always says write but needs only read rights */
	return ((ec == 0x24 || ec == 0x25) && (esr & 0x140) == 0x40 ? IA_WRITE : 0) | there;
}
static inline void ia_keys_open(void) { }
static inline void ia_code_changed(uint64_t a, uint64_t n)
{
	__builtin___clear_cache((char *)(uintptr_t)a, (char *)(uintptr_t)(a + n));
}
#endif
