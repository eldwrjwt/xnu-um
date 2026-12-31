/*
 * Link-time stand-ins for the libSystem exports sysloop uses (no SDK in the build images). build.sh links sysloop
 * against a dylib of these with the real install name; nothing here runs: dyld binds the run root's libSystem.
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#define S(n) void n(void) {}
S(open) S(close) S(write) S(read) S(getppid) S(getpid) S(mkdir) S(usleep) S(mach_absolute_time) S(mach_timebase_info)
S(dprintf) S(snprintf) S(strcmp) S(strtol) S(strtod) S(__error) S(dyld_stub_binder) S(fsync)
void stat_inode64(void) __asm("_stat$INODE64");
void stat_inode64(void) {}
