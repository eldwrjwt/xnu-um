/*
 * xnu-um: one decoded device-register load or store. Arch-neutral, pure C (stdint
 * only), so an arch's decoder (x86_64/devices/um_mmio_dec.h) and its host unit test share it.
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 *
 * A decoder fills one struct um_mmio_op from the faulting instruction's bytes and the registers, and touches
 * nothing else. The slot (um_pcislot.c) checks addr against the fault and the window, does the access, then the
 * arch's finish writes the loaded value (extended as the instruction says) and moves the pc past the instruction.
 */
#ifndef _UM_MMIO_OP_H_
#define _UM_MMIO_OP_H_

#include <stdint.h>

#define UM_MMIO_INSN_MAX 15u            /* bytes a decoder may look at (x86_64's longest instruction) */

/* how a loaded value reaches its register */
#define UM_MMIO_EXT_ZERO   0u           /* zero-extended to 64 bits (x86 32-bit load and movzx; arm64 W/X loads) */

struct um_mmio_op {
	uint64_t addr;          /* the effective address the registers give */
	uint64_t value;         /* store: the value, already cut to size */
	uint32_t size;          /* 1, 2, 4 or 8 bytes */
	uint32_t write;         /* 1 store, 0 load */
	uint32_t dest;          /* load: the arch's register number (x86_64: ModRM order 0-15; arm64: 0-30, 31 = zero register) */
	uint32_t extend;        /* UM_MMIO_EXT_* */
	uint32_t length;        /* instruction length in bytes */
	uint32_t _pad;
};

/* decoder results: 0 = decoded, else one of these (the slot counts them and reports the first) */
#define UM_MMIO_DEC_SHORT    (-1)       /* the bytes end inside the instruction (code page not readable) */
#define UM_MMIO_DEC_PREFIX   (-2)       /* a prefix other than one REX (x86_64) */
#define UM_MMIO_DEC_OPCODE   (-3)       /* not one of the accepted forms */
#define UM_MMIO_DEC_REGFORM  (-4)       /* register operand where memory is needed (ModRM mod 3) */
#define UM_MMIO_DEC_DEST     (-5)       /* destination not allowed (x86_64: rsp) */

static inline const char *
um_mmio_dec_why(int r)
{
	switch (r) {
	case UM_MMIO_DEC_SHORT:   return "code bytes end inside the instruction";
	case UM_MMIO_DEC_PREFIX:  return "prefix not accepted";
	case UM_MMIO_DEC_OPCODE:  return "instruction form not accepted";
	case UM_MMIO_DEC_REGFORM: return "register operand, not memory";
	case UM_MMIO_DEC_DEST:    return "destination register not accepted";
	default:                  return "decoded";
	}
}

/* the 64-bit register value of a load of `size` bytes, as `extend` says */
static inline uint64_t
um_mmio_load_value(const struct um_mmio_op *op, uint64_t raw)
{
	switch (op->size) {
	case 1:  return raw & 0xffull;
	case 2:  return raw & 0xffffull;
	case 4:  return raw & 0xffffffffull;
	default: return raw;
	}
}

#endif /* _UM_MMIO_OP_H_ */
