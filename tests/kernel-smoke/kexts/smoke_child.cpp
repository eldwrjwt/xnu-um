/*
 * xnu-um kernel-smoke: kext org.xnu-um.smoke.child, built against OLD headers (SMOKE_OLD_HEADERS):
 *   Child vtable slot 0 names SmokeBase::f1 (the library's Mid::f1 is newer)  -> patched to Mid::f1
 *   Child vtable slot 2 names SmokeBase::_RESERVEDSmokeBase0 (absent now)     -> patched to SmokeBase::f3
 * plus one import nobody provides (_smoke_missing_fn, bound to a trap stub and never called).
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#define SMOKE_OLD_HEADERS 1
#include "smoke_libkern.h"

class Child : public Mid {
public:
	constexpr Child() {}
	int f2() override;
	class MetaClass : public OSMetaClass {
	public:
		constexpr MetaClass() : OSMetaClass("Child", &Mid::gMetaClass) {}
		int mcTag() const override;
	};
	static const OSMetaClass *const superClass;
	static const MetaClass gMetaClass;
};

int Child::f2() { return 200; }
int Child::MetaClass::mcTag() const { return 3; }
const OSMetaClass *const Child::superClass = &Mid::gMetaClass;
constinit const Child::MetaClass Child::gMetaClass;

extern "C" void smoke_missing_fn(void);
static volatile int g_never;
alignas(16) static unsigned char g_obj[sizeof(Child)];

static int child_start(struct smoke_kmod_info *, void *)
{
	smoke_kext_started("org.xnu-um.smoke.child");
	if (g_never)
		smoke_missing_fn();
	Child *c = new (g_obj) Child();
	return smoke_kext_check_object(c, &Child::gMetaClass) == 11 + 200 + 3000 ? 0 : 5;
}

extern "C" struct smoke_kmod_info kmod_info = {
	nullptr, 1, 0, "org.xnu-um.smoke.child", "1.0", 0, nullptr, 0, 0, 0, child_start, nullptr,
};
