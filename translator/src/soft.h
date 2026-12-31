/* Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent */
#pragma once
#include <cstdint>

using u8 = std::uint8_t;
using u16 = std::uint16_t;
using u32 = std::uint32_t;
using u64 = std::uint64_t;

/* Carry out one instruction the engine does not know. vec = the 32 vector registers, two words each.
 * reg = x0 to x30, only read. false = not known here either; nothing was changed. */
bool a64_soft(u32 insn, const u64 *reg, u64 *vec, u32 fpcr, u32 *fpsr);
