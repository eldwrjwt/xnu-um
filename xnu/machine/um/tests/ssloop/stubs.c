/*
 * Link-time stand-ins for the libSystem exports ssloop uses (no SDK in the build images). build.sh builds this into a
 * dylib with the real install name; nothing here runs: dyld binds ssloop to the run root's libSystem.
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#define S(n) void n(void) {}
S(write) S(fork) S(_exit) S(getpid) S(waitpid) S(usleep) S(pthread_create) S(pthread_join) S(strtol) S(snprintf)
S(mach_absolute_time) S(mach_timebase_info) S(dyld_stub_binder) S(stackshot_config_create)
S(stackshot_config_set_pid) S(stackshot_config_set_flags) S(stackshot_capture_with_config) S(stackshot_config_dealloc)
