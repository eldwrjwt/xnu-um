# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026 xnu-um contributors.
"""cut_src.py SOURCE TEST.c OUT: cut functions, "struct NAME" and "#NAME" (a macro) out of a kernel source file, in
its order, so that a unit test runs the kernel's own text. The test names them in lines that begin with " * CUT: "."""
import re
import sys

src = open(sys.argv[1]).read()
names = " ".join(re.findall(r"^ \* CUT: (.*)$", open(sys.argv[2]).read(), re.M))
out = []
for n in re.findall(r"struct \w+|#?\w+", names):
    if n.startswith("struct "):
        pat = r"^" + n + r" \{\n.*?^\};\n"
    elif n.startswith("#"):
        pat = r"^#define " + n[1:] + r"\b[^\n]*\n"
    else:
        # the return type on its own line, the name at the start of the next, up to the first brace in column 0
        pat = r"^[a-z][^\n;{}()]*\n" + n + r"\([^;{]*?\)\n\{\n.*?^\}\n"
    m = re.search(pat, src, re.S | re.M)
    if m is None:
        sys.exit("cut_src.py: %s not found" % n)
    out.append((m.start(), m.group(0)))
with open(sys.argv[3], "w") as f:
    f.write("/* made by cut_src.py */\n" + "\n".join(t for _, t in sorted(out)))
