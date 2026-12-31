/*
 * xnu-um: entitlements for the AMFI stand-in, read from the code signature as AMFI does.
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * UM-COMPONENT: libkern
 *
 * AMFI attaches an OSEntitlements object to every accepted cs_blob (csblob_os_entitlements_set from
 * its vnode_check_signature hook) and answers the kernel's entitlement queries (IOTaskHasEntitlement,
 * IOUserClient::copyClientEntitlement, csops CS_OPS_ENTITLEMENTS_BLOB) from it. Without it every
 * entitlement reads as absent: kernel services that check one refuse every daemon, and Security's
 * SecTaskCopyValueForEntitlement sees no XML entitlements.
 *
 * Here the attached object is an OSArray [OSDictionary entitlements, OSData raw XML blob], built from
 * the signature's embedded XML entitlements (CSSLOT_ENTITLEMENTS, whose hash csblob_get_entitlements
 * checks against the code directory). Nothing is trusted beyond what the signature already says:
 * there is no certificate, provisioning-profile or restricted-entitlement policy.
 */
#include <libkern/c++/OSArray.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSString.h>
#include <libkern/c++/OSUnserialize.h>
#include <libkern/OSByteOrder.h>

extern "C" {
#include <mach/mach_types.h>
#include <kern/cs_blobs.h>
#include <kern/kalloc.h>
#include <sys/types.h>
#include <sys/codesign.h>
typedef struct proc *proc_t;

void    *um_ent_create(struct cs_blob *blob);
void     um_ent_attach(struct cs_blob *blob);
void    *um_ent_dict_copy(void *osent);
bool     um_ent_xml_copy(void *osent, CS_GenericBlob **out);
kern_return_t um_ent_bool(const void *osent, const char *name);
kern_return_t um_ent_bool_proc(const proc_t p, const char *name);
kern_return_t um_ent_string(const void *osent, const char *name, const char *value);
kern_return_t um_ent_string_proc(const proc_t p, const char *name, const char *value);
kern_return_t um_ent_object(const void *osent, const char *name, void **obj);
kern_return_t um_ent_object_proc(const proc_t p, const char *name, void **obj);
}

#define UM_ENT_MAX_XML (1u << 20)

static OSDictionary *
um_ent_dict(const void *osent)
{
	OSArray *a = OSDynamicCast(OSArray, (OSObject *)(uintptr_t)osent);

	return a ? OSDynamicCast(OSDictionary, a->getObject(0)) : NULL;
}

static const void *
um_ent_of_proc(const proc_t p)
{
	struct cs_blob *blob = p ? csproc_get_blob(p) : NULL;

	return blob ? csblob_os_entitlements_get(blob) : NULL;
}

/* Parse the signature's XML entitlements; returns a retained OSArray or NULL. */
void *
um_ent_create(struct cs_blob *blob)
{
	void *start = NULL;
	size_t len = 0;
	const CS_GenericBlob *g;
	size_t xlen;
	char *xml;
	OSObject *parsed;
	OSDictionary *dict;
	OSData *raw;
	OSArray *arr = NULL;

	if (csblob_get_entitlements(blob, &start, &len) != 0 || start == NULL || len <= sizeof(*g)) {
		return NULL;
	}
	g = (const CS_GenericBlob *)start;
	if (ntohl(g->magic) != CSMAGIC_EMBEDDED_ENTITLEMENTS || ntohl(g->length) != len || len > UM_ENT_MAX_XML) {
		return NULL;
	}
	xlen = len - sizeof(*g);
	xml = (char *)kalloc_data(xlen + 1, Z_WAITOK);
	if (xml == NULL) {
		return NULL;
	}
	memcpy(xml, g->data, xlen);
	xml[xlen] = 0;
	parsed = OSUnserializeXML(xml);
	kfree_data(xml, xlen + 1);
	dict = OSDynamicCast(OSDictionary, parsed);
	if (dict == NULL) {
		if (parsed) {
			parsed->release();
		}
		return NULL;
	}
	raw = OSData::withBytes(start, (unsigned int)len);
	if (raw != NULL) {
		arr = OSArray::withCapacity(2);
		if (arr != NULL) {
			arr->setObject(dict);
			arr->setObject(raw);
		}
		raw->release();
	}
	dict->release();
	return arr;
}

/* MACF vnode_check_signature: attach the entitlements object to the blob being accepted. */
void
um_ent_attach(struct cs_blob *blob)
{
	OSArray *a;

	if (csblob_os_entitlements_get(blob) != NULL) {
		return;
	}
	a = (OSArray *)um_ent_create(blob);
	if (a != NULL) {
		csblob_os_entitlements_set(blob, a);    /* takes its own reference */
		a->release();
	}
}

void *
um_ent_dict_copy(void *osent)
{
	OSDictionary *d = um_ent_dict(osent);

	if (d != NULL) {
		d->retain();
	}
	return d;
}

bool
um_ent_xml_copy(void *osent, CS_GenericBlob **out)
{
	OSArray *a = OSDynamicCast(OSArray, (OSObject *)osent);
	OSData *raw = a ? OSDynamicCast(OSData, a->getObject(1)) : NULL;
	void *copy;

	if (raw == NULL || raw->getLength() == 0) {
		return false;
	}
	copy = kalloc_data(raw->getLength(), Z_WAITOK);    /* csops kfree_data()s it */
	if (copy == NULL) {
		return false;
	}
	memcpy(copy, raw->getBytesNoCopy(), raw->getLength());
	*out = (CS_GenericBlob *)copy;
	return true;
}

kern_return_t
um_ent_bool(const void *osent, const char *name)
{
	OSDictionary *d = um_ent_dict(osent);

	return (d != NULL && name != NULL && d->getObject(name) == kOSBooleanTrue) ? KERN_SUCCESS : KERN_DENIED;
}

kern_return_t
um_ent_bool_proc(const proc_t p, const char *name)
{
	return um_ent_bool(um_ent_of_proc(p), name);
}

kern_return_t
um_ent_string(const void *osent, const char *name, const char *value)
{
	OSDictionary *d = um_ent_dict(osent);
	OSObject *o = (d != NULL && name != NULL && value != NULL) ? d->getObject(name) : NULL;
	OSString *s = OSDynamicCast(OSString, o);
	OSArray *a = OSDynamicCast(OSArray, o);

	if (s != NULL) {
		return s->isEqualTo(value) ? KERN_SUCCESS : KERN_DENIED;
	}
	if (a != NULL) {
		for (unsigned i = 0; i < a->getCount(); i++) {
			s = OSDynamicCast(OSString, a->getObject(i));
			if (s != NULL && s->isEqualTo(value)) {
				return KERN_SUCCESS;
			}
		}
	}
	return KERN_DENIED;
}

kern_return_t
um_ent_string_proc(const proc_t p, const char *name, const char *value)
{
	return um_ent_string(um_ent_of_proc(p), name, value);
}

kern_return_t
um_ent_object(const void *osent, const char *name, void **obj)
{
	OSDictionary *d = um_ent_dict(osent);
	OSObject *o = (d != NULL && name != NULL) ? d->getObject(name) : NULL;

	if (obj == NULL) {
		return KERN_INVALID_ARGUMENT;
	}
	*obj = NULL;
	if (o == NULL) {
		return KERN_DENIED;
	}
	o->retain();
	*obj = o;
	return KERN_SUCCESS;
}

kern_return_t
um_ent_object_proc(const proc_t p, const char *name, void **obj)
{
	return um_ent_object(um_ent_of_proc(p), name, obj);
}
