/*
 * xnu-um x86_64: decoder for the kernel's loads and stores to a device register window.
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 *
 * Pure C (stdint only) so tests/test_mmio_dec_x86.c covers it on any host. Accepted, each with at most one REX
 * prefix and no other prefix (66, 67, F0, F2, F3, segment, VEX/EVEX/XOP are refused):
 *   8B /r        mov r32/r64, m        load 4 or 8 (REX.W); a 32-bit load clears the upper half
 *   89 /r        mov m, r32/r64        store 4 or 8
 *   C7 /0 id     mov m, imm32          store 4, or 8 with REX.W (imm32 sign-extended)
 *   0F B6 /r     movzx r, m8           load 1, zero-extended
 *   0F B7 /r     movzx r, m16          load 2, zero-extended
 * Addresses: ModRM with SIB, disp8/disp32 and rip-relative (64-bit mode: mod 00 rm 101, with or without REX.B),
 * computed from the registers; rsp as a base or index is the interrupted rsp. rsp is never a destination. No form
 * here changes rflags; the finish moves rip past the instruction and writes only the destination of a load.
 *
 * Registers in the view are in ModRM order (rax rcx rdx rbx rsp rbp rsi rdi r8..r15). struct um_uregs keeps
 * x86_thread_state64_t order (rax rbx rcx rdx rdi rsi rbp rsp ...); the glue at the end maps the two by name, and
 * the test checks every one of the sixteen.
 */
#ifndef _UM_X86_MMIO_DEC_H_
#define _UM_X86_MMIO_DEC_H_

#include <stdint.h>
#include "um_mmio_op.h"

struct um_x86_mview {
	uint64_t r[16];         /* ModRM order */
	uint64_t rip;           /* the faulting instruction */
};

#define UM_X86_RSP 4u

static inline int
um_x86_is_prefix(uint8_t b)
{
	switch (b) {
	case 0x66: case 0x67: case 0xf0: case 0xf2: case 0xf3:
	case 0x26: case 0x2e: case 0x36: case 0x3e: case 0x64: case 0x65:
	case 0xc4: case 0xc5: case 0x62: case 0x8f:     /* VEX3, VEX2, EVEX, XOP: never a form we accept either */
		return 1;
	default:
		return 0;
	}
}

