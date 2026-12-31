# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Check kcinventory's x86_64 scan of tests/x86_priv.S (built into a dylib by tests/run_tests.sh)."""
import json, sys
d = json.load(open(sys.argv[1]))
e = d["entries"][0]
got = {}
for p in e["priv"]:
    got.setdefault(p["name"].split(" ecx=")[0] if p["name"].startswith(("rdmsr", "wrmsr")) else p["name"], []).append(p)
want_trap = ["cli", "sti", "hlt", "rdmsr", "wrmsr", "invlpg", "in", "out", "swapgs", "lgdt", "lidt", "ltr",
             "wbinvd", "xsetbv", "rdpmc", "stac", "clac"]
want_emul = ["sgdt"]
want_sem = ["popfq", "cpuid", "rdtsc", "%gs-relative mov"]
bad = 0
for n in want_trap + want_emul + want_sem:
    if n not in got:
        print("FAIL missing", n); bad += 1
for n in want_trap:
    if n in got and got[n][0]["el0"] != "trap":
        print("FAIL", n, "not trap"); bad += 1
ctrl = [p for p in e["priv"] if p["kind"] == "ctrlreg"]
if len(ctrl) < 4:
    print("FAIL ctrl regs", ctrl); bad += 1
msr = [p["name"] for p in e["priv"] if p["name"].startswith(("rdmsr", "wrmsr"))]
print("  msr sites:", msr)
if "rdmsr ecx=0xc0000101" not in msr:
    print("FAIL msr index hint"); bad += 1
fn = {p["name"]: p["functions"] for p in e["priv"]}
if fn.get("cli") != ["_f_irq"]:
    print("FAIL function attribution", fn.get("cli")); bad += 1
if not e["abs_kernel"]:
    print("FAIL abs top-2GiB operand not detected"); bad += 1
print("  abs:", e["abs_kernel"], e["abs_sites"])
if e["brk"].get("ud2") != 1 or e["brk"].get("int3") != 1:
    print("FAIL ud2/int3 count", e["brk"]); bad += 1
print("x86_64 scan: %d privileged kinds found, %d failures" % (len(e["priv"]), bad))
sys.exit(1 if bad else 0)
