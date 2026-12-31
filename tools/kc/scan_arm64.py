# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026 xnu-um contributors.
"""Classify AArch64 instruction words that cannot run (or behave differently) at Linux EL0.

classify(word) -> None (ordinary EL0 instruction) or a tuple
    (kind, regname, access, el0)
  kind   : 'sysreg' | 'sys' | 'pstate' | 'hint' | 'eret' | 'hvc' | 'smc' | 'svc' | 'brk'
           | 'apple-gxf' | 'apple-amx' | 'apple-other'
  regname: architectural name or S<op0>_<op1>_C<n>_C<m>_<op2>
  access : 'r' | 'w' | 'x'
  el0    : 'ok'        executes natively at Linux EL0 with default Linux SCTLR/CNTKCTL settings
           'emul'      traps but Linux emulates it for EL0 (ID-register MRS emulation)
           'trap'      SIGILL in a Linux process -> must be trapped+emulated by xnu-um or code replaced
  plus group(regname-tuple) giving a coarse register class for reporting.
Decoding is by encoding fields only (ARM ARM C5.2 / C6.2); capstone is only used for display.
"""

def sysreg_fields(w):
    return ((w >> 19) & 3, (w >> 16) & 7, (w >> 12) & 15, (w >> 8) & 15, (w >> 5) & 7)

