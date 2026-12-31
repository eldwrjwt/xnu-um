/* Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * Instructions the engine does not translate, done in software: exact, slow, rarely used.
 * Half precision vector forms, half precision with a fixed point, FMLAL/FMLSL, SQRDMLAH/SQRDMLSH, SQDMLAL/SQDMLSL and the half precision complex forms.
 * Written from the Arm Architecture Reference Manual; unpacking, rounding and NaN rules are the engine's own (0BSD).
 *
 * Half precision arithmetic goes through double. Sum and product of two halves are exact there. A quotient or root is
 * rounded to 53 bits first, which cannot change the second rounding to 11 bits in any mode: an inexact quotient or root of
 * 11-bit numbers is never that close to an 11-bit number or to the middle between two (53 >= 2 * 11 + 2). */
#include "soft.h"

#include <cmath>
#include <cstring>
#include <optional>
#include <tuple>

#include "dynarmic/common/fp/fpcr.h"
#include "dynarmic/common/fp/fpsr.h"
#include "dynarmic/common/fp/info.h"
#include "dynarmic/common/fp/op/FPMulAdd.h"
#include "dynarmic/common/fp/op/FPToFixed.h"
#include "dynarmic/common/fp/process_exception.h"
#include "dynarmic/common/fp/process_nan.h"
#include "dynarmic/common/fp/rounding_mode.h"
#include "dynarmic/common/fp/unpacked.h"

using namespace Dynarmic::FP;
using Half = FPInfo<u16>;
using i64 = std::int64_t;
using i128 = __int128;

namespace {

union Q {
	u16 h[8];
	u32 s[4];
	u64 d[2];
};

struct Num {
	FPType type;
	bool sign;
	double v;	/* the value, for zero and ordinary numbers */
	u16 raw;
	bool nan() const { return type == FPType::QNaN || type == FPType::SNaN; }
	bool inf() const { return type == FPType::Infinity; }
	bool zero() const { return type == FPType::Zero; }
};

struct Fp {
	FPCR cr;
	FPSR &sr;

	Num num(u16 x)
	{
		auto [t, s, u] = FPUnpack<u16>(x, cr, sr);
		double v = t == FPType::Nonzero ? std::ldexp(static_cast<double>(u.mantissa), u.exponent - 62) : 0.0;
		return {t, s, s ? -v : v, x};
	}
	u16 invalid()
	{
		FPProcessException(FPExc::InvalidOp, cr, sr);
		return Half::DefaultNaN();
	}
	u16 round(double v)	/* v is not zero */
	{
		u64 bits;
		std::memcpy(&bits, &v, 8);
		FPCR plain = cr;
		plain.FZ(false);
		FPSR none;
		return FPRound<u16>(std::get<2>(FPUnpack<u64>(bits, plain, none)), cr, sr);
	}
	/* v / 2^fbits, rounded once: every bit of v counts */
	u16 from_fixed(u64 v, bool is_signed, int fbits)
	{
		const bool s = is_signed && v >> 63;
		int e = -fbits;
		if (s)
			v = 0 - v;
		if (!v)
			return 0;
		if (v >> 63)		/* the engine's unpacked form has 63 bits; the last one stands for what is below it */
			v = v >> 1 | (v & 1), e++;
		return FPRound<u16>(ToNormalized(s, e, v), cr, sr);
	}
	std::optional<u16> nans(const Num &a, const Num &b) { return FPProcessNaNs<u16>(a.type, b.type, a.raw, b.raw, cr, sr); }

