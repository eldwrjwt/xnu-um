/* B5 stage 2: the fixed table of the guest test program's own call sites (shared by the host's test hook and rwtest.c).
   Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef SYSRW_GUEST_H
#define SYSRW_GUEST_H
#define RWG_SITES 0x300000000ul     /* one page: site i at + 16 * i */
#define RWG_TRAMP 0x300010000ul     /* one page: body address, then one 32-byte trampoline per site */
#define RWG_LIST(X) \
	X(GETPID, 0x2000014, 0) X(READ, 0x2000003, 0) X(WRITE, 0x2000004, 0) X(PIPE, 0x200002a, 0) X(FORK, 0x2000002, 0) \
	X(EXECVE, 0x200003b, 0) X(EXIT, 0x2000001, 0) X(CLOSE, 0x2000006, 0) X(GETPPID, 0x2000027, 0) X(SELECT, 0x200005d, 0) \
	X(TASKSELF, 0x100001c, 1) X(WAITUNTIL, 0x100005a, 1) X(SWTCH, 0x100003c, 1) X(KILL, 0x2000025, 0) X(LSEEK, 0x20000c7, 0) X(SEMWAIT, 0x1000024, 1)
enum {
#define X(n, nr, m) RWG_##n,
	RWG_LIST(X)
#undef X
	RWG_N };
#define RWG_SYSC(i) (RWG_SITES + 16ul * (i) + 8)
#endif
