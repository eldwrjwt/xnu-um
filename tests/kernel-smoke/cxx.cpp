/*
 * xnu-um kernel-smoke: C++ with vtables. One object is constant-initialized (its vtable pointer is a
 * load-time fixup: auth rebase with address diversity on arm64e), one is constructed at run time
 * (vtable pointer signed by the constructor), the vtables themselves are fixups in __DATA_CONST.
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#include "smoke.h"

inline void *operator new(size_t, void *p) noexcept { return p; }
extern "C" void __cxa_pure_virtual(void) { for (;;) ; }

namespace {
struct Shape {
	constexpr Shape(int k) : k_(k) {}
	virtual int area() const = 0;
	virtual int kind() const { return k_; }
	int k_;
};
struct Square : Shape {
	constexpr Square(int s) : Shape(1), s_(s) {}
	int area() const override { return s_ * s_; }
	int s_;
};
struct Rect : Shape {
	constexpr Rect(int w, int h) : Shape(2), w_(w), h_(h) {}
	int area() const override { return w_ * h_; }
	int kind() const override { return 20 + Shape::kind(); }
	int w_, h_;
};
}

static constinit Square g_sq(7);                 /* vptr is a fixup */
static Shape *const g_shapes_const[] = { &g_sq }; /* pointer rebase */
alignas(16) static unsigned char g_rect_mem[sizeof(Rect)];

static int __attribute__((noinline)) area_of(const Shape *s) { return s->area() * 100 + s->kind(); }

extern "C" int smoke_cxx_test(void)
{
	int bad = 0;
	Shape *r = new (g_rect_mem) Rect(3, 4);
	if (area_of(g_shapes_const[0]) != 49 * 100 + 1) bad |= 1;
	if (area_of(r) != 12 * 100 + 22) bad |= 2;
	if (area_of(&g_sq) != 4901) bad |= 4;
	return bad;
}
