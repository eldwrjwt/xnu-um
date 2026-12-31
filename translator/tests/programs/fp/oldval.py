# Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
# oldval.py OUT.S: the old value of a register, still needed after the register was changed in place. Own patterns only.
# One straight block each: xN is known, xC gets a copy, K loads make registers scarce, xN is changed by one instruction, then everything is stored.
# main.c knows the right answers: they are in the table with each function.
import sys
REGS = list(range(0, 16)) + list(range(19, 29))
OPS = [	# name, the copy, the change
	('and w', 'mov x{t}, x{f}', 'and w{n}, w{n}, #0xff'),
	('and w wide', 'mov x{t}, x{f}', 'and w{n}, w{n}, #0x7ffffff0'),
	('add x after w load', 'mov w{t}, w{f}', 'add x{n}, x{n}, #1'),
	('eor x after w load', 'mov w{t}, w{f}', 'eor x{n}, x{n}, #0xff00'),
]
o = ['\t.text', '\t.p2align 2', 'fn_base:']
table = []
for op, (name, copy, change) in enumerate(OPS):
	for n in REGS:
		for c in REGS:
			if n == c:
				continue
			for k, back in ((0, 0), (0, 1), (6, 1), (9, 0), (9, 1), (13, 0), (13, 1)):
				for first in (0, 1):
					i = len(table)
					table.append((op, n, c, k, first, back))
					load = '\tldr %s%d, [x16]' % ('w' if op >= 2 else 'x', c if back else n)
					o += ['f%d:' % i, '\tsub sp, sp, #96'] + ['\tstp x%d, x%d, [sp, #%d]' % (r, r + 1, 16 * j) for j, r in enumerate(range(19, 29, 2))]
					o += ['\tmov x16, x0'] + ([load, '\tb 1f', '1:'] if first else ['\tb 1f', '1:', load])
					o.append('\t' + copy.format(t=n if back else c, f=c if back else n))
					m = [r for r in REGS if r not in (n, c)][i % 7:][:k]
					o += ['\tldr x%d, [x16, #%d]' % (r, 8 * j + 8) for j, r in enumerate(m)]
					o.append('\t' + change.format(n=n))
					o += ['\tstr x%d, [x16, #%d]' % (r, 264 + 8 * j) for j, r in enumerate(m)]
					o += ['\tstr x%d, [x16, #512]' % c, '\tstr x%d, [x16, #520]' % n]
					o += ['\tldp x%d, x%d, [sp, #%d]' % (r, r + 1, 16 * j) for j, r in enumerate(range(19, 29, 2))] + ['\tadd sp, sp, #96', '\tret']
o += ['\t.globl _fn_first', '\t.set _fn_first, fn_base', '\t.section __TEXT,__const', '\t.globl _fn_count', '\t.globl _fn_table', '\t.p2align 3', '_fn_count:', '\t.long %d' % len(table), '_fn_table:']
for i, (op, n, c, k, first, back) in enumerate(table):
	o.append('\t.long f%d - fn_base, %d' % (i, op | n << 4 | c << 9 | k << 14 | first << 18 | back << 19))
open(sys.argv[1], 'w').write('\n'.join(o) + '\n')
print(len(table), 'functions')