# (op0, op1, CRn, CRm, op2) -> name. Architectural registers of interest.
ARCH = {
    # EL0-accessible on Linux
    (3, 3, 0, 0, 1): "CTR_EL0", (3, 3, 0, 0, 7): "DCZID_EL0",
    (3, 3, 4, 2, 0): "NZCV", (3, 3, 4, 2, 1): "DAIF", (3, 3, 4, 2, 5): "DIT", (3, 3, 4, 2, 6): "SSBS",
    (3, 3, 4, 2, 7): "TCO", (3, 3, 4, 2, 2): "SVCR", (3, 3, 4, 4, 0): "FPCR", (3, 3, 4, 4, 1): "FPSR",
    (3, 3, 4, 4, 2): "FPMR",
    (3, 3, 13, 0, 2): "TPIDR_EL0", (3, 3, 13, 0, 3): "TPIDRRO_EL0", (3, 3, 13, 0, 5): "TPIDR2_EL0",
    (3, 3, 14, 0, 0): "CNTFRQ_EL0", (3, 3, 14, 0, 1): "CNTPCT_EL0", (3, 3, 14, 0, 2): "CNTVCT_EL0",
    (3, 3, 14, 0, 5): "CNTPCTSS_EL0", (3, 3, 14, 0, 6): "CNTVCTSS_EL0",
    (3, 3, 14, 2, 0): "CNTP_TVAL_EL0", (3, 3, 14, 2, 1): "CNTP_CTL_EL0", (3, 3, 14, 2, 2): "CNTP_CVAL_EL0",
    (3, 3, 14, 3, 0): "CNTV_TVAL_EL0", (3, 3, 14, 3, 1): "CNTV_CTL_EL0", (3, 3, 14, 3, 2): "CNTV_CVAL_EL0",
    (3, 3, 2, 4, 0): "RNDR", (3, 3, 2, 4, 1): "RNDRRS",
    (3, 3, 9, 12, 0): "PMCR_EL0", (3, 3, 9, 13, 0): "PMCCNTR_EL0", (3, 3, 9, 12, 1): "PMCNTENSET_EL0",
    # EL1
    (3, 0, 0, 0, 0): "MIDR_EL1", (3, 0, 0, 0, 5): "MPIDR_EL1", (3, 0, 0, 0, 6): "REVIDR_EL1",
    (3, 0, 1, 0, 0): "SCTLR_EL1", (3, 0, 1, 0, 1): "ACTLR_EL1", (3, 0, 1, 0, 2): "CPACR_EL1",
    (3, 0, 2, 0, 0): "TTBR0_EL1", (3, 0, 2, 0, 1): "TTBR1_EL1", (3, 0, 2, 0, 2): "TCR_EL1",
    (3, 0, 2, 1, 0): "APIAKeyLo_EL1", (3, 0, 2, 1, 1): "APIAKeyHi_EL1", (3, 0, 2, 1, 2): "APIBKeyLo_EL1",
    (3, 0, 2, 1, 3): "APIBKeyHi_EL1", (3, 0, 2, 2, 0): "APDAKeyLo_EL1", (3, 0, 2, 2, 1): "APDAKeyHi_EL1",
    (3, 0, 2, 2, 2): "APDBKeyLo_EL1", (3, 0, 2, 2, 3): "APDBKeyHi_EL1", (3, 0, 2, 3, 0): "APGAKeyLo_EL1",
    (3, 0, 2, 3, 1): "APGAKeyHi_EL1",
    (3, 0, 4, 0, 0): "SPSR_EL1", (3, 0, 4, 0, 1): "ELR_EL1", (3, 0, 4, 1, 0): "SP_EL0",
    (3, 0, 4, 2, 0): "SPSel", (3, 0, 4, 2, 2): "CurrentEL", (3, 0, 4, 2, 3): "PAN", (3, 0, 4, 2, 4): "UAO",
    (3, 0, 4, 6, 0): "ICC_PMR_EL1",
    (3, 0, 5, 1, 0): "APDAKey?", (3, 0, 5, 2, 0): "ESR_EL1", (3, 0, 6, 0, 0): "FAR_EL1",
    (3, 0, 7, 4, 0): "PAR_EL1", (3, 0, 10, 2, 0): "MAIR_EL1", (3, 0, 10, 3, 0): "AMAIR_EL1",
    (3, 0, 12, 0, 0): "VBAR_EL1", (3, 0, 12, 1, 1): "DISR_EL1",
    (3, 0, 13, 0, 1): "CONTEXTIDR_EL1", (3, 0, 13, 0, 4): "TPIDR_EL1",
    (3, 0, 14, 1, 0): "CNTKCTL_EL1",
    (3, 1, 0, 0, 0): "CCSIDR_EL1", (3, 1, 0, 0, 1): "CLIDR_EL1", (3, 1, 0, 0, 7): "AIDR_EL1",
    (3, 2, 0, 0, 0): "CSSELR_EL1",
    (3, 0, 5, 1, 1): "AFSR1_EL1?", (3, 0, 5, 1, 0): "AFSR0_EL1",
    (2, 0, 0, 2, 2): "MDSCR_EL1", (2, 0, 1, 0, 4): "OSLAR_EL1", (2, 0, 1, 1, 4): "OSLSR_EL1",
    (2, 3, 0, 1, 0): "MDCCSR_EL0", (2, 3, 0, 4, 0): "DBGDTR_EL0", (2, 3, 0, 5, 0): "DBGDTRTX_EL0",
    (3, 4, 1, 1, 0): "HCR_EL2", (3, 4, 14, 1, 0): "CNTHCTL_EL2", (3, 4, 2, 1, 0): "VTTBR_EL2",
}
_ARCH_REV = {v: k for k, v in ARCH.items()}

