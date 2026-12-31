/*
 * xnu-um arm64 (SECONDARY target): instruction rewriter for Darwin user text pages.
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 *
 * On a Linux aarch64 host, Darwin's TSD register TPIDRRO_EL0 is read-only at EL0 and owned by
 * Linux (always 0), and Darwin's TPIDR_EL0 (cpu number / x18 flags) is Linux's TLS register.
 * pmap_um therefore maps a rewritten *shadow* copy of every executable user page that contains
 *   mrs xN, tpidrro_el0   (0xd53bd060 | N)  ->  mrs xN, tpidr_el0  (0xd53bd040 | N)
 *   mrs xN, tpidr_el0     (0xd53bd040 | N)  ->  movz xN, #0        (0xd2800000 | N)
 *   msr tpidr_el0, xN     (0xd51bd040 | N)  ->  nop                (0xd503201f)
 * (the host keeps the Darwin TSD value in the Linux TPIDR_EL0 of each stub thread).
 * The rewrite happens after code-signing validation of the original page (vm_fault validates
 * before pmap_enter), and the kernel always reads the original page (copyin, cs re-validation).
 * Decisions are taken on the ORIGINAL word, so a rewritten tpidrro read is never rewritten twice.
 *
 * Known limitation: data words embedded in __TEXT that happen to equal one of these 96 encodings
 * are also rewritten (probability ~2^-25.4 per word).
 *
 * Pure logic, host-tested by tests/test_text_rewrite.c. Not used by the x86_64 (primary) target.
 */
#ifndef UM_ARM64_TEXT_REWRITE_H
#define UM_ARM64_TEXT_REWRITE_H

#include <stdint.h>
#include <stddef.h>

#define UM_A64_MRS_TPIDRRO_EL0 0xd53bd060u
#define UM_A64_MRS_TPIDR_EL0   0xd53bd040u
#define UM_A64_MSR_TPIDR_EL0   0xd51bd040u
#define UM_A64_MOVZ_X0_0       0xd2800000u
#define UM_A64_NOP             0xd503201fu
#define UM_A64_RT_MASK         0x1fu

/* rewritten form of one instruction word (returns insn itself if unchanged) */
static inline uint32_t
um_a64_rewrite_insn(uint32_t insn)
{
	uint32_t rt = insn & UM_A64_RT_MASK;

	switch (insn & ~UM_A64_RT_MASK) {
	case UM_A64_MRS_TPIDRRO_EL0:
		return UM_A64_MRS_TPIDR_EL0 | rt;
	case UM_A64_MRS_TPIDR_EL0:
		return UM_A64_MOVZ_X0_0 | rt;  /* xzr target (rt=31) stays harmless: movz xzr */
	case UM_A64_MSR_TPIDR_EL0:
		return UM_A64_NOP;
	default:
		return insn;
	}
}

/* scan only: number of words that would be rewritten */
static inline size_t
um_a64_text_needs_rewrite(const uint32_t *text, size_t nwords)
{
	size_t n = 0;
	for (size_t i = 0; i < nwords; i++) {
		if (um_a64_rewrite_insn(text[i]) != text[i]) {
			n++;
		}
	}
	return n;
}

/* copy src -> dst rewriting; returns the number of rewritten words (dst may equal src) */
static inline size_t
um_a64_text_rewrite(uint32_t *dst, const uint32_t *src, size_t nwords)
{
	size_t n = 0;
	for (size_t i = 0; i < nwords; i++) {
		uint32_t o = src[i];
		uint32_t w = um_a64_rewrite_insn(o);
		n += (w != o);
		dst[i] = w;
	}
	return n;
}

#endif /* UM_ARM64_TEXT_REWRITE_H */
