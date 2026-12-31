#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""install.py ROOT SRC REL MODE [SRC REL MODE ...]: copy perf files into a mounted run root (the overlay view), with
the hostfs Darwin metadata (user.xnu-um.meta, owner root:wheel) that tools/macos-root/mkcmd.py writes. Writes via a temp
file + rename, deletes nothing. Run inside the container through tools/macos-root/ovl-exec.sh (tools/bench/bench.sh)."""
import importlib.util, os, sys

here = os.path.dirname(os.path.abspath(__file__))
spec = importlib.util.spec_from_file_location("mkcmd", os.path.join(here, "..", "macos-root", "mkcmd.py"))
mk = importlib.util.module_from_spec(spec)
spec.loader.exec_module(mk)
root, rest = sys.argv[1], sys.argv[2:]
if not rest or len(rest) % 3:
    sys.exit(__doc__)
for i in range(0, len(rest), 3):
    src, rel, mode = rest[i], rest[i + 1].strip("/"), int(rest[i + 2], 8)
    if ".." in rel.split("/"):
        sys.exit("install.py: bad REL %s" % rel)
    with open(src, "rb") as f:
        data = f.read()
    d = mk.mkdirs(root, os.path.dirname(rel))
    mk.put(os.path.join(d, os.path.basename(rel)), data, mode)
    print("install.py: /%s (%d bytes, mode %o)" % (rel, len(data), mode))
