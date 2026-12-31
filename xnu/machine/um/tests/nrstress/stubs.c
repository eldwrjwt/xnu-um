/*
 * Link-time stand-ins for the libSystem exports nrstress and nacct use (no SDK in the build images). build.sh builds
 * this into a dylib with the real install name; nothing here runs: dyld binds the tests to the run root's libSystem.
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#define S(n) void n(void) {}
S(write) S(read) S(pipe) S(mmap) S(munmap) S(fork) S(waitpid) S(_exit) S(strtol) S(snprintf) S(pthread_create)
S(pthread_join) S(mprotect) S(sleep) S(task_info) S(_dyld_get_shared_cache_range) S(close) S(__error)
S(dyld_stub_binder)
unsigned int mach_task_self_;
