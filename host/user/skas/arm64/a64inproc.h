/* xnu-um arm64 in-process user runs: offsets shared by a64inproc.c and a64entry.S. SPDX-License-Identifier:
   BSD-2-Clause-Patent */
#ifndef UM_A64INPROC_H
#define UM_A64INPROC_H
#define A64_ALT_SIZE    0x2a000     /* signal stack size; no other signal stack of this process has it */
#define A64_REC_SIZE    0x1000      /* struct a64_rec lies this far below the signal stack */
#define A64_FRAME_SIZE  0x2000      /* below the record: the signal frame that starts a user run */
#define R_IN_USER 0
#define R_HOST_TP 8
#define R_USER_TP 16
#define R_HOST_SP 24
#define UC_SS_SP   16               /* struct ucontext: uc_stack.ss_sp, ss_size */
#define UC_SS_SIZE 32
#endif
