/*
 * xnu-um kernel-smoke: library kext org.xnu-um.smoke.lib (current headers). Mid : SmokeBase (kernel).
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#include "smoke_libkern.h"

int Mid::f1() { return 11; }
int Mid::f2() { return 20; }
int Mid::m1() { return 21; }
int Mid::MetaClass::mcTag() const { return 2; }
const OSMetaClass *const Mid::superClass = &SmokeBase::gMetaClass;
constinit const Mid::MetaClass Mid::gMetaClass;

static int lib_start(struct smoke_kmod_info *, void *)
{
	smoke_kext_started("org.xnu-um.smoke.lib");
	return 0;
}

extern "C" struct smoke_kmod_info kmod_info = {
	nullptr, 1, 0, "org.xnu-um.smoke.lib", "1.0", 0, nullptr, 0, 0, 0, lib_start, nullptr,
};