	u16 add(u16 x, u16 y, bool subtract = false)
	{
		Num a = num(x), b = num(y);
		if (auto n = nans(a, b))
			return *n;
		if (subtract)
			b.sign = !b.sign, b.v = -b.v;
		if (a.inf() && b.inf() && a.sign != b.sign)
			return invalid();
		if (a.inf() || b.inf())
			return Half::Infinity(a.inf() ? a.sign : b.sign);
		if (a.zero() && b.zero() && a.sign == b.sign)
			return Half::Zero(a.sign);
		double r = a.v + b.v;
		return r == 0 ? Half::Zero(cr.RMode() == RoundingMode::TowardsMinusInfinity) : round(r);
	}
	u16 abd(u16 x, u16 y) { return add(x, y, true) & 0x7fff; }
	u16 mul(u16 x, u16 y, bool extended)
	{
		Num a = num(x), b = num(y);
		if (auto n = nans(a, b))
			return *n;
		bool s = a.sign != b.sign;
		if ((a.inf() && b.zero()) || (a.zero() && b.inf()))
			return extended ? static_cast<u16>(0x4000 | Half::Zero(s)) : invalid();
		if (a.inf() || b.inf())
			return Half::Infinity(s);
		if (a.zero() || b.zero())
			return Half::Zero(s);
		return round(a.v * b.v);
	}
	u16 div(u16 x, u16 y)
	{
		Num a = num(x), b = num(y);
		if (auto n = nans(a, b))
			return *n;
		bool s = a.sign != b.sign;
		if ((a.inf() && b.inf()) || (a.zero() && b.zero()))
			return invalid();
		if (a.inf() || b.zero()) {
			if (!a.inf())
				FPProcessException(FPExc::DivideByZero, cr, sr);
			return Half::Infinity(s);
		}
		if (a.zero() || b.inf())
			return Half::Zero(s);
		return round(a.v / b.v);
	}
	u16 sqrt(u16 x)
	{
		Num a = num(x);
		if (a.nan())
			return FPProcessNaN<u16>(a.type, x, cr, sr);
		if (a.zero())
			return Half::Zero(a.sign);
		if (a.sign)
			return invalid();
		return a.inf() ? Half::Infinity(false) : round(std::sqrt(a.v));
	}
	u16 minmax(u16 x, u16 y, bool max, bool number)
	{
		Num a = num(x), b = num(y);
		if (number) {
			if (a.type == FPType::QNaN && b.type != FPType::QNaN)
				a = num(x = Half::Infinity(max));
			else if (a.type != FPType::QNaN && b.type == FPType::QNaN)
				b = num(y = Half::Infinity(max));
		}
		if (auto n = nans(a, b))
			return *n;
		double va = a.inf() ? (a.sign ? -INFINITY : INFINITY) : a.v, vb = b.inf() ? (b.sign ? -INFINITY : INFINITY) : b.v;
		const Num &r = (max ? va > vb : va < vb) ? a : b;
		if (r.zero())
			return Half::Zero(a.zero() && b.zero() ? (max ? a.sign && b.sign : a.sign || b.sign) : r.sign);
		return r.raw;
	}
	/* x >= y or x > y; a NaN makes it false and is an invalid operation */
	u16 compare(u16 x, u16 y, bool equal_too)
	{
		Num a = num(x), b = num(y);
		if (a.nan() || b.nan()) {
			FPProcessException(FPExc::InvalidOp, cr, sr);
			return 0;
		}
		double va = a.inf() ? (a.sign ? -INFINITY : INFINITY) : a.v, vb = b.inf() ? (b.sign ? -INFINITY : INFINITY) : b.v;
		return (equal_too ? va >= vb : va > vb) ? 0xffff : 0;
	}
	/* A half as a single of the same value; a NaN keeps its payload and stays signalling. */
	u32 widen(u16 x)
	{
		Num a = num(x);
		u32 s = static_cast<u32>(x & 0x8000) << 16;
		if (a.nan() || a.inf())
			return s | 0x7f800000 | static_cast<u32>(x & 0x3ff) << 13;
		float f = static_cast<float>(std::fabs(a.v));
		u32 r;
		std::memcpy(&r, &f, 4);
		return s | r;
	}
};

u32 field(u32 w, int hi, int lo) { return w >> lo & ((1u << (hi - lo + 1)) - 1); }

i64 saturate(i128 v, int bits, FPSR &sr)
{
	i128 max = (static_cast<i128>(1) << (bits - 1)) - 1;
	if (v > max || v < -max - 1) {
		sr.QC(true);
		return static_cast<i64>(v > 0 ? max : -max - 1);
	}
	return static_cast<i64>(v);
}

i64 get(const Q &q, int size, int i)
{
	return size == 1 ? static_cast<std::int16_t>(q.h[i]) : size == 2 ? static_cast<std::int32_t>(q.s[i]) : static_cast<i64>(q.d[i]);
}
void put(Q &q, int size, int i, i64 v)
{
	if (size == 1)
		q.h[i] = static_cast<u16>(v);
	else if (size == 2)
		q.s[i] = static_cast<u32>(v);
	else
		q.d[i] = static_cast<u64>(v);
}

u16 fold(Fp &f, const u16 *h, int n, bool max, bool number)
{
	if (n == 1)
		return h[0];
	u16 lo = fold(f, h, n / 2, max, number), hi = fold(f, h + n / 2, n / 2, max, number);
	return f.minmax(lo, hi, max, number);
}

/* FP16 "three same". key = U:a:opcode. */
bool three_same(Fp &f, u32 key, bool scalar, bool q, const Q &n, const Q &m, Q &r)
{
	int e = scalar ? 1 : q ? 8 : 4;
	bool a = key >> 3 & 1;
	if (key == 0x10 || key == 0x18 || key == 0x12 || key == 0x16 || key == 0x1e) {	/* pairs: first n, then m */
		if (scalar)
			return false;
		for (int i = 0; i < e; i++) {
			const Q &s = i < e / 2 ? n : m;
			u16 x = s.h[i * 2 % e], y = s.h[i * 2 % e + 1];
			r.h[i] = key == 0x12 ? f.add(x, y) : f.minmax(x, y, !a, !(key & 7));
		}
		return true;
	}
	for (int i = 0; i < e; i++) {
		u16 x = n.h[i], y = m.h[i];
		switch (key) {
		case 0x00: case 0x08:
			if (scalar)
				return false;
			r.h[i] = f.minmax(x, y, !a, true);
			break;
		case 0x1a: r.h[i] = f.abd(x, y); break;
		case 0x03: r.h[i] = f.mul(x, y, true); break;
		case 0x14: case 0x1c: r.h[i] = f.compare(x, y, !a); break;
		case 0x15: case 0x1d: r.h[i] = f.compare(x & 0x7fff, y & 0x7fff, !a); break;
		case 0x17:
			if (scalar)
				return false;
			r.h[i] = f.div(x, y);
			break;
		default: return false;
		}
	}
	return true;
}

/* FP16 "two register miscellaneous". key = U:a:opcode. */
bool two_reg(Fp &f, u32 key, bool scalar, bool q, const Q &n, Q &r)
{
	int e = scalar ? 1 : q ? 8 : 4;
	bool u = key >> 6;
	u32 low = key & 0x3f;
	auto fixed = [&](u16 x, RoundingMode m) { return static_cast<u16>(FPToFixed<u16>(16, x, 0, u, f.cr, m, f.sr)); };
	for (int i = 0; i < e; i++) {
		u16 x = n.h[i], &o = r.h[i];
		if (low == 0x1a)
			o = fixed(x, RoundingMode::ToNearest_TieEven);
		else if (low == 0x1b)
			o = fixed(x, RoundingMode::TowardsMinusInfinity);
		else if (low == 0x1c)
			o = fixed(x, RoundingMode::ToNearest_TieAwayFromZero);
		else if (low == 0x3a)
			o = fixed(x, RoundingMode::TowardsPlusInfinity);
		else if (low == 0x3b)
			o = fixed(x, RoundingMode::TowardsZero);
		else if (low == 0x1d) {
			double v = u ? static_cast<double>(x) : static_cast<double>(static_cast<std::int16_t>(x));
			o = v == 0 ? 0 : f.round(v);
		} else if (low == 0x2c)
			o = f.compare(x, 0, u);			/* > 0, >= 0 */
		else if (low == 0x2d && u)
			o = f.compare(0, x, true);		/* <= 0 */
		else if (low == 0x2e && !u)
			o = f.compare(0, x, false);		/* < 0 */
		else if (low == 0x3f && u && !scalar)
			o = f.sqrt(x);
		else
			return false;
	}
	return true;
}

}  // namespace

