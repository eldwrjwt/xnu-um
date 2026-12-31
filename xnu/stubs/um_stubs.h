/*
 * xnu-um temporary stubs: shared declarations.
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 *
 * Kernel-side code (stubs, entry stub, and the real machine layer in xnu/machine/um) can use:
 *   um_host            host-ops table pointer saved by _um_kernel_entry (weak; the machine layer may own it)
 *   um_boot            boot info pointer saved by _um_kernel_entry (weak)
 *   um_puts(s)         write a NUL-terminated string to the host console (no XNU state needed)
 *   um_stub_hit(name)  print "UM-STUB: <name>" and abort the host process (never returns)
 */
#ifndef XNU_UM_STUBS_H
#define XNU_UM_STUBS_H

#include "../../include/um/hostops.h"

#ifdef __cplusplus
extern "C" {
#endif

extern const struct um_hostops *um_host;
extern const struct um_boot_info *um_boot;

void um_puts(const char *s);
void um_put_hex(uint64_t v);
__attribute__((noreturn)) void um_stub_hit(const char *name);

#ifdef __cplusplus
}
#endif

#endif /* XNU_UM_STUBS_H */
