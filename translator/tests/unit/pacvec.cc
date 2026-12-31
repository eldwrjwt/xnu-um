/* Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * Signing examples of our engine, for the kernel's um_a64sign: "I|D pointer modifier key-low key-high signed". Test keys only. */
#include <cstdio>
#include "dynarmic/common/crypto/qarma.h"
using namespace Dynarmic::Common::Crypto;
typedef unsigned long long ull;
int main()
{
	u64 s = 0x9e3779b97f4a7c15;
	auto next = [&] { s ^= s << 13; s ^= s >> 7; s ^= s << 17; return s; };
	static const u64 at[] = { 0, 0x180000000, 0x1804c1234, 0x2fffffff8, 0x100004000, 0x7ffffffff000, 0x5a00000180001000, 0xff00000180001000,
		0x80000180001000, 0xffff800000001000, 0x0040000180001000 };
	int bad = 0;
	printf("# kind pointer modifier key-low key-high signed\n");
	for (int k = 0; k < 4; k++) {
		std::array<u64, 2> key;		/* high, low */
		key[1] = k ? next() : 0x0123456789abcdef;
		key[0] = k ? next() : 0xfedcba9876543210;
		for (u64 p : at)
			for (int m = 0; m < 4; m++) {
				u64 mod = m == 0 ? 0 : m == 1 ? 0xc0de : m == 2 ? 0x1800a0000 | (u64)0xabcd << 48 : next();
				for (u32 d = 0; d < 2; d++) {
					u64 r = PointerSign(p, mod, &key, d);
					bad += p < 0x800000000000 && PointerAuthenticate(r, mod, &key, d) != p;
					printf("%c %016llx %016llx %016llx %016llx %016llx\n", d ? 'D' : 'I', (ull)p, (ull)mod, (ull)key[1], (ull)key[0], (ull)r);
				}
			}
	}
	fprintf(stderr, "PACVEC %s\n", bad ? "FAIL" : "PASS");
	return bad != 0;
}