static inline uint32_t
um_x86_le32(const uint8_t *p)
{
	return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

/* 0 and *op filled, or UM_MMIO_DEC_* (op is then undefined). code: n readable bytes from rip (n may be short). */
static inline int
um_x86_mmio_decode(const uint8_t *code, uint32_t n, const struct um_x86_mview *v, struct um_mmio_op *op)
{
	enum { K_LOAD, K_STORE, K_IMM, K_ZX8, K_ZX16 } kind;
	uint32_t i = 0, rex = 0;
	uint8_t b, modrm;

	if (n > UM_MMIO_INSN_MAX) {
		n = UM_MMIO_INSN_MAX;
	}
	if (n < 1) {
		return UM_MMIO_DEC_SHORT;
	}
	if ((code[0] & 0xf0) == 0x40) {
		rex = code[0];
		i = 1;
	}
	if (i >= n) {
		return UM_MMIO_DEC_SHORT;
	}
	b = code[i++];
	if (b == 0x8b) {
		kind = K_LOAD;
	} else if (b == 0x89) {
		kind = K_STORE;
	} else if (b == 0xc7) {
		kind = K_IMM;
	} else if (b == 0x0f) {
		if (i >= n) {
			return UM_MMIO_DEC_SHORT;
		}
		b = code[i++];
		if (b == 0xb6) {
			kind = K_ZX8;
		} else if (b == 0xb7) {
			kind = K_ZX16;
		} else {
			return UM_MMIO_DEC_OPCODE;
		}
	} else if (um_x86_is_prefix(b)) {
		return UM_MMIO_DEC_PREFIX;
	} else {
		return UM_MMIO_DEC_OPCODE;      /* a second REX lands here too: 4x is no accepted opcode */
	}
	if (i >= n) {
		return UM_MMIO_DEC_SHORT;
	}
	modrm = code[i++];
	const uint32_t mod = modrm >> 6, regf = (modrm >> 3) & 7u, rm = modrm & 7u;
	const uint32_t reg = regf | ((rex & 4u) ? 8u : 0u);
	if (mod == 3) {
		return UM_MMIO_DEC_REGFORM;
	}
	if (kind == K_IMM && regf != 0) {
		return UM_MMIO_DEC_OPCODE;      /* C7 /1../7 are not mov */
	}

	uint64_t ea = 0;
	int riprel = 0, disp32 = 0;
	if (rm == 4) {
		if (i >= n) {
			return UM_MMIO_DEC_SHORT;
		}
		const uint8_t sib = code[i++];
		const uint32_t scale = sib >> 6;
		const uint32_t idx = ((sib >> 3) & 7u) | ((rex & 2u) ? 8u : 0u);
		const uint32_t base = (sib & 7u) | ((rex & 1u) ? 8u : 0u);
		if (idx != UM_X86_RSP) {        /* index 100 without REX.X = none; with REX.X it is r12 */
			ea += v->r[idx] << scale;
		}
		if ((sib & 7u) == 5u && mod == 0) {
			disp32 = 1;             /* no base (also with REX.B: r13 needs mod 01) */
		} else {
			ea += v->r[base];
		}
	} else if (rm == 5 && mod == 0) {
		riprel = 1;                     /* also with REX.B */
		disp32 = 1;
	} else {
		ea += v->r[rm | ((rex & 1u) ? 8u : 0u)];
	}

	int64_t disp = 0;
	if (mod == 1) {
		if (i >= n) {
			return UM_MMIO_DEC_SHORT;
		}
		disp = (int8_t)code[i++];
	} else if (mod == 2 || disp32) {
		if (i + 4 > n) {
			return UM_MMIO_DEC_SHORT;
		}
		disp = (int32_t)um_x86_le32(code + i);
		i += 4;
	}
	uint32_t imm = 0;
	if (kind == K_IMM) {
		if (i + 4 > n) {
			return UM_MMIO_DEC_SHORT;
		}
		imm = um_x86_le32(code + i);
		i += 4;
	}

	const int w = (rex & 8u) != 0;
	op->length = i;
	op->addr = (riprel ? v->rip + i : ea) + (uint64_t)disp;
	op->extend = UM_MMIO_EXT_ZERO;
	op->dest = 0;
	op->value = 0;
	op->_pad = 0;
	switch (kind) {
	case K_LOAD:
		op->size = w ? 8u : 4u;
		op->write = 0;
		op->dest = reg;
		break;
	case K_ZX8:
		op->size = 1;
		op->write = 0;
		op->dest = reg;
		break;
	case K_ZX16:
		op->size = 2;
		op->write = 0;
		op->dest = reg;
		break;
	case K_STORE:
		op->size = w ? 8u : 4u;
		op->write = 1;
		op->value = w ? v->r[reg] : (v->r[reg] & 0xffffffffull);
		break;
	case K_IMM:
		op->size = w ? 8u : 4u;
		op->write = 1;
		op->value = w ? (uint64_t)(int64_t)(int32_t)imm : (uint64_t)imm;
		break;
	}
	if (!op->write && op->dest == UM_X86_RSP) {
		return UM_MMIO_DEC_DEST;
	}
	return 0;
}

/* after the access: the load's destination gets raw (extended), rip moves past the instruction; nothing else */
static inline void
um_x86_mmio_finish_view(struct um_x86_mview *v, const struct um_mmio_op *op, uint64_t raw)
{
	if (!op->write) {
		v->r[op->dest] = um_mmio_load_value(op, raw);
	}
	v->rip += op->length;
}

/* ---- glue to struct um_uregs (x86_64 hosts and kernel only: the struct is per arch) ---- */
#if defined(__x86_64__)
#include <um/hostops.h>

/* ModRM register n of r; NULL for n > 15 */
static inline uint64_t *
um_x86_ureg(struct um_uregs *r, uint32_t n)
{
	switch (n) {
	case 0:  return &r->rax;
	case 1:  return &r->rcx;
	case 2:  return &r->rdx;
	case 3:  return &r->rbx;
	case 4:  return &r->rsp;
	case 5:  return &r->rbp;
	case 6:  return &r->rsi;
	case 7:  return &r->rdi;
	case 8:  return &r->r8;
	case 9:  return &r->r9;
	case 10: return &r->r10;
	case 11: return &r->r11;
	case 12: return &r->r12;
	case 13: return &r->r13;
	case 14: return &r->r14;
	case 15: return &r->r15;
	default: return (uint64_t *)0;
	}
}

static inline void
um_x86_mview_of(const struct um_uregs *r, struct um_x86_mview *v)
{
	for (uint32_t n = 0; n < 16; n++) {
		v->r[n] = *um_x86_ureg((struct um_uregs *)(uintptr_t)r, n);
	}
	v->rip = r->rip;
}

/* the arch entry points um_pcislot.c uses */
static inline uint64_t
um_mmio_pc(const struct um_uregs *r)
{
	return r->rip;
}

static inline int
um_mmio_decode(const uint8_t *code, uint32_t n, const struct um_uregs *r, struct um_mmio_op *op)
{
	struct um_x86_mview v;

	um_x86_mview_of(r, &v);
	return um_x86_mmio_decode(code, n, &v, op);
}

/* writes only the destination of a load and rip; rflags and every other register stay as they were */
static inline void
um_mmio_finish(struct um_uregs *r, const struct um_mmio_op *op, uint64_t raw)
{
	if (!op->write) {
		*um_x86_ureg(r, op->dest) = um_mmio_load_value(op, raw);
	}
	r->rip += op->length;
}
#endif /* __x86_64__ */

#endif /* _UM_X86_MMIO_DEC_H_ */
