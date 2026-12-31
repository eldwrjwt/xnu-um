/* Link-time stand-ins only (never loaded). SPDX-License-Identifier: BSD-2-Clause-Patent */
void dyld_stub_binder(void) __asm__("dyld_stub_binder");
void dyld_stub_binder(void) {}
long long um_host_test_add(long long a, long long b) { return a + b; }
