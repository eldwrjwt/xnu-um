/*
 * Link-time stand-ins for the libSystem exports slidecmp uses (no SDK in the build images): build.sh makes a dylib
 * with the real install name; dyld binds slidecmp to the real libSystem in the guest's shared cache at run time.
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#define S(n) void n(void) {}
S(open) S(close) S(read) S(malloc) S(mincore) S(dprintf) S(memcmp) S(_dyld_get_shared_cache_range) S(dyld_stub_binder)
