# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Unit tests: encodings assembled by hand (ARM ARM) and cross-checked against capstone."""
import sys, os, struct
sys.path.insert(0, os.path.dirname(__file__))
import scan_arm64 as s

CASES = [
    # word,       kind,       name,            el0
    (0xD53BD060, "sysreg", "TPIDRRO_EL0", "ok"),       # mrs x0, tpidrro_el0
    (0xD53BE040, "sysreg", "CNTVCT_EL0", "ok"),        # mrs x0, cntvct_el0
    (0xD53BE020, "sysreg", "CNTPCT_EL0", "trap"),      # mrs x0, cntpct_el0 (EL0PCTEN=0 on Linux)
    (0xD5381000, "sysreg", "SCTLR_EL1", "trap"),       # mrs x0, sctlr_el1
    (0xD5181000, "sysreg", "SCTLR_EL1", "trap"),       # msr sctlr_el1, x0
    (0xD538D080, "sysreg", "TPIDR_EL1", "trap"),       # mrs x0, tpidr_el1
    (0xD5380000, "sysreg", "MIDR_EL1", "emul"),        # mrs x0, midr_el1
    (0xD5380720, "sysreg", "S3_0_C0_C7_1", "emul"),    # mrs x0, id_aa64mmfr1_el1
    (0xD53B4220, "sysreg", "DAIF", "trap"),            # mrs x0, daif (SCTLR.UMA=0)
    (0xD53F2000, "sysreg", "S3_7_C2_C0_0", "trap"),
    (0xD53EF100, "sysreg", "S3_6_C15_C1_0", "trap"),   # Apple SPRR config
    (0xD539F000, "sysreg", "PMCR0(apple)", "trap"),
    (0xD508831F, "sys", "TLBI op1=0 CRn=8 CRm=3 op2=0", "trap"),  # tlbi vmalle1is
    (0xD50B7E20, "sys", "DC CIVAC", "ok"),
    (0xD5087620, "sys", "DC IVAC", "trap"),
    (0xD508751F, "sys", "IC IALLU", "trap"),
    (0xD50B7520, "sys", "IC IVAU", "ok"),
    (0xD50B7420, "sys", "DC ZVA", "ok"),
    (0xD5087800, "sys", "AT S1_0_C7_C8_0", "trap"),    # at s1e1r, x0
    (0xD50342DF, "pstate", "MSR DAIFSet, #2", "trap"),
    (0xD500419F, "pstate", "MSR PAN, #1", "trap"),
    (0xD503415F, "pstate", "MSR DIT, #1", "ok"),
    (0xD503207F, "hint", "WFI", "ok-semantic"),
    (0xD503205F, "hint", "WFE", "ok-semantic"),
    (0xD69F03E0, "eret", "ERET", "trap"),
    (0xD4000002, "hvc", "HVC #0x0", "trap"),
    (0xD4000003, "smc", "SMC #0x0", "trap"),
    (0xD4201000, "brk", "BRK #0x80", "ok-semantic"),
    (0x00201420, "apple-gxf", "GENTER", "trap"),
    (0x00201400, "apple-gxf", "GEXIT", "trap"),
    (0x00201220, "apple-amx", "AMX op17", "trap"),
]
NONE = [0xD503201F, 0xD5033FDF, 0xD5033BBF, 0xD503233F, 0x910003FD, 0xD65F03C0, 0xD503249F]  # nop isb dmb pacibsp mov ret bti


def main():
    bad = 0
    for w, kind, name, el0 in CASES:
        r = s.classify(w)
        if not r or r[0] != kind or r[1] != name or r[3] != el0:
            print("FAIL %08x -> %r (want %s %s %s)" % (w, r, kind, name, el0)); bad += 1
    for w in NONE:
        if s.classify(w) is not None:
            print("FAIL %08x should be ordinary, got %r" % (w, s.classify(w))); bad += 1
    try:
        import capstone
        md = capstone.Cs(capstone.CS_ARCH_ARM64, capstone.CS_MODE_ARM)
        for w, kind, name, el0 in CASES[:22]:
            ins = list(md.disasm(struct.pack("<I", w), 0))
            print("  %08x %-8s %-28s capstone: %s %s" % (w, kind, name, ins[0].mnemonic if ins else "?",
                                                       ins[0].op_str if ins else ""))
    except ImportError:
        pass
    print("arm64 classify: %d cases, %d failures" % (len(CASES) + len(NONE), bad))
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
