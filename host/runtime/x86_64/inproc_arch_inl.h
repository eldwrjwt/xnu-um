/* inproc_arch.h for x86_64. Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef UM_INPROC_ARCH_INL_H
#define UM_INPROC_ARCH_INL_H
#include <sys/syscall.h>
#include <unistd.h>
#define IP_PG        4096ull
#define IP_PGSH      12
#define IA_ASZ       65536ull
#define IA_TASK_TOP  0x7ffffffff000ull
#define IA_RSEQ_SIG  0x53053053
extern uint32_t um_ip_upkru;                  /* key register of user code, 0 = keys off */
static inline void ia_pause(void) { __builtin_ia32_pause(); }
static inline uint64_t ia_ticks(void) { return __builtin_ia32_rdtsc(); }
static inline uint64_t ia_tp(void)
{
	uint64_t tp;
	__asm__ ("movq %%fs:0, %0" : "=r"(tp));
	return tp;
}
static inline void ia_keys_open(void)
{
	if (um_ip_upkru)
		__asm__ volatile("wrpkru" :: "a"(0), "c"(0), "d"(0));
}
static inline void ia_code_changed(uint64_t a, uint64_t n) { (void)a; (void)n; }
static inline int ia_check(void) { return 0; }
static inline int ia_key_set(uint64_t va, uint64_t size, int prot, int key) { return (int)syscall(SYS_pkey_mprotect, va, size, prot, key); }
static inline void ia_thread_init(struct ipthr *h) { (void)h; }
static inline uint64_t ia_pc(const siginfo_t *si, const ucontext_t *uc, const struct ipthr *h)
{
	(void)si;
	(void)h;
	return (uint64_t)uc->uc_mcontext.gregs[REG_RIP];
}
static inline void ia_set_pc(ucontext_t *uc, uint64_t pc) { uc->uc_mcontext.gregs[REG_RIP] = (greg_t)pc; }
/* the CPU's page fault code: its bits are the IA_ bits */
static inline uint32_t ia_access(const siginfo_t *si, const ucontext_t *uc, const struct ipthr *h)
{
	(void)si;
	(void)h;
	return (uint32_t)uc->uc_mcontext.gregs[REG_ERR] & (IA_WRITE | IA_EXEC | IA_THERE | IA_KEY);
}
static inline void ia_sys_args(const siginfo_t *si, const ucontext_t *uc, const struct ipthr *h, uint64_t a[6])
{
	static const int r[6] = { REG_RDI, REG_RSI, REG_RDX, REG_R10, REG_R8, REG_R9 };
	(void)si;
	(void)h;
	for (int i = 0; i < 6; i++)
		a[i] = (uint64_t)uc->uc_mcontext.gregs[r[i]];
}
#endif
