# SPDX-License-Identifier: BSD-2-Clause-Patent
"""leancheck.py ROOT LIST BIN...: for each label of the LEAN list (tools/macos-root/lean-disabled.plist), print its
launchd plist's MachServices and which of the given binaries (paths relative to ROOT) contain one of those names
as a string. Parses files only."""
import glob, os, plistlib, sys

root, lst, bins = sys.argv[1], sys.argv[2], sys.argv[3:]
labels = [k for k, v in plistlib.load(open(lst, "rb")).items() if v is True]
jobs = {}
for d in ("System/Library/LaunchDaemons", "Library/LaunchDaemons"):
    for p in glob.glob(os.path.join(root, d, "*.plist")):
        try:
            j = plistlib.load(open(p, "rb"))
        except Exception:
            continue
        if isinstance(j, dict) and j.get("Label") in labels:
            jobs[j["Label"]] = (p, sorted((j.get("MachServices") or {}).keys()))
data = {}
for b in bins:
    with open(os.path.join(root, b), "rb") as f:
        data[b] = f.read()
for l in labels:
    p, ms = jobs.get(l, ("-", []))
    hits = sorted({os.path.basename(b) + ":" + m for b in bins for m in ms if m.encode() in data[b]})
    print("%-40s %d services  %s" % (l, len(ms), " ".join(hits) or "-"))
