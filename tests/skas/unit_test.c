/* Unit tests for the pure helpers of the SKAS engine. SPDX-License-Identifier: BSD-2-Clause-Patent */
#include <stdio.h>
#include "../../host/skas/um_skas.h"
static int fails;
#define T(c) do { if (!(c)) { printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c); fails++; } } while (0)
int main(void)
{
	T(um_skas_errno_l2d(1) == 1);   T(um_skas_errno_l2d(12) == 12); T(um_skas_errno_l2d(22) == 22);
	T(um_skas_errno_l2d(11) == 35); T(um_skas_errno_l2d(38) == 78); T(um_skas_errno_l2d(75) == 84);
	T(um_skas_errno_l2d(110) == 60); T(um_skas_errno_l2d(36) == 63); T(um_skas_errno_l2d(9999) == 5);
	const uint64_t B = 0x800000000ull, S = 1ull << 30, P = 4096;
	struct um_as_op ok = { 1, 7, 0x100000000ull, B, P };
	T(um_skas_check_op(&ok, B, S, P) == 0);
	struct um_as_op o;
	o = ok; o.op = 4;                       T(um_skas_check_op(&o, B, S, P) == -22);
	o = ok; o.va += 1;                      T(um_skas_check_op(&o, B, S, P) == -22);
	o = ok; o.size = 0;                     T(um_skas_check_op(&o, B, S, P) == -22);
	o = ok; o.va = 0x7fffffe02000ull;       T(um_skas_check_op(&o, B, S, P) == -22);  /* stub window */
	o = ok; o.va = 0x7fffffe01000ull; o.size = 2 * P; T(um_skas_check_op(&o, B, S, P) == -22);  /* straddles */
	o = ok; o.va = 0x7fffffe00000ull; o.size = 2 * P; T(um_skas_check_op(&o, B, S, P) == 0);    /* commpage ok */
	o = ok; o.va = 0xfffffffffffff000ull;  T(um_skas_check_op(&o, B, S, P) == -22);
	o = ok; o.va = 0x1000; o.size = ~0ull - 0xfff; T(um_skas_check_op(&o, B, S, P) == -22);   /* overflow */
	o = ok; o.prot = 8;                     T(um_skas_check_op(&o, B, S, P) == -22);
	o = ok; o.pa = B - P;                   T(um_skas_check_op(&o, B, S, P) == -22);
	o = ok; o.pa = B + S;                   T(um_skas_check_op(&o, B, S, P) == -22);
	o = ok; o.pa = B + S - P;               T(um_skas_check_op(&o, B, S, P) == 0);
	o = ok; o.pa = B + S - P; o.size = 2 * P; T(um_skas_check_op(&o, B, S, P) == -22);
	o = ok; o.pa = B + 1;                   T(um_skas_check_op(&o, B, S, P) == -22);
	o = ok; o.op = 2; o.pa = 0; o.prot = 99; T(um_skas_check_op(&o, B, S, P) == 0);   /* unmap ignores pa/prot */
	o = ok; o.op = 3; o.pa = 0;             T(um_skas_check_op(&o, B, S, P) == 0);
	printf("unit_test: %s (%d failures)\n", fails ? "FAIL" : "OK", fails);
	return fails != 0;
}
