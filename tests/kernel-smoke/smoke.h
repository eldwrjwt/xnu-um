/*
 * xnu-um kernel-smoke shared declarations.
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#ifndef SMOKE_H
#define SMOKE_H
#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* saved kernel-thread context (layout shared with switch_<arch>.S) */
struct kctx {
#if defined(__x86_64__)
	uint64_t rbx, rbp, r12, r13, r14, r15, rsp;   /* 0..48 */
	uint32_t mxcsr; uint16_t fcw, pad;            /* 56, 60 */
#else
	uint64_t x19_x28[10], fp, lr, sp;             /* 0..96 */
	uint64_t d8_d15[8];                           /* 104..160 */
	uint64_t fpcr;                                /* 168 */
#endif
};

struct percpu {
	struct percpu *self;          /* x86_64: %gs:0 */
	uint64_t cpu;                 /* %gs:8 */
	volatile uint64_t timer_irqs, ipis, timer_target, preempts, preempts2, gs_bad;
};

void smoke_switch(struct kctx *from, struct kctx *to);
void smoke_ctx_init(struct kctx *c, void *stack_top, void (*fn)(void *), void *arg);
int  smoke_cs_probe(struct kctx *self, struct kctx *other);          /* 0 = callee-saved intact */
void smoke_cs_clobber_and_return(struct kctx *self, struct kctx *other);
/* 0 = every register intact. rz_skip_top: top red-zone quads not checked. On x86_64 the preempt
   trampoline is entered "as if called" at the interrupted instruction, so it (and the host's push of
   the interrupted rip) uses the stack right below the interrupted rsp: code that may be preempted
   that way must not use a red zone (XNU is built -mkernel, which implies -mno-red-zone). */
long smoke_irq_spin(volatile int *flag, long rz_skip_top);
void smoke_preempt_tramp(void);   /* registered with set_preempt_trampoline */
void smoke_preempt_handler(void); /* C part, called by smoke_preempt_tramp */
#if defined(__x86_64__)
#define SMOKE_PREEMPT_RZ_SKIP 16 /* whole red zone */
#else
#define SMOKE_PREEMPT_RZ_SKIP 0  /* arm64: the host calls fn() from its IRQ return path, no push */
#endif
/* Windows runs what interrupts a thread right below its rsp, and only a kernel without red zones can live with that */
#ifdef UM_GS_IS_TAKEN
#define SMOKE_IRQ_RZ_SKIP 16
#else
#define SMOKE_IRQ_RZ_SKIP 0
#endif
void smoke_cpu_relax(void);
int  smoke_call_code(void *code);
int  smoke_cxx_test(void);
void kprintf(const char *f, ...);
void check(int ok, const char *what);

void arch_percpu_setup(struct percpu *pc, uint32_t cpu);
int  arch_percpu_ok(struct percpu *pc);
void arch_set_fpctl(int sel);
uint32_t arch_get_fpctl(void);
uint32_t arch_fpctl_value(int sel);
void arch_emit_ret42(uint8_t *code);

extern const struct mach_header_64_opaque __dso_handle;
static inline const void *smoke_image_base(void) { return &__dso_handle; }

#if __has_feature(ptrauth_calls)
#include <ptrauth.h>
#define __ptrauth_data_ptr __ptrauth(ptrauth_key_asda, 1, 0x1234)
#define SMOKE_ARCH_NAME "arm64e"
static inline void *smoke_sign_fn(void *p) { return ptrauth_sign_unauthenticated(p, ptrauth_key_function_pointer, 0); }
static inline void *smoke_strip_fn(void *p) { return ptrauth_strip(p, ptrauth_key_function_pointer); }
#else
#define __ptrauth_data_ptr
#if defined(__x86_64__)
#define SMOKE_ARCH_NAME "x86_64"
#else
#define SMOKE_ARCH_NAME "arm64"
#endif
static inline void *smoke_sign_fn(void *p) { return p; }
static inline void *smoke_strip_fn(void *p) { return p; }
#endif

#ifdef __cplusplus
}
#endif
#endif
