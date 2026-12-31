/*
 * Link-time stand-ins for the libSystem exports msgstress uses (no SDK in the build images). build.sh builds this
 * into a dylib with the real install name; nothing here runs: dyld binds msgstress to the run root's libSystem.
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#define S(n) void n(void) {}
S(write) S(fork) S(_exit) S(getpid) S(waitpid) S(usleep) S(mmap) S(munmap) S(pthread_create) S(pthread_join)
S(__error) S(strlen) S(memset) S(malloc) S(free) S(strtol) S(snprintf) S(mach_msg) S(mach_port_allocate)
S(vm_allocate) S(vm_deallocate) S(mach_absolute_time) S(mach_timebase_info) S(dyld_stub_binder)
unsigned int mach_task_self_;
