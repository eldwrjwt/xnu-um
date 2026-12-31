# Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
# frt.py OUT.S: one floating-point instruction with K other vector registers in use. Own patterns only.
# f(area): v0-v2 = operands (area 0, 16, 32), K registers from area 64 on, the instruction (result in v31, or x9 moved there), then the result to
# area 48 and the K registers to area 448 on. main.c: the K registers must be unchanged and the result must be that of K = 0.
import sys
R = [3, 4, 5, 6, 7] + list(range(16, 31))
K = [0, 9, 10, 11, 12, 13, 14, 16, 20]
ops = []
for t in 'sd':
	u = [f'frint{m} {t}31, {t}0' for m in 'nmpzaxi'] + [f'{i} {t}31, {t}0' for i in ('fsqrt', 'frecpe', 'frsqrte', 'frecpx', 'fabs', 'fneg', 'scvtf', 'ucvtf')]
	u += [f'fcvt{m} {w}9, {t}0' for m in ('zs', 'zu', 'ns', 'as', 'pu', 'mu') for w in 'wx'] + [f'fcvtzs x9, {t}0, #7', f'fcvtzu {t}31, {t}0, #3']
	u += [f'{i} {t}31, {t}0, {t}1' for i in ('fadd', 'fsub', 'fmul', 'fdiv', 'fmax', 'fmin', 'fmaxnm', 'fminnm', 'fmulx', 'frecps', 'frsqrts', 'fnmul', 'fabd', 'fcmgt', 'facge')]
	u += [f'{i} {t}31, {t}0, {t}1, {t}2' for i in ('fmadd', 'fmsub', 'fnmadd', 'fnmsub')]
	u += [f'fcmp {t}0, {t}1\n\tmrs x9, nzcv', f'fcmpe {t}0, {t}1\n\tmrs x9, nzcv']
	ops += u
ops += ['fcvt d31, s0', 'fcvt s31, d0', 'fcvt h31, s0', 'fcvt h31, d0', 'fcvt s31, h0', 'fcvt d31, h0', 'fcvtxn s31, d0']
for v in ('2s', '4s', '2d'):
	a = f'v31.{v}, v0.{v}'
	ops += [f'frint{m} {a}' for m in 'nmpzaxi'] + [f'{i} {a}' for i in ('fsqrt', 'frecpe', 'frsqrte', 'fcvtzs', 'fcvtzu', 'fcvtas', 'fcvtnu', 'scvtf', 'fabs', 'fneg')]
	ops += [f'{i} {a}, v1.{v}' for i in ('fadd', 'fsub', 'fmul', 'fdiv', 'fmax', 'fmin', 'fmaxnm', 'fminnm', 'fmulx', 'frecps', 'frsqrts', 'fabd', 'faddp', 'fmaxp', 'fminnmp', 'fcmeq', 'fcmgt', 'facge')]
	ops += [f'mov v31.16b, v2.16b\n\t{i} {a}, v1.{v}' for i in ('fmla', 'fmls')]
ops += ['fcvtl v31.2d, v0.2s', 'fcvtn v31.2s, v0.2d', 'faddp s31, v0.2s', 'faddp d31, v0.2d', 'fmaxv s31, v0.4s', 'fminnmv s31, v0.4s']
o = ['\t.text', '\t.p2align 2', 'fn_base:']
for i, op in enumerate(ops):
	for k in K:
		o += ['f%d_%d:' % (i, k), '\tldp q0, q1, [x0]', '\tldr q2, [x0, #32]'] + ['\tldr q%d, [x0, #%d]' % (r, 64 + 16 * j) for j, r in enumerate(R[:k])]
		o.append('\t' + op)
		if '9, ' in op.split(',')[0] + ', ' or 'x9' in op: o.append('\tfmov d31, x9')
		o += ['\tstr q31, [x0, #48]'] + ['\tstr q%d, [x0, #%d]' % (r, 448 + 16 * j) for j, r in enumerate(R[:k])] + ['\tret']
o += ['\t.globl _fn_first', '\t.set _fn_first, fn_base', '\t.section __TEXT,__const', '\t.globl _fn_ops, _fn_ks, _fn_k, _fn_table, _fn_name'.replace(', ', '\n\t.globl ')]
o += ['\t.p2align 3', '_fn_ops:', '\t.long %d' % len(ops), '_fn_ks:', '\t.long %d' % len(K), '_fn_k:'] + ['\t.long %d' % k for k in K] + ['_fn_table:']
o += ['\t.long f%d_%d - fn_base' % (i, k) for i in range(len(ops)) for k in K]
o += ['_fn_name:'] + ['\t.ascii "%s"\n\t.space %d' % (n, 48 - len(n)) for n in (op.replace('\n\t', '; ') for op in ops)]
open(sys.argv[1], 'w').write('\n'.join(o) + '\n')
print(len(ops), 'instructions,', len(ops) * len(K), 'functions')