# Apple implementation-defined registers whose names are confirmed by the public XNU source
# (osfmk/arm64/cpc_arm64.c uses these encodings for the CPMU; proc_reg.h defines KERNEL_CNT*).
APPLE_VERIFIED = {
    (3, 1, 15, 0, 0): "PMCR0(apple)", (3, 1, 15, 1, 0): "PMCR1(apple)", (3, 1, 15, 2, 0): "PMCR2(apple)",
    (3, 1, 15, 3, 0): "PMCR3(apple)", (3, 1, 15, 4, 0): "PMCR4(apple)", (3, 1, 15, 5, 0): "PMESR0(apple)",
    (3, 1, 15, 6, 0): "PMESR1(apple)", (3, 1, 15, 7, 0): "OPMAT0(apple)", (3, 1, 15, 8, 0): "OPMAT1(apple)",
    (3, 1, 15, 9, 0): "OPMSK0(apple)", (3, 1, 15, 10, 0): "OPMSK1(apple)", (3, 1, 15, 13, 0): "PMSR(apple)",
    (3, 4, 15, 9, 6): "KERNEL_CNTKCTL_EL1(apple)", (3, 4, 15, 10, 6): "KERNEL_CNTVCTSS_EL0(apple)",
    (3, 4, 15, 11, 7): "KERNEL_CNTVCT_EL0(apple)", (3, 1, 15, 0, 5): "KERNEL_CNTV_CTL_EL0(apple)",
    (3, 1, 15, 15, 4): "KERNEL_CNTV_TVAL_EL0(apple)",
}
for _i in range(10):
    APPLE_VERIFIED.setdefault((3, 2, 15, _i, 0), "PMC%d(apple)" % _i)


def regname(f):
    op0, op1, crn, crm, op2 = f
    if f in ARCH:
        return ARCH[f]
    if f in APPLE_VERIFIED:
        return APPLE_VERIFIED[f]
    return "S%d_%d_C%d_C%d_%d" % f


def group(f):
    """Coarse register class for a sysreg tuple."""
    op0, op1, crn, crm, op2 = f
    if op0 == 2:
        return "debug"
    if crn in (11, 15):
        if crn == 15:
            return {0: "apple-impl op1=0 (HID/chicken bits)", 1: "apple-impl op1=1 (CPMU control)",
                    2: "apple-impl op1=2 (CPMU counters)", 3: "apple-impl op1=3 (EL0 impl-def)",
                    4: "apple-impl op1=4 (SoC/ctl: CTRR,APCTL,kernel counters..)",
                    5: "apple-impl op1=5 (IPI/cluster)", 6: "apple-impl op1=6 (SPRR/GXF/APRR)",
                    7: "apple-impl op1=7 (uncore PMU)"}[op1]
        return "impl-defined CRn=11"
    if op1 == 4:
        return "EL2"
    if op1 == 5:
        return "EL12/EL02 alias"
    if op1 == 6:
        return "EL3"
    if f == (3, 3, 4, 2, 1):
        return "interrupt mask (DAIF)"
    if f == (3, 3, 13, 0, 3):
        return "thread ID (TPIDRRO_EL0 write)"
    if op1 == 3:
        if crn == 14:
            return "generic timer (EL0 view)"
        if crn == 9:
            return "PMU (EL0 view)"
        return "EL0 regs"
    # op1 in 0,1,2 -> EL1 space
    if crn == 0:
        return "ID regs"
    if crn == 1:
        return "system control (SCTLR/ACTLR/CPACR)"
    if crn == 2 and crm == 0:
        return "translation (TTBR/TCR)"
    if crn == 2:
        return "PAC keys"
    if crn == 4 and crm in (0, 1):
        return "exception state (SPSR/ELR/SP_EL0)"
    if crn == 4:
        return "PSTATE (SPSel/CurrentEL/PAN/UAO/DAIF)"
    if crn in (5, 6):
        return "fault syndrome (ESR/FAR/AFSR)"
    if crn == 7:
        return "PAR"
    if crn == 9:
        return "PMU/SPE (EL1)"
    if crn == 10:
        return "memory attributes (MAIR/AMAIR)"
    if crn == 12 and crm >= 8 or (crn == 4 and crm == 6):
        return "GIC CPU interface"
    if crn == 12:
        return "vector base / RAS"
    if crn == 13:
        return "thread ID (TPIDR_EL1/CONTEXTIDR)"
    if crn == 14:
        return "generic timer (EL1 ctl)"
    if crn == 3:
        return "MTE/other"
    return "other EL1"


