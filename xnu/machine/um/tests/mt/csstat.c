/* code-signing probe: reports its csops(CS_OPS_STATUS) flags before and after touching a page of
   __TEXT,__const on fd 3. SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "lib/sys.h"
/* one page of its own; build.sh flips a byte of it in the "tampered" copy after signing */
__attribute__((section("__TEXT,__const"), aligned(4096), used))
static const volatile char g_probe[8192] = "MTPROBE-MTPROBE-MTPROBE-MTPROBE-";
int um_main(int argc, char **argv, char **envp)
{
	(void)argc; (void)argv; (void)envp;
	long v[4] = { 0, 0, 0, 0 };
	u32 f = 0;
	v[0] = sys4(169 /* SYS_csops */, 0, 0 /* CS_OPS_STATUS */, &f, sizeof(f));
	v[1] = f;
	long sum = 0;
	for (int i = 0; i < 8192; i += 64) sum += g_probe[4096 + i];
	f = 0;
	sys4(169, 0, 0, &f, sizeof(f));
	v[2] = f;
	v[3] = sum;
	sys3(SYS_write, 3, v, sizeof(v));
	return 0;
}
