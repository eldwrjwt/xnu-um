/*
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 *
 * UM-COMPONENT: osfmk
 *
 * Minimal compiler runtime for the xnu-um image. A real XNU kernel links the toolchain's libcc_kext.a;
 * the Linux-hosted toolchains have none for x86_64, so the 128-bit division helpers clang may emit are
 * provided here (real implementations, not UM-STUBs). Plain shift-subtract; not performance critical.
 */
#include <stdint.h>

typedef unsigned __int128 um_u128;
typedef __int128 um_s128;

static um_u128
um_udivmod128(um_u128 n, um_u128 d, um_u128 *rem)
{
	um_u128 q = 0, r = 0;

	if (d == 0) {
		__builtin_trap();
	}
	if ((n >> 64) == 0 && (d >> 64) == 0) {
		uint64_t n64 = (uint64_t)n, d64 = (uint64_t)d;
		if (rem) {
			*rem = n64 % d64;
		}
		return n64 / d64;
	}
	for (int i = 127; i >= 0; i--) {
		r = (r << 1) | ((n >> i) & 1);
		if (r >= d) {
			r -= d;
			q |= (um_u128)1 << i;
		}
	}
	if (rem) {
		*rem = r;
	}
	return q;
}

um_u128 __udivti3(um_u128 n, um_u128 d);
um_u128 __umodti3(um_u128 n, um_u128 d);
um_s128 __divti3(um_s128 n, um_s128 d);
um_s128 __modti3(um_s128 n, um_s128 d);

um_u128
__udivti3(um_u128 n, um_u128 d)
{
	return um_udivmod128(n, d, 0);
}

um_u128
__umodti3(um_u128 n, um_u128 d)
{
	um_u128 r;
	(void)um_udivmod128(n, d, &r);
	return r;
}

um_s128
__divti3(um_s128 n, um_s128 d)
{
	int neg = (n < 0) != (d < 0);
	um_u128 q = um_udivmod128(n < 0 ? -(um_u128)n : (um_u128)n, d < 0 ? -(um_u128)d : (um_u128)d, 0);
	return neg ? -(um_s128)q : (um_s128)q;
}

um_s128
__modti3(um_s128 n, um_s128 d)
{
	um_u128 r;
	(void)um_udivmod128(n < 0 ? -(um_u128)n : (um_u128)n, d < 0 ? -(um_u128)d : (um_u128)d, &r);
	return n < 0 ? -(um_s128)r : (um_s128)r;
}
