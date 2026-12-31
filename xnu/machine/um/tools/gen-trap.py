#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Generate x86_64/um_w_trap.c from xnu-12377.121.6 osfmk/i386/trap.c.
trap.c is kept (user_trap, i386_exception, kernel_trap, interrupt, thread_syscall_return, ...); its
CR/MSR accesses become paravirtual through um_pv.h (included first). The only privileged inline asm
in function bodies is debug-register access: reset_dr7() (mov %dr7) and user_trap()'s DR6 read/clear
(mov %db6). xnu-um has no hardware debug registers for user threads (x86_DEBUG_STATE is stored in
pcb->ids but not applied), so both become no-ops. Fails if the original text drifts.
Usage: gen-trap.py <xnu src root> <out>"""
import sys
src_root, out = sys.argv[1], sys.argv[2]
s = open(src_root + '/osfmk/i386/trap.c').read()


def sub(old, new):
    global s
    if s.count(old) != 1:
        sys.exit('gen-trap: pattern not found exactly once:\n' + old[:300])
    s = s.replace(old, new)


sub('''static inline void
reset_dr7(void)
{
	long dr7 = 0x400; /* magic dr7 reset value; 32 bit on i386, 64 bit on x86_64 */
	__asm__ volatile ("mov %0,%%dr7" : : "r" (dr7));
}''', '''static inline void
reset_dr7(void)
{
	/* xnu-um: no hardware debug registers (was: mov $0x400, %dr7) */
}''')

sub('''			__asm__ volatile ("mov %%db6, %0" : "=r" (dr6));
			__asm__ volatile ("mov %0, %%db6" : : "r" (clear));''', '''			/* xnu-um: no hardware debug registers (was: mov %db6 read + clear) */
			dr6 = 0;
			(void)clear;''')

# xnu-um hand edits, folded into the generator 25 Dec (machine agent): kept literal so a trap.c change fails here

# 1: um_ufault_log report (P-ufault, um_ufault_vm.c page description)
sub('/*\n *\tTrap from user mode.\n */\nvoid\nuser_trap(\n\tx86_saved_state_t *saved_state)',
    '/*\n *\tTrap from user mode.\n */\n/*\n * xnu-um: boot-arg um_ufault_log=N prints the first N user traps that become Mach exceptions\n * (unresolved page faults, #GP, #UD, ...), with the process, trap, address, rip and error code.\n */\nextern int um_sidt_emulate(x86_saved_state64_t *ss, uint64_t *fault_ea);  /* um_sidt.c */\n#define UM_SIDT_HANDLED    1    /* um_sidt.c results (0: not a rewritten site) */\n#define UM_SIDT_STOREFAULT 2\nstatic TUNABLE(uint32_t, um_ufault_log, "um_ufault_log", 0);\nstatic uint32_t um_ufault_count;\nextern void um_ufault_report_bsd(thread_t thread, char *buf, size_t len);       /* um_pslog.c */\nextern void um_ufault_vmdesc(const char *what, uint64_t va);                    /* um_ufault_vm.c */\nextern void um_ufault_vmstate(thread_t th);                                     /* um_ufault_vm.c */\n\nstatic void\num_ufault_report(thread_t thread, int type, user_addr_t vaddr, user_addr_t rip, int err, int exc,\n    mach_exception_code_t code, x86_saved_state_t *ss)\n{\n\tuint64_t fr[2];\n\tchar who[48];\n\tx86_saved_state64_t *s64 = is_saved_state64(ss) ? saved_state64(ss) : NULL;\n\tuser_addr_t rbp = s64 ? s64->rbp : 0;\n\n\tif (os_atomic_inc(&um_ufault_count, relaxed) > um_ufault_log) {\n\t\treturn;\n\t}\n\tum_ufault_report_bsd(thread, who, sizeof(who));\n\tprintf("xnu-um ufault: %s tid %llu trap %d addr 0x%llx rip 0x%llx err 0x%x exc %d code 0x%llx\\n", who,\n\t    thread_tid(thread), type, (unsigned long long)vaddr, (unsigned long long)rip, err, exc,\n\t    (unsigned long long)code);\n\tif (s64 != NULL) {                       /* objc_msgSend faults: rdi = receiver, rsi = selector */\n\t\tprintf("xnu-um ufault:   regs rdi 0x%llx rsi 0x%llx rax 0x%llx rbx 0x%llx r10 0x%llx r11 0x%llx r14 0x%llx rsp 0x%llx\\n",\n\t\t    (unsigned long long)s64->rdi, (unsigned long long)s64->rsi, (unsigned long long)s64->rax,\n\t\t    (unsigned long long)s64->rbx, (unsigned long long)s64->r10, (unsigned long long)s64->r11,\n\t\t    (unsigned long long)s64->r14, (unsigned long long)s64->isf.rsp);\n\t}\n\tfor (int i = 0; i < 12 && rbp != 0 && (rbp & 7) == 0; i++) {      /* frame-pointer chain */\n\t\tif (copyin(rbp, fr, sizeof(fr)) != 0 || fr[1] == 0) {\n\t\t\tbreak;\n\t\t}\n\t\tprintf("xnu-um ufault:   frame 0x%llx\\n", fr[1]);\n\t\tif (fr[0] <= rbp) {\n\t\t\tbreak;\n\t\t}\n\t\trbp = fr[0];\n\t}\n\tum_ufault_vmstate(thread);               /* um_ufault_vm.c: task / map already terminating? */\n\tum_ufault_vmdesc("addr", vaddr);         /* um_ufault_vm.c: mapping, objects, file, bytes */\n\tif (rip != vaddr) {\n\t\tum_ufault_vmdesc("rip", rip);\n\t}\n\tif (s64 != NULL && s64->rdi > 0x1000 && (s64->rdi & ~0xfffULL) != (vaddr & ~0xfffULL)) {\n\t\tum_ufault_vmdesc("rdi", s64->rdi);   /* the receiver object\'s page and first 32 bytes */\n\t}\n}\n\nvoid\nuser_trap(\n\tx86_saved_state_t *saved_state)')

# 2: insn_cacheline: no stashed cacheline on xnu-um
sub('\t    (type == T_PAGE_FAULT || type == T_INVALID_OPCODE || type == T_GENERAL_PROTECTION)) {\n#define CACHELINE_SIZE 64\n\t\tTHREAD_TO_PCB(thread)->insn_cacheline[CACHELINE_SIZE] = (uint8_t)(rip & (CACHELINE_SIZE - 1));\n\t\tbcopy(&cpu_shadowp(current_cpu)->cpu_rtimes[0],\n\t\t    &THREAD_TO_PCB(thread)->insn_cacheline[0],\n\t\t    sizeof(THREAD_TO_PCB(thread)->insn_cacheline) - 1);\n\t\tinspect_cacheline = true;\n\t}\n#endif\n',
    '\t    (type == T_PAGE_FAULT || type == T_INVALID_OPCODE || type == T_GENERAL_PROTECTION)) {\n#define CACHELINE_SIZE 64\n\t\tTHREAD_TO_PCB(thread)->insn_cacheline[CACHELINE_SIZE] = (uint8_t)(rip & (CACHELINE_SIZE - 1));\n\t\t/*\n\t\t * xnu-um: the native trap entry stashes the faulting code cacheline in cpu_rtimes; the\n\t\t * host upcall does not, so there is nothing to compare against. Mark it absent (the\n\t\t * sentinel the check below looks for) instead of reporting a mismatch against zeros.\n\t\t */\n\t\t*(uint64_t *)(uintptr_t)&THREAD_TO_PCB(thread)->insn_cacheline[0] = 0xdeadc0debeefcafeULL;\n\t\t*(uint64_t *)(uintptr_t)&THREAD_TO_PCB(thread)->insn_cacheline[8] = 0xdeadc0debeefcafeULL;\n\t\tinspect_cacheline = false;\n\t}\n#endif\n')

# 3: um_sidt_emulate for rewritten SIDT sites (#GP)
sub("\t\tbreak;\n\n\tcase T_GENERAL_PROTECTION:\n\t\t/*\n\t\t * There's a wide range of circumstances which generate this\n\t\t * class of exception. From user-space, many involve bad",
    "\t\tbreak;\n\n\tcase T_GENERAL_PROTECTION:\n\t\tif (is_saved_state64(saved_state)) {\n\t\t\tuint64_t sidt_ea = 0;\n\t\t\tint sr = um_sidt_emulate(saved_state64(saved_state), &sidt_ea);\n\n\t\t\tif (sr == UM_SIDT_HANDLED) {\n\t\t\t\tbreak;          /* xnu-um: rewritten SIDT emulated (um_sidt.c); exc stays 0 */\n\t\t\t}\n\t\t\tif (sr == UM_SIDT_STOREFAULT) {\n\t\t\t\t/* the SIDT store faulted: what an unresolvable user page fault raises */\n\t\t\t\tvaddr = sidt_ea;\n\t\t\t\texc = EXC_BAD_ACCESS;\n\t\t\t\tcode = KERN_INVALID_ADDRESS;\n\t\t\t\tsubcode = vaddr;\n\t\t\t\tbreak;\n\t\t\t}\n\t\t}\n\t\t/*\n\t\t * There's a wide range of circumstances which generate this\n\t\t * class of exception. From user-space, many involve bad")

# 4: um_ufault_report call before the exception is raised
sub('\t\tuint16_t cs;\n\t\tboolean_t intrs;\n\n\t\tif (is_saved_state64(saved_state)) {\n\t\t\tcs = saved_state64(saved_state)->isf.cs;\n\t\t} else {',
    '\t\tuint16_t cs;\n\t\tboolean_t intrs;\n\n\t\tif (um_ufault_log) {\n\t\t\tum_ufault_report(thread, type, vaddr, rip, err, exc, code, saved_state);\n\t\t}\n\n\t\tif (is_saved_state64(saved_state)) {\n\t\t\tcs = saved_state64(saved_state)->isf.cs;\n\t\t} else {')

if '%%db' in s or '%%dr' in s:
    sys.exit('gen-trap: debug register access left in trap.c')

lic_end = s.index('@APPLE_OSREFERENCE_LICENSE_HEADER_END@')
lic_end = s.index('*/', lic_end) + 2
s = (s[:lic_end] + '''
/*
 * GENERATED by xnu/machine/um/tools/gen-trap.py from xnu-12377.121.6 osfmk/i386/trap.c
 * (xnu-um: paravirtual CR/MSR access via um_pv.h, debug-register access removed).
 * Do not edit; re-run the generator.
 * UM-COMPONENT: osfmk
 */
#include "um_pv.h"
''' + s[lic_end:])
open(out, 'w').write(s)
