/*
 * xnu-um kernel-smoke: a miniature of the libkern OSMetaClass conventions that kxld (and the host's
 * kxld-style linker, host/loader/kext.c) keys on: __ZN<cls>10superClassE -> __ZN<super>10gMetaClassE,
 * class vtable __ZTV<cls>, metaclass vtable __ZTVN<cls>9MetaClassE (parent: __ZTV11OSMetaClass),
 * _RESERVED<cls>N pad slots.  Not Apple code: names only, so the patching rules see the same shapes.
 *
 * SMOKE_OLD_HEADERS builds against an "older SDK": SmokeBase slot 2 is still the pad slot
 * _RESERVEDSmokeBase0 (the kernel now has f3() there) and Mid does not override f1() yet (the library
 * kext now does).  A kext built that way only works if its vtables are patched at link time.
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#ifndef SMOKE_LIBKERN_H
#define SMOKE_LIBKERN_H

inline void *operator new(decltype(sizeof(0)), void *p) noexcept { return p; }

class OSMetaClass {
public:
	constexpr OSMetaClass(const char *n, const OSMetaClass *s) : name_(n), super_(s) {}
	virtual int mcTag() const;
	virtual const char *getClassName() const;
	virtual void _RESERVEDOSMetaClass0();
	const char *name_;
	const OSMetaClass *super_;
};

class SmokeBase {
public:
	constexpr SmokeBase() {}
	virtual int f1();
	virtual int f2();
#ifdef SMOKE_OLD_HEADERS
	virtual void _RESERVEDSmokeBase0();
#else
	virtual int f3();
#endif
	virtual void _RESERVEDSmokeBase1();
	class MetaClass : public OSMetaClass {
	public:
		constexpr MetaClass() : OSMetaClass("SmokeBase", nullptr) {}
		int mcTag() const override;
	};
	static const MetaClass gMetaClass;
	int tag_ = 0;
};

/* org.xnu-um.smoke.lib */
class Mid : public SmokeBase {
public:
	constexpr Mid() {}
#ifndef SMOKE_OLD_HEADERS
	int f1() override;
#endif
	int f2() override;
	virtual int m1();
	class MetaClass : public OSMetaClass {
	public:
		constexpr MetaClass() : OSMetaClass("Mid", &SmokeBase::gMetaClass) {}
		int mcTag() const override;
	};
	static const OSMetaClass *const superClass;
	static const MetaClass gMetaClass;
};

extern "C" {
/* kmod_info_t layout (osfmk/mach/kmod.h, #pragma pack(4)): start at +180, stop at +188, 196 bytes */
#pragma pack(push, 4)
struct smoke_kmod_info {
	struct smoke_kmod_info *next;
	int info_version;
	unsigned id;
	char name[64], version[64];
	int reference_count;
	void *reference_list;
	unsigned long long address, size, hdr_size;
	int (*start)(struct smoke_kmod_info *ki, void *data);
	int (*stop)(struct smoke_kmod_info *ki, void *data);
};
#pragma pack(pop)
static_assert(sizeof(struct smoke_kmod_info) == 196, "kmod_info_t is 196 bytes");
/* kernel side (tests/kernel-smoke/libkern_fake.cpp) */
void smoke_kext_started(const char *who);
int smoke_kext_check_object(SmokeBase *obj, const OSMetaClass *meta);
}
#endif