# Registers that Linux EL0 can access natively (default Linux config).
EL0_OK_READ = {"CTR_EL0", "DCZID_EL0", "NZCV", "DIT", "SSBS", "TCO", "SVCR", "FPCR", "FPSR", "FPMR",
               "TPIDR_EL0", "TPIDRRO_EL0", "TPIDR2_EL0", "CNTFRQ_EL0", "CNTVCT_EL0", "CNTVCTSS_EL0",
               "RNDR", "RNDRRS"}
EL0_OK_WRITE = {"NZCV", "DIT", "SSBS", "TCO", "SVCR", "FPCR", "FPSR", "FPMR", "TPIDR_EL0", "TPIDR2_EL0"}


def _sysreg_el0(f, is_read):
    name = ARCH.get(f)
    if name:
        if is_read and name in EL0_OK_READ:
            return "ok"
        if not is_read and name in EL0_OK_WRITE:
            return "ok"
    op0, op1, crn, crm, op2 = f
    # Linux arm64 emulates MRS of the CPU-ID space (op0=3, op1=0, CRn=0, CRm=0 or 2..7) for EL0
    # (arch/arm64/kernel/cpufeature.c emulate_mrs / is_emulated); values are sanitised.
    if is_read and op0 == 3 and op1 == 0 and crn == 0 and (crm == 0 or 2 <= crm <= 7):
        return "emul"
    return "trap"


def _sys_op(f):
    """SYS (op0=1) instructions: DC/IC/AT/TLBI/... -> (name, el0)."""
    op0, op1, crn, crm, op2 = f
    if crn == 7:
        table = {
            (0, 1, 0): ("IC IALLUIS", "trap"), (0, 5, 0): ("IC IALLU", "trap"), (3, 5, 1): ("IC IVAU", "ok"),
            (0, 6, 1): ("DC IVAC", "trap"), (0, 6, 2): ("DC ISW", "trap"), (0, 10, 2): ("DC CSW", "trap"),
            (0, 14, 2): ("DC CISW", "trap"), (3, 4, 1): ("DC ZVA", "ok"), (3, 10, 1): ("DC CVAC", "ok"),
            (3, 11, 1): ("DC CVAU", "ok"), (3, 12, 1): ("DC CVAP", "ok"), (3, 13, 1): ("DC CVADP", "ok"),
            (3, 14, 1): ("DC CIVAC", "ok"), (3, 4, 3): ("DC GVA", "ok"), (3, 4, 4): ("DC GZVA", "ok"),
            (0, 6, 3): ("DC IGVAC", "trap"), (0, 6, 5): ("DC IGDVAC", "trap"),
            (3, 3, 4): ("CFP RCTX", "trap"), (3, 3, 5): ("DVP RCTX", "trap"), (3, 3, 7): ("CPP RCTX", "trap"),
        }
        if (op1, crm, op2) in table:
            return table[(op1, crm, op2)]
        if crm in (8, 9):
            return ("AT S%d_%d_C7_C%d_%d" % (op0, op1, crm, op2), "trap")
        if op1 == 3 and op2 in (3, 5) and crm in (10, 11, 12, 13, 14):
            return ("DC (MTE) op1=3 CRm=%d op2=%d" % (crm, op2), "ok")
        return ("SYS C7 op1=%d CRm=%d op2=%d" % (op1, crm, op2), "trap")
    if crn in (8, 9):
        return ("TLBI op1=%d CRn=%d CRm=%d op2=%d" % (op1, crn, crm, op2), "trap")
    if crn in (11, 15):
        return ("SYS impl-defined S1_%d_C%d_C%d_%d" % (op1, crn, crm, op2), "trap")
    return ("SYS S1_%d_C%d_C%d_%d" % (op1, crn, crm, op2), "trap")


PSTATE = {(0, 3): "UAO", (0, 4): "PAN", (0, 5): "SPSel", (3, 1): "SSBS", (3, 2): "DIT", (3, 4): "TCO",
          (3, 6): "DAIFSet", (3, 7): "DAIFClr", (3, 3): "SVCR*", (1, 0): "ALLINT/PM"}
