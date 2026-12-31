/*
 * Link-time stand-ins for the libSystem exports ledgertest uses (no SDK in the build images). build.sh builds this
 * into a dylib with the real install name; nothing here runs: dyld binds ledgertest to the run root's libSystem.
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#define S(n) void n(void) {}
S(write) S(mmap) S(munmap) S(madvise) S(fork) S(waitpid) S(_exit) S(strtol) S(snprintf) S(task_info)
S(dyld_stub_binder)
unsigned int mach_task_self_;
