#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026 xnu-um contributors.
"""kc_imports_vs_kernel.py BOOTKC SCAN.json NM.txt [--focus ID,ID...]

Compare the kernel symbols x86_64 KC kexts use with the symbols our kernel exports.
  BOOTKC     BootKernelExtensions.kc (its com.apple.kernel entry defines Apple's kernel symbols)
  SCAN.json  output of `x86_kextscan.py kc BOOTKC` (per-entry undefined symbols + direct-call targets)
  NM.txt     `nm -gU xnu/out/xnu-um.kernel`
Prints totals, the missing names, and per-focus-kext counts. Names and counts only.
"""
import argparse, collections, json, os, sys

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "kc"))
import kclib  # noqa: E402


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("kc")
    ap.add_argument("scan")
    ap.add_argument("nm")
    ap.add_argument("--focus", default="")
    a = ap.parse_args()
    ours = set(l.split()[-1] for l in open(a.nm) if len(l.split()) >= 3)
    kc = kclib.KernelCache(a.kc)
    kdef = dict(kc.by_id["com.apple.kernel"].defined_symbols())
    d = json.load(open(a.scan))["entries"]
    allu, allc = collections.Counter(), collections.Counter()
    for eid, v in d.items():
        for s in set(v["undefined"]):
            if s in kdef:
                allu[s] += 1
        for s in set(v["kernel_calls"]) | set(v["kernel_data_refs"]):
            if s and "+?" not in s and s != "?":
                allc[s] += 1
        if eid in a.focus.split(","):
            ku = {s for s in v["undefined"] if s in kdef}
            calls = {s for s in v["kernel_calls"] if s and "+?" not in s}
            print("%s: undefined=%d from-kernel=%d missing=%s | direct targets=%d missing=%s" % (
                eid, len(v["undefined"]), len(ku), sorted(ku - ours), len(calls), sorted(calls - ours)))
    print("our exports %d, Apple kernel defined %d (not exported by ours: %d)" % (len(ours), len(kdef), len(set(kdef) - ours)))
    print("kernel symbols imported via kext symtabs: %d, missing in ours: %s" % (len(allu), sorted(set(allu) - ours)))
    print("kernel functions reached by direct call/jmp: %d, missing in ours: %s" % (len(allc), sorted(set(allc) - ours)))


if __name__ == "__main__":
    main()