PSTATE_EL0_OK = {"SSBS", "DIT", "TCO", "SVCR*"}


def classify(w):
    top = w & 0xFFC00000
    if top == 0xD5000000:  # system instruction class
        L = (w >> 21) & 1
        f = sysreg_fields(w)
        op0, op1, crn, crm, op2 = f
        if op0 >= 2:
            name = regname(f)
            if L:
                return ("sysreg", name, "r", _sysreg_el0(f, True), group(f))
            return ("sysreg", name, "w", _sysreg_el0(f, False), group(f))
        if op0 == 1:
            name, el0 = _sys_op(f)
            kind = "sys"
            grp = name.split(" ")[0] if not name.startswith("SYS") else "SYS other"
            return (kind, name, "x", el0, grp)
        # op0 == 0
        if crn == 4 and not L and (w & 0x1F) == 0x1F:
            name = PSTATE.get((op1, op2), "PSTATE op1=%d op2=%d" % (op1, op2))
            return ("pstate", "MSR " + name + ", #%d" % crm, "w",
                    "ok" if name in PSTATE_EL0_OK else "trap", "PSTATE immediate")
        if crn == 2 and op1 == 3 and (w & 0x1F) == 0x1F:
            if crm == 0 and op2 in (2, 3):
                nm = {2: "WFE", 3: "WFI"}[op2]
                # Linux leaves SCTLR_EL1.nTWE/nTWI set, so these do not trap at EL0, but WFI in kernel
                # code means "idle until interrupt" which must become a host wait.
                return ("hint", nm, "x", "ok-semantic", "wait")
            return None
        if crn == 1 and op1 == 3 and crm == 0 and op2 in (0, 1):
            return ("hint", "WFET" if op2 == 0 else "WFIT", "x", "ok-semantic", "wait")
        return None  # barriers, other hints, CLREX...
    if (w & 0xFFE0001F) == 0xD4000002:
        return ("hvc", "HVC #0x%x" % ((w >> 5) & 0xFFFF), "x", "trap", "hypervisor call")
    if (w & 0xFFE0001F) == 0xD4000003:
        return ("smc", "SMC #0x%x" % ((w >> 5) & 0xFFFF), "x", "trap", "secure monitor call")
    if (w & 0xFFE0001F) == 0xD4000001:
        return ("svc", "SVC #0x%x" % ((w >> 5) & 0xFFFF), "x", "ok-semantic", "syscall")
    if (w & 0xFFE0001F) == 0xD4200000:
        return ("brk", "BRK #0x%x" % ((w >> 5) & 0xFFFF), "x", "ok-semantic", "breakpoint/trap")
    if w in (0xD69F03E0, 0xD69F0BFF, 0xD69F0FFF):
        return ("eret", {0xD69F03E0: "ERET", 0xD69F0BFF: "ERETAA", 0xD69F0FFF: "ERETAB"}[w], "x",
                "trap", "exception return")
    if w == 0xD6BF03E0:
        return ("eret", "DRPS", "x", "trap", "exception return")
    # Apple-specific encodings in the architecturally UNALLOCATED/UDF space 0x0020xxxx.
    if w == 0x00201420:
        return ("apple-gxf", "GENTER", "x", "trap", "GXF (guarded level) / SPTM-TXM entry")
    if w == 0x00201400:
        return ("apple-gxf", "GEXIT", "x", "trap", "GXF (guarded level)")
    if (w & 0xFFFFFC00) == 0x00201000:
        op = (w >> 5) & 0x1F
        return ("apple-amx", "AMX op%d" % op, "x", "trap", "AMX coprocessor")
    if (w & 0xFFFF0000) == 0x00200000:
        return ("apple-other", "UDF-space 0x%08x" % w, "x", "trap", "unknown Apple encoding")
    return None
