# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026 xnu-um contributors.
"""Classify x86_64 instructions that fault or misbehave at CPL3 inside a Linux process.

x86 is variable length, so callers disassemble per function (LC_FUNCTION_STARTS / symbols) with
capstone and pass each capstone instruction to classify(insn) ->
    None or (kind, name, el0, group)
el0 (CPL3-on-Linux behaviour):
  'trap'          #GP/#UD -> SIGSEGV/SIGILL in a Linux process: must be trapped+emulated or replaced
  'emul'          faults, but Linux emulates it for user mode (UMIP: sgdt/sidt/smsw/sldt/str)
  'ok-semantic'   executes at CPL3 but with different meaning (popf ignores IF/IOPL, cpuid/rdtsc
                  return host values, int3/ud2 become SIGTRAP/SIGILL that the um kernel must route)
  'ok'            listed only for awareness (wrgsbase etc. are fine with Linux CR4.FSGSBASE)
"""
import capstone
from capstone import x86_const as X

PRIV = {
    # mnemonic: (group, el0)
    "cli": ("interrupt flag", "trap"), "sti": ("interrupt flag", "trap"),
    "hlt": ("halt/idle", "trap"), "mwait": ("halt/idle", "trap"), "monitor": ("halt/idle", "trap"),
    "mwaitx": ("halt/idle", "trap"), "monitorx": ("halt/idle", "trap"),
    "rdmsr": ("MSR", "trap"), "wrmsr": ("MSR", "trap"), "rdmsrlist": ("MSR", "trap"),
    "wrmsrlist": ("MSR", "trap"), "wrmsrns": ("MSR", "trap"),
    "in": ("port I/O", "trap"), "out": ("port I/O", "trap"),
    "insb": ("port I/O", "trap"), "insw": ("port I/O", "trap"), "insd": ("port I/O", "trap"),
    "outsb": ("port I/O", "trap"), "outsw": ("port I/O", "trap"), "outsd": ("port I/O", "trap"),
    "invlpg": ("TLB", "trap"), "invlpga": ("TLB", "trap"), "invpcid": ("TLB", "trap"),
    "invlpgb": ("TLB", "trap"), "tlbsync": ("TLB", "trap"),
    "lgdt": ("descriptor tables", "trap"), "lidt": ("descriptor tables", "trap"),
    "lldt": ("descriptor tables", "trap"), "ltr": ("descriptor tables", "trap"),
    "sgdt": ("descriptor tables", "emul"), "sidt": ("descriptor tables", "emul"),
    "sldt": ("descriptor tables", "emul"), "str": ("descriptor tables", "emul"),
    "smsw": ("control regs", "emul"), "lmsw": ("control regs", "trap"), "clts": ("control regs", "trap"),
    "swapgs": ("segment base", "trap"),
    "sysret": ("privileged return", "trap"), "sysretq": ("privileged return", "trap"),
    "sysexit": ("privileged return", "trap"), "sysexitq": ("privileged return", "trap"),
    "iretq": ("privileged return", "ok-semantic"), "iret": ("privileged return", "ok-semantic"),
    "iretd": ("privileged return", "ok-semantic"),
    "wbinvd": ("cache", "trap"), "invd": ("cache", "trap"), "wbnoinvd": ("cache", "trap"),
    "xsetbv": ("XSAVE control", "trap"), "xsaves": ("XSAVE supervisor", "trap"),
    "xrstors": ("XSAVE supervisor", "trap"), "xsaves64": ("XSAVE supervisor", "trap"),
    "xrstors64": ("XSAVE supervisor", "trap"),
    "rdpmc": ("perf counters", "trap"),
    "stac": ("SMAP", "trap"), "clac": ("SMAP", "trap"),
    "vmxon": ("VMX", "trap"), "vmxoff": ("VMX", "trap"), "vmread": ("VMX", "trap"),
    "vmwrite": ("VMX", "trap"), "vmlaunch": ("VMX", "trap"), "vmresume": ("VMX", "trap"),
    "vmptrld": ("VMX", "trap"), "vmptrst": ("VMX", "trap"), "vmclear": ("VMX", "trap"),
    "vmcall": ("VMX", "trap"), "invept": ("VMX", "trap"), "invvpid": ("VMX", "trap"),
    "vmfunc": ("VMX", "trap"), "vmrun": ("SVM", "trap"), "vmload": ("SVM", "trap"),
    "vmsave": ("SVM", "trap"), "vmmcall": ("SVM", "trap"), "skinit": ("SVM", "trap"),
    "stgi": ("SVM", "trap"), "clgi": ("SVM", "trap"),
    "encls": ("SGX", "trap"), "pconfig": ("misc", "trap"), "wrssd": ("CET", "ok-semantic"),
    "setssbsy": ("CET", "trap"), "clrssbsy": ("CET", "trap"), "wrussq": ("CET", "trap"),
    "wrussd": ("CET", "trap"),
    "popf": ("flags (IF ignored at CPL3)", "ok-semantic"), "popfq": ("flags (IF ignored at CPL3)", "ok-semantic"),
    "cpuid": ("cpuid (host values)", "ok-semantic"),
    "rdtsc": ("timestamp", "ok-semantic"), "rdtscp": ("timestamp", "ok-semantic"),
    "int3": ("breakpoint", "ok-semantic"), "int1": ("breakpoint", "ok-semantic"),
    "ud2": ("panic/assert trap", "ok-semantic"), "ud1": ("panic/assert trap", "ok-semantic"),
    "int": ("software interrupt", "trap"), "into": ("software interrupt", "trap"),
    "syscall": ("syscall", "ok-semantic"), "sysenter": ("syscall", "ok-semantic"),
    "wrgsbase": ("segment base", "ok"), "wrfsbase": ("segment base", "ok"),
    "rdgsbase": ("segment base", "ok"), "rdfsbase": ("segment base", "ok"),
}


