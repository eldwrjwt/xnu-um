#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Generate x86_64/um_w_<name>.c wrapper TUs: um_pv.h prelude + the unmodified XNU source.
-D flags that XNU adds for that object (from its compile record) are reproduced as #defines.
Usage: gen-wrappers.py <xnu objdir DEVELOPMENT_X86_64> <out dir>"""
import json, sys, os
objdir, outdir = sys.argv[1], sys.argv[2]
# name: (source under xnu/src, component, object record)
W = {
    'mp_desc': ('osfmk/i386/mp_desc.c', 'osfmk'),
    'pcb_native': ('osfmk/i386/pcb_native.c', 'osfmk'),
    'tsc': ('osfmk/i386/tsc.c', 'osfmk'),
    'commpage': ('osfmk/i386/commpage/commpage.c', 'osfmk'),
    'pmCPU': ('osfmk/i386/pmCPU.c', 'osfmk'),
    'model_dep': ('osfmk/i386/AT386/model_dep.c', 'osfmk'),
    'mtrr': ('osfmk/i386/mtrr.c', 'osfmk'),
    'acpi': ('osfmk/i386/acpi.c', 'osfmk'),
    'ucode': ('osfmk/i386/ucode.c', 'osfmk'),
    'vmx_cpu': ('osfmk/i386/vmx/vmx_cpu.c', 'osfmk'),
    'machine_check': ('osfmk/i386/machine_check.c', 'osfmk'),
    'pal_routines': ('osfmk/i386/pal_routines.c', 'osfmk'),
    'kpc_x86': ('osfmk/x86_64/kpc_x86.c', 'osfmk'),
    'bsd_kern': ('osfmk/kern/bsd_kern.c', 'osfmk'),
    'prng_random': ('osfmk/prng/prng_random.c', 'osfmk'),
    'pe_kprintf': ('pexpert/i386/pe_kprintf.c', 'pexpert'),
    'pe_init': ('pexpert/i386/pe_init.c', 'pexpert'),
}
# per-wrapper text before / after the stock source (hooks that rename one stock function and wrap it)
PRE = {
    'bsd_kern': ['#define swap_task_map um_real_swap_task_map'],
    'commpage': ['/*',
                 ' * xnu-um: commpage_allocate() ends with vm_protect(kernel_map, RW) to drop X. vm_map_protect also drops W',
                 ' * from the pmap and leaves it to the next write fault. The first writer can be another vCPU in',
                 ' * thread_invoke (commpage_update_mach_approximate_time, interrupts off), where a kernel fault cannot be',
                 ' * resolved. Touch every page right after the vm_protect, here, with interrupts on (P-M6 kfault -> vm_fault),',
                 ' * before commPagePtr is published.',
                 ' */',
                 '#include <mach/mach_types.h>',
                 '#include <mach/vm_map.h>',
                 'static kern_return_t um_commpage_vm_protect(vm_map_t map, vm_offset_t addr, vm_size_t size,',
                 '    boolean_t set_max, vm_prot_t prot);',
                 '#define vm_protect um_commpage_vm_protect'],
    'pcb_native': ["/* xnu-um: machine_thread_destroy also frees the thread's host uthread (um_trap.c). In-process mode: a new thread gets a pair and",
                   '   a stack at its creation, and gives its place back at its end (um_kb.h) */',
                   '#define machine_thread_destroy um_stock_machine_thread_destroy',
                   '#define machine_thread_create um_stock_machine_thread_create'],
    'ucode': ['/* xnu-um: fpu.h xsetbv() -> um_x86_xsetbv (um_pv.h) */',
              '#define xsetbv um_native_xsetbv_unused',
              '#include <i386/fpu.h>',
              '#undef xsetbv',
              '#define xsetbv(hi, lo) um_x86_xsetbv((hi), (lo))'],
    'model_dep': ['/* xnu-um: the RSDP comes from the synthesized ACPI tables (um_firmware.c), not EFI config tables */',
                  '#define efi_get_rsdp_physaddr um_stock_efi_get_rsdp_physaddr'],
    'pmCPU': ['/*',
              ' * xnu-um: machine_idle() raises the timer vector with lapic_timer_swi() (`int $0xdd`) when timers are',
              ' * already due on idle entry. A user-mode `int n` is a #GP (host SIGSEGV); deliver the timer interrupt',
              ' * through the soft-interrupt path instead (um_intr.c).',
              ' */',
              '#include <i386/lapic.h>',
              'extern void um_lapic_timer_swi(void);',
              '#define lapic_timer_swi() um_lapic_timer_swi()'],
    'pe_init': ['/* xnu-um: add the UMPlatformExpert personality (um_platform.cpp) before IOService matching starts */',
                '#define StartIOKitMatching um_StartIOKitMatching'],
}
POST = {
    'bsd_kern': ['#undef swap_task_map',
                 '/*',
                 ' * exec, the credentials are final and the new map has no host process yet: in-process mode with reuse (um_ip_reuse)',
                 ' * gives a program whose credentials changed a host process that no other program had (um_pmap.c um_pmap_ip_fresh)',
                 ' */',
                 'bool um_ip_cred_changed(void *proc);            /* um_hosted_bsd.c */',
                 'void um_pmap_ip_fresh(struct pmap *pmap);       /* um_pmap.c */',
                 'extern uint32_t um_ip_reuse;',
                 'extern uint32_t um_ip_on;',
                 'extern uint64_t um_ip_fresh_n[2];',
                 'vm_map_t swap_task_map(task_t task, thread_t thread, vm_map_t map);',
                 'vm_map_t',
                 'swap_task_map(task_t task, thread_t thread, vm_map_t map)',
                 '{',
                 '\tvoid *const p = __improbable(um_ip_on != 0) && um_ip_reuse != 0 ? get_bsdtask_info(task) : NULL;',
                 '',
                 '\tif (p != NULL) {',
                 '\t\tconst bool f = um_ip_cred_changed(p);',
                 '\t\tos_atomic_inc(&um_ip_fresh_n[f], relaxed);',
                 '\t\tif (f) {',
                 '\t\t\tum_pmap_ip_fresh(vm_map_pmap(map));',
                 '\t\t}',
                 '\t}',
                 '\treturn um_real_swap_task_map(task, thread, map);',
                 '}'],
    'commpage': ['#undef vm_protect',
                 'static kern_return_t',
                 'um_commpage_vm_protect(vm_map_t map, vm_offset_t addr, vm_size_t size, boolean_t set_max, vm_prot_t prot)',
                 '{',
                 '\tkern_return_t kr = vm_protect(map, addr, size, set_max, prot);',
                 '',
                 '\tif (kr == KERN_SUCCESS && (prot & VM_PROT_WRITE)) {',
                 '\t\tfor (vm_offset_t va = trunc_page(addr); va < round_page(addr + size); va += PAGE_SIZE) {',
                 '\t\t\tvolatile uint8_t *p = (volatile uint8_t *)va;',
                 '\t\t\t*p = *p;      /* write fault -> vm_fault restores W */',
                 '\t\t}',
                 '\t}',
                 '\treturn kr;',
                 '}'],
    'pcb_native': ['#undef machine_thread_destroy',
                   '#undef machine_thread_create',
                   '#include "um_kb.h"',
                   'void machine_thread_create(thread_t thread, task_t task, bool first_thread);',
                   'void',
                   'machine_thread_create(thread_t thread, task_t task, bool first_thread)',
                   '{',
                   '\tum_stock_machine_thread_create(thread, task, first_thread);',
                   '\tif (__improbable(um_kb_ip_create != NULL) && !first_thread && um_kb_ip_prepare(task)) {',
                   '\t\t/* its first wakeup makes its host thread, at splsched, and can then only take a free stack; without one the',
                   '\t\t   thread would start on a vCPU and move later (as kernel_thread_create: a stack now) */',
                   '\t\tstack_alloc(thread);',
                   '\t}',
                   '}',
                   'void um_trap_thread_gone(thread_t thread);',
                   'void machine_thread_destroy(thread_t thread);',
                   'void',
                   'machine_thread_destroy(thread_t thread)',
                   '{',
                   '\tum_trap_thread_gone(thread);     /* idempotent; fpu_free() also calls it */',
                   '\tif (__improbable(um_kb_ip_create != NULL)) {',
                   '\t\tum_kb_ip_unreserve(thread);',
                   '\t\tif (thread->kernel_stack != 0) {        /* a creation that failed */',
                   '\t\t\tstack_free(thread);',
                   '\t\t}',
                   '\t}',
                   '\tum_stock_machine_thread_destroy(thread);',
                   '}'],
    'pe_init': ['#undef StartIOKitMatching',
                'extern void StartIOKitMatching(void);',
                'extern void um_platform_add_personality(void);',
                'void',
                'um_StartIOKitMatching(void)',
                '{',
                '\tum_platform_add_personality();',
                '\tStartIOKitMatching();',
                '}'],
    'model_dep': ['#undef efi_get_rsdp_physaddr',
                  'extern uint64_t um_x86_acpi_rsdp_pa;',
                  'uint64_t efi_get_rsdp_physaddr(void);',
                  'uint64_t',
                  'efi_get_rsdp_physaddr(void)',
                  '{',
                  '\treturn um_x86_acpi_rsdp_pa;',
                  '}'],
}
ref = {'osfmk': 'osfmk/DEVELOPMENT/startup.o', 'pexpert': 'pexpert/DEVELOPMENT/pe_init.o'}
def args(rel):
    return json.loads(open(os.path.join(objdir, rel + '.json')).read().strip().rstrip(','))['arguments']
for name, (src, comp) in W.items():
    obj = '%s/DEVELOPMENT/%s.o' % (comp, os.path.basename(src)[:-2])
    try:
        extra = [a for a in args(obj) if a not in set(args(ref[comp]))]
    except FileNotFoundError:
        extra = []
    defs = []
    for i, a in enumerate(extra):
        if a.startswith('-D') and len(a) > 2:
            defs.append(a[2:])
    # "-D" "X" split form
    al = args(obj) if os.path.exists(os.path.join(objdir, obj + '.json')) else []
    base = set(args(ref[comp]))
    for i, a in enumerate(al[:-1]):
        if a == '-D' and al[i + 1] not in base:
            defs.append(al[i + 1])
    lines = ['/*',
             ' * xnu-um x86_64 wrapper TU (GENERATED by xnu/machine/um/tools/gen-wrappers.py): unmodified',
             ' * xnu-12377.121.6 %s compiled with the paravirtual prelude um_pv.h (CR/MSR access ->' % src,
             ' * virtual register file, cpuid -> virtual view, cli/sti/hlt -> soft mask). Replaces %s.o.' % os.path.basename(src)[:-2],
             ' * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent',
             ' * UM-COMPONENT: %s' % comp,
             ' */']
    for d in sorted(set(defs)):
        k, _, v = d.partition('=')
        lines.append('#define %s %s  /* per-object flag of the stock build */' % (k, v or '1'))
    lines += ['#include "um_pv.h"'] + PRE.get(name, []) + ['#include "src/%s"' % src] + POST.get(name, []) + ['']
    open(os.path.join(outdir, 'um_w_%s.c' % name), 'w').write('\n'.join(lines))
    print(name, defs)
