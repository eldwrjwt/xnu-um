/*
 * xnu-um kernel-smoke: kernel half of the OSMetaClass miniature (kexts/smoke_libkern.h).  The C++ kexts
 * in kexts/ subclass SmokeBase; their vtables are patched by the host against the vtables below.
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#include "smoke.h"
#include "kexts/smoke_libkern.h"

int OSMetaClass::mcTag() const { return 0; }
const char *OSMetaClass::getClassName() const { return name_; }
void OSMetaClass::_RESERVEDOSMetaClass0() {}

int SmokeBase::f1() { return 1; }
int SmokeBase::f2() { return 2; }
int SmokeBase::f3() { return 3000; }
void SmokeBase::_RESERVEDSmokeBase1() {}
int SmokeBase::MetaClass::mcTag() const { return 1; }
constinit const SmokeBase::MetaClass SmokeBase::gMetaClass;

static char g_started[4][32];
static int g_nstarted;

extern "C" void smoke_kext_started(const char *who)
{
	kprintf("  kmod start: %s\n", who);
	if (g_nstarted < 4) {
		int i = 0;
		for (; who[i] && i < 31; i++) g_started[g_nstarted][i] = who[i];
		g_started[g_nstarted][i] = 0;
	}
	g_nstarted++;
}

extern "C" const char *smoke_kext_started_name(int i) { return i < g_nstarted && i < 4 ? g_started[i] : ""; }
extern "C" int smoke_kext_nstarted(void) { return g_nstarted; }

/* called by the child kext's start routine: virtual calls through the kernel's (new) view of SmokeBase */
extern "C" int smoke_kext_check_object(SmokeBase *obj, const OSMetaClass *meta)
{
	int a = obj->f1(), b = obj->f2(), c = obj->f3();
	kprintf("  child object: f1 %d f2 %d f3 %d (expect 11 200 3000)\n", a, b, c);
	int depth = 0, tags = 0;
	for (const OSMetaClass *m = meta; m && depth < 8; m = m->super_, depth++) {
		kprintf("  metaclass %s tag %d\n", m->getClassName(), m->mcTag());
		tags = tags * 10 + m->mcTag();
	}
	check(a == 11, "vtable patch: inherited slot re-pointed at the library's override (Mid::f1)");
	check(b == 200, "vtable: child override (Child::f2)");
	check(c == 3000, "vtable patch: old pad slot re-pointed at the kernel's new f3()");
	check(depth == 3 && tags == 321, "metaclass chain Child -> Mid -> SmokeBase with patched metaclass vtables");
	return a + b + c;
}