def _reg_name(md, r):
    try:
        return md.reg_name(r) or ""
    except Exception:
        return ""


def classify(md, insn):
    m = insn.mnemonic
    # mov to/from control or debug registers
    if m == "mov":
        ops = insn.op_str
        for tok in ("cr0", "cr2", "cr3", "cr4", "cr8", "dr0", "dr1", "dr2", "dr3", "dr6", "dr7"):
            if tok in ops.replace(" ", "").split(","):
                return ("ctrlreg", "mov %s" % ops, "trap", "control/debug regs %s" % tok)
        if ops.split(",")[0].strip() in ("ss", "ds", "es"):
            return None
    if "gs:" in insn.op_str and m not in ("nop",):
        # XNU per-cpu data (cpu_data_t) is %gs-relative in kernel code; the um kernel must give the kext the
        # same cpu_data layout at the vCPU thread's gs base.
        return ("percpu", "%gs-relative " + m, "ok-semantic", "per-cpu %gs access")
    if m in PRIV:
        grp, el0 = PRIV[m]
        name = m
        if m == "int":
            name = "int %s" % insn.op_str
        elif m in ("rdmsr", "wrmsr"):
            name = m  # MSR index is in ecx, resolved by caller heuristics
        return ("priv", name, el0, grp)
    return None


def abs_kernel_operand(insn):
    """True if insn uses an absolute (no base, no RIP) memory operand or a sign-extended imm32
    in the top-2-GiB range, i.e. code that only works under -mcmodel=kernel style placement."""
    try:
        ops = insn.operands
    except capstone.CsError:
        return None
    for op in ops:
        if op.type == X.X86_OP_MEM:
            mem = op.mem
            if mem.base == 0 and mem.segment == 0:
                disp = mem.disp & 0xFFFFFFFFFFFFFFFF
                if disp >= 0xFFFFFFFF80000000:
                    return "abs-mem disp=0x%x" % disp
        elif op.type == X.X86_OP_IMM and op.size == 8:
            imm = op.imm & 0xFFFFFFFFFFFFFFFF
            # 4-byte encoded immediate sign-extended into the top 2 GiB
            if imm >= 0xFFFFFFFF80000000 and insn.size < 10:
                return "imm32-sext=0x%x" % imm
    return None


def make_md():
    md = capstone.Cs(capstone.CS_ARCH_X86, capstone.CS_MODE_64)
    md.detail = True
    md.skipdata = False
    return md


def rdmsr_index_hint(prev_insns):
    """Look back a few instructions for 'mov ecx, imm' to name the MSR."""
    for p in reversed(prev_insns[-6:]):
        if p.mnemonic == "mov" and p.op_str.startswith("ecx, "):
            v = p.op_str.split(",")[1].strip()
            return v
    return None