bool a64_soft(u32 w, const u64 *gpr, u64 *vec, u32 fpcr, u32 *fpsr)
{
	FPSR sr{*fpsr};
	Fp f{FPCR{fpcr}, sr};
	auto reg = [&](u32 i) {
		Q x;
		std::memcpy(&x, vec + i * 2, 16);
		return x;
	};
	const bool q = w >> 30 & 1, u = w >> 29 & 1;
	const u32 rm = field(w, 20, 16), size = field(w, 23, 22);
	const u32 h = field(w, 11, 11), l = field(w, 21, 21), mbit = field(w, 20, 20);
	const Q n = reg(field(w, 9, 5)), m = reg(rm), d = reg(field(w, 4, 0));
	Q r{};
	bool done = true;

	if ((w & 0x9f60c400) == 0x0e400400 || (w & 0xdf60c400) == 0x5e400400) {
		done = three_same(f, field(w, 29, 29) << 4 | field(w, 23, 23) << 3 | field(w, 13, 11), w >> 28 & 1, q, n, m, r);
	} else if ((w & 0x9f7e0c00) == 0x0e780800 || (w & 0xdf7e0c00) == 0x5e780800) {
		done = two_reg(f, field(w, 29, 29) << 6 | field(w, 23, 23) << 5 | field(w, 16, 12), w >> 28 & 1, q, n, r);
	} else if ((w & 0xff7ffc00) == 0x5e30c800 || (w & 0xff7ffc00) == 0x5e30f800) {	/* scalar pair: max, min */
		r.h[0] = f.minmax(n.h[0], n.h[1], !(size >> 1), !(w >> 12 & 1));
	} else if ((w & 0xfffffc00) == 0x5e30d800) {
		r.h[0] = f.add(n.h[0], n.h[1]);
	} else if ((w & 0xbf7ffc00) == 0x0e30c800 || (w & 0xbf7ffc00) == 0x0e30f800) {	/* across all elements */
		r.h[0] = fold(f, n.h, q ? 8 : 4, !(size >> 1), !(w >> 12 & 1));
	} else if ((w & 0xffc0f400) == 0x5f009000 || (w & 0xffc0f400) == 0x7f009000 || (w & 0xbfc0f400) == 0x2f009000) {
		u16 y = reg(rm & 15).h[h << 2 | l << 1 | mbit];
		for (int i = 0, e = w >> 28 & 1 && w >> 30 & 1 && field(w, 28, 24) == 0x1f ? 1 : q ? 8 : 4; i < e; i++)
			r.h[i] = f.mul(n.h[i], y, u);
	} else if ((w & 0x9f60fc00) == 0x0e20ec00 || (w & 0x9f60fc00) == 0x0e20cc00 || (w & 0x9fc03400) == 0x0f800000) {
		/* FMLAL, FMLSL: U = upper half; the two vector opcodes belong to one U each */
		const bool elem = field(w, 28, 24) == 0x0f;
		if (elem ? u != (w >> 15 & 1) : u == (w >> 13 & 1))
			return false;
		const bool sub = w >> (elem ? 14 : 23) & 1;
		const int e = q ? 4 : 2;
		const Q em = reg(rm & 15);
		for (int i = 0; i < e; i++) {
			u16 x = n.h[i + (u ? e : 0)], y = elem ? em.h[h << 2 | l << 1 | mbit] : m.h[i + (u ? e : 0)];
			r.s[i] = FPMulAdd<u32>(d.s[i], f.widen(sub ? x ^ 0x8000 : x), f.widen(y), f.cr, sr);
		}
	} else if ((w & 0xbf20f400) == 0x2e008400 || (w & 0xff20f400) == 0x7e008400
		|| (w & 0xbf00d400) == 0x2f00d000 || (w & 0xff00d400) == 0x7f00d000) {	/* SQRDMLAH, SQRDMLSH */
		if (size != 1 && size != 2)
			return false;
		const bool elem = w >> 24 & 1, sub = w >> (elem ? 13 : 11) & 1, scalar = w >> 28 & 1 && field(w, 31, 30) == 1
			&& field(w, 28, 25) == 0xf;
		const int bits = 8 << size, e = scalar ? 1 : (q ? 128 : 64) / bits;
		const Q em = size == 1 ? reg(rm & 15) : m;
		const int at = size == 1 ? h << 2 | l << 1 | mbit : h << 1 | l;
		for (int i = 0; i < e; i++) {
			i128 p = static_cast<i128>(get(n, size, i)) * get(elem ? em : m, size, elem ? at : i) * 2;
			i128 acc = (static_cast<i128>(get(d, size, i)) * (static_cast<i128>(1) << bits)) + (sub ? -p : p)
				+ (static_cast<i128>(1) << (bits - 1));
			put(r, size, i, saturate(acc >> bits, bits, sr));
		}
	} else if ((w & 0xbf20dc00) == 0x0e209000 || (w & 0xff20dc00) == 0x5e209000 || (w & 0xff20fc00) == 0x5e20d000
		|| (w & 0xbf00b400) == 0x0f003000 || (w & 0xff00b400) == 0x5f003000) {	/* SQDMLAL, SQDMLSL, scalar SQDMULL */
		if (size != 1 && size != 2)
			return false;
		const bool elem = w >> 24 & 1, scalar = field(w, 28, 25) == 0xf;
		const bool mull = !elem && w >> 14 & 1, sub = w >> (elem ? 14 : 13) & 1;
		const int bits = 8 << size, e = scalar ? 1 : 64 / bits, up = !scalar && q ? e : 0;
		const Q em = size == 1 ? reg(rm & 15) : m;
		const int at = size == 1 ? h << 2 | l << 1 | mbit : h << 1 | l;
		for (int i = 0; i < e; i++) {
			i128 p = saturate(static_cast<i128>(get(n, size, i + up)) * get(elem ? em : m, size, elem ? at : i + up) * 2,
				bits * 2, sr);
			i64 v = static_cast<i64>(p);
			if (!mull)
				v = saturate(static_cast<i128>(get(d, size + 1, i)) + (sub ? -p : p), bits * 2, sr);
			put(r, size + 1, i, v);
		}
	} else if ((w & 0x9ff0f400) == 0x0f10f400 || (w & 0xdff0f400) == 0x5f10f400
		|| (w & 0x9ff0fc00) == 0x0f10e400 || (w & 0xdff0fc00) == 0x5f10e400) {	/* SCVTF, UCVTF, FCVTZS, FCVTZU with a fixed point, half */
		if ((w & 0xfc00) != 0xe400 && (w & 0xfc00) != 0xfc00)
			return false;
		const int fbits = 32 - static_cast<int>(field(w, 22, 16));
		for (int i = 0, e = w >> 28 & 1 ? 1 : q ? 8 : 4; i < e; i++)
			r.h[i] = w >> 11 & 1 ? static_cast<u16>(FPToFixed<u16>(16, n.h[i], fbits, u, f.cr, RoundingMode::TowardsZero, sr))
				: f.from_fixed(u ? n.h[i] : static_cast<u64>(static_cast<i64>(static_cast<std::int16_t>(n.h[i]))), !u, fbits);
	} else if ((w & 0x7ffe0000) == 0x1ec20000) {		/* SCVTF, UCVTF from a general register with a fixed point, half */
		const bool x = w >> 31, un = w >> 16 & 1;
		const int scale = static_cast<int>(field(w, 15, 10));
		if (!x && scale < 32)
			return false;
		u64 v = field(w, 9, 5) == 31 ? 0 : gpr[field(w, 9, 5)];
		if (!x)
			v = un ? static_cast<u32>(v) : static_cast<u64>(static_cast<i64>(static_cast<std::int32_t>(v)));
		r.h[0] = f.from_fixed(v, !un, 64 - scale);
	} else if ((w & 0xffe00c00) == 0x1ee00800) {	/* scalar half arithmetic, two operands */
		const u16 x = n.h[0], y = m.h[0];
		switch (field(w, 15, 12)) {
		case 0: r.h[0] = f.mul(x, y, false); break;
		case 1: r.h[0] = f.div(x, y); break;
		case 2: r.h[0] = f.add(x, y); break;
		case 3: r.h[0] = f.add(x, y, true); break;
		case 4: r.h[0] = f.minmax(x, y, true, false); break;
		case 5: r.h[0] = f.minmax(x, y, false, false); break;
		case 6: r.h[0] = f.minmax(x, y, true, true); break;
		case 7: r.h[0] = f.minmax(x, y, false, true); break;
		case 8: r.h[0] = f.mul(x, y, false) ^ 0x8000; break;
		default: return false;
		}
	} else if ((w & 0xfffffc00) == 0x1ee1c000) {	/* scalar half square root */
		r.h[0] = f.sqrt(n.h[0]);
	} else if ((w & 0xbfe0ec00) == 0x2e40e400) {	/* FCADD, half */
		const bool rot270 = w >> 12 & 1;
		for (int i = 0; i < (q ? 8 : 4); i += 2) {
			r.h[i] = f.add(n.h[i], m.h[i + 1] ^ (rot270 ? 0 : 0x8000));
			r.h[i + 1] = f.add(n.h[i + 1], m.h[i] ^ (rot270 ? 0x8000 : 0));
		}
	} else if ((w & 0xbfe0e400) == 0x2e40c400 || (w & 0xbfc09400) == 0x2f401000) {	/* FCMLA, half */
		const bool elem = w >> 24 & 1;
		const u32 rot = elem ? field(w, 14, 13) : field(w, 12, 11);
		const u16 neg1 = rot == 1 || rot == 2 ? 0x8000 : 0, neg2 = rot >= 2 ? 0x8000 : 0;
		for (int i = 0; i < (q ? 8 : 4); i += 2) {
			const int k = elem ? (h << 1 | l) * 2 : i;
			const u16 x = n.h[i + (rot & 1)];
			r.h[i] = FPMulAdd<u16>(d.h[i], x, m.h[k + (rot & 1)] ^ neg1, f.cr, sr);
			r.h[i + 1] = FPMulAdd<u16>(d.h[i + 1], x, m.h[k + !(rot & 1)] ^ neg2, f.cr, sr);
		}
	} else {
		return false;
	}
	if (!done)
		return false;
	std::memcpy(vec + field(w, 4, 0) * 2, &r, 16);
	*fpsr = sr.Value();
	return true;
}
