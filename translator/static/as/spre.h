/* Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * spre.h: put before every C++ file of the static a64run (-include), so that the engine's sources stay as they are. The static program has no exceptions: the engine
 * throws only when memory is refused, when its own assembler reports a mistake, or in checks at compile time. Each of these ends the program, with the place and errno.
 * The one place that catches (engine_dyn.cc, at start: the kernel refused the code memory) therefore never gets there: its message is replaced by that of the stop. */
#pragma once
#include <exception>
extern "C" [[noreturn]] void as_thrown(const char *file, int line) noexcept;
const std::exception &as_never();	/* has no body: if a catch part were ever compiled in, the link would fail */
#define throw ::as_thrown(__FILE__, __LINE__), (void)sizeof
#define FMT_THROW(x) throw x	/* fmt's own form without exceptions would build the error object to print its text */
#define try if (true)
#define catch(what) else if (what = ::as_never(); false)
