/*
 * xnu-um x86_64: prelude for "wrapper" translation units.
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 *
 * A wrapper TU reuses an unmodified XNU source file:
 *     #include "um_pv.h"
 *     #include <i386/cpuid.c>
 * Included first, this header claims the include guards of osfmk/i386/proc_reg.h (with the
 * paravirtual inlines of um_proc_reg.h: CR/MSR access goes to the virtual register file) and
 * redirects cpuid.h's cpuid()/do_cpuid() and the pal_native.h cli/sti/hlt macros. Struct layouts are
 * unchanged, so wrapper objects and stock objects agree on every type. The wrapper object defines
 * the same symbols as the stock object, so xnu/build/link.sh drops the stock one.
 */
#ifndef _UM_PV_H_
#define _UM_PV_H_

#include "um_pv_proc_reg.h"          /* defines _I386_PROC_REG_H_ */

/*
 * architecture/i386/pio.h (in/out, reached through i386/pio.h from cpuid.h, tsc.c, acpi.c, ...):
 * claim its guard. Port I/O has no device behind it under xnu-um: reads return all ones (like an
 * empty ISA/PCI port), writes are dropped; um_cpuregs.c logs the first few.
 * pexpert/i386/protos.h defines its own in/out inlines unconditionally, so pexpert wrappers keep
 * them (none of the wrapped pexpert sources does port I/O; pe_serial.c is replaced by um_serial.c).
 */
#ifndef PEXPERT_KERNEL_PRIVATE
#define _ARCH_I386_PIO_H_
typedef unsigned short i386_ioport_t;
extern unsigned int um_x86_pio_in(i386_ioport_t port, unsigned int size);
extern void um_x86_pio_out(i386_ioport_t port, unsigned int size, unsigned int datum);
static __inline__ unsigned int   inl(i386_ioport_t port) { return um_x86_pio_in(port, 4); }
static __inline__ unsigned short inw(i386_ioport_t port) { return (unsigned short)um_x86_pio_in(port, 2); }
static __inline__ unsigned char  inb(i386_ioport_t port) { return (unsigned char)um_x86_pio_in(port, 1); }
static __inline__ void outl(i386_ioport_t port, unsigned int datum)   { um_x86_pio_out(port, 4, datum); }
static __inline__ void outw(i386_ioport_t port, unsigned short datum) { um_x86_pio_out(port, 2, datum); }
static __inline__ void outb(i386_ioport_t port, unsigned char datum)  { um_x86_pio_out(port, 1, datum); }
#endif /* !PEXPERT_KERNEL_PRIVATE */

/*
 * Literal __asm__("wbinvd") in stock sources (acpi.c, pmCPU.c): the cache flush has no meaning in a
 * user process and faults at CPL3. An assembler macro named like the mnemonic shadows it (the
 * integrated assembler looks up macros before instructions, module-level asm is parsed before
 * function bodies), so each such statement assembles to nothing.
 */
__asm__(".macro wbinvd\n.endm\n");

/* fpu.h xsetbv() (ucode.c): host XCR0 is fixed by Linux; um_cpuregs.c accepts only the current value */
extern void um_x86_xsetbv(uint32_t mask_hi, uint32_t mask_lo);

/* cpuid.h: rename its two inline asm helpers out of the way, then redirect */
#define cpuid    um_native_cpuid_unused
#define do_cpuid um_native_do_cpuid_unused
#include <i386/cpuid.h>
#undef cpuid
#undef do_cpuid
extern void um_x86_cpuid_regs(uint32_t *data);
extern void um_x86_do_cpuid(uint32_t selector, uint32_t *data);
#define cpuid(d)        um_x86_cpuid_regs(d)
#define do_cpuid(s, d)  um_x86_do_cpuid((s), (d))

/* pal_native.h: privileged macros -> soft interrupt mask / host idle (um_intr.c) */
#include <i386/pal_routines.h>
extern void um_pal_hlt(void);
extern void um_pal_sti(void);
extern void um_pal_cli(void);
extern void um_pal_stop_cpu(boolean_t cli) __attribute__((noreturn));
extern void um_pal_pmc_swi(void);
#undef pal_hlt
#undef pal_sti
#undef pal_cli
#undef pal_pmc_swi
#define pal_hlt()       um_pal_hlt()
#define pal_sti()       um_pal_sti()
#define pal_cli()       um_pal_cli()
#define pal_stop_cpu(c) um_pal_stop_cpu(c)
#define pal_pmc_swi()   um_pal_pmc_swi()

#endif /* _UM_PV_H_ */
