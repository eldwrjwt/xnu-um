/*
 * xnu-um: interim stand-ins for the interfaces AppleImage4 and AppleMobileFileIntegrity register.
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * UM-COMPONENT: osfmk
 *
 * On a Mac both kexts are in the boot kernelcache and register img4if / amfi before
 * kernel_bootstrap_thread reaches trust_cache_runtime_init(), which panics without them
 * ("image4 interface not available"). Until the real kexts load, these stand-ins
 * describe a system with no trust caches and no entitlements:
 *   - img4if: version only. No trust caches are loaded on x86_64 (load_static_trust_cache() finds
 *     no "TrustCache" range), so no img4 entry point is reached.
 *   - amfi->TrustCache: every query reports "not found"; loading is refused.
 *   - amfi->OSEntitlements: answered from the signature's XML entitlements, which the MACF hook in
 *     um_amfi_macf.c attaches to each accepted blob (um_amfi_ent.cpp); context adjustment adds nothing.
 *   - Entry points with no meaningful "absent" answer panic with their name, so a caller that
 *     needs them shows up in the log instead of misbehaving.
 *   - MACF: um_amfi_macf.c registers the vnode_check_signature hook (CS_SIGNED, platform binaries).
 */
#include <mach/mach_types.h>
#include <kern/startup.h>
#include <kern/debug.h>
#include <kern/misc_protos.h>
#include <libkern/amfi/amfi.h>
#include <libkern/img4/interface.h>

static const img4_interface_t um_img4if = {
	.i4if_version = 15,     /* kern_trustcache.c requires >= 15 before it uses an entry point */
};

/* ---- libTrustCache ---- */

static inline TCReturn_t
um_tc_ret(uint8_t component, uint8_t error)
{
	return buildTCRet(component, error, 0);
}

static TCReturn_t
um_tc_loadModule(__unused TrustCacheRuntime_t *rt, const TCType_t type, __unused TrustCache_t *tc,
    __unused const uintptr_t addr, __unused const size_t size)
{
	if (type == kTCTypeStatic) {
		return um_tc_ret(kTCComponentLoadModule, kTCReturnSuccess);
	}
	return um_tc_ret(kTCComponentLoadModule, kTCReturnUnsupported);
}

static TCReturn_t
um_tc_load(__unused TrustCacheRuntime_t *rt, __unused TCType_t type, __unused TrustCache_t *tc,
    __unused const uintptr_t pa, __unused const size_t ps, __unused const uintptr_t ma, __unused const size_t ms)
{
	return um_tc_ret(kTCComponentLoad, kTCReturnUnsupported);
}

static TCReturn_t
um_tc_query(__unused const TrustCacheRuntime_t *rt, __unused TCQueryType_t qt,
    __unused const uint8_t cdhash[kTCEntryHashSize], __unused TrustCacheQueryToken_t *token)
{
	return um_tc_ret(kTCComponentQueryRuntime, kTCReturnNotFound);
}

static TCReturn_t
um_tc_getCapabilities(__unused const TrustCache_t *tc, __unused TCCapabilities_t *caps)
{
	return um_tc_ret(kTCComponentModuleCapabilities, kTCReturnUnsupported);
}

/* the query* accessors are only valid on a token from a successful query, which never happens */
static TCReturn_t
um_tc_queryGetTCType(__unused const TrustCacheQueryToken_t *t, __unused TCType_t *r)
{
	return um_tc_ret(kTCComponentQueryTCType, kTCReturnError);
}

static TCReturn_t
um_tc_queryGetCapabilities(__unused const TrustCacheQueryToken_t *t, __unused TCCapabilities_t *r)
{
	return um_tc_ret(kTCComponentModuleCapabilities, kTCReturnError);
}

static TCReturn_t
um_tc_queryGetHashType(__unused const TrustCacheQueryToken_t *t, __unused uint8_t *r)
{
	return um_tc_ret(kTCComponentQueryHashType, kTCReturnError);
}

static TCReturn_t
um_tc_queryGetFlags(__unused const TrustCacheQueryToken_t *t, __unused uint64_t *r)
{
	return um_tc_ret(kTCComponentQueryFlags, kTCReturnError);
}

static TCReturn_t
um_tc_queryGetConstraintCategory(__unused const TrustCacheQueryToken_t *t, __unused uint8_t *r)
{
	return um_tc_ret(kTCComponentQueryConstraintCategory, kTCReturnError);
}

static TCReturn_t
um_tc_queryGetUUID(__unused const TrustCacheQueryToken_t *t, __unused uint8_t r[kUUIDSize])
{
	return um_tc_ret(kTCComponentGetUUID, kTCReturnError);
}

/* ---- OSEntitlements: read from the signature's XML entitlements (um_amfi_ent.cpp) ---- */

extern void    *um_ent_dict_copy(void *osent);
extern bool     um_ent_xml_copy(void *osent, CS_GenericBlob **out);
extern kern_return_t um_ent_bool(const void *osent, const char *name);
extern kern_return_t um_ent_bool_proc(const proc_t p, const char *name);
extern kern_return_t um_ent_string(const void *osent, const char *name, const char *value);
extern kern_return_t um_ent_string_proc(const proc_t p, const char *name, const char *value);
extern kern_return_t um_ent_object(const void *osent, const char *name, void **obj);
extern kern_return_t um_ent_object_proc(const proc_t p, const char *name, void **obj);

static void
um_ent_invalidate(__unused void *osent)
{
}

static void *
um_ent_asdict(void *osent)
{
	return um_ent_dict_copy(osent);         /* retained: callers release the copy */
}

static CEError_t
um_ent_query(__unused void *osent, __unused uint8_t cdhash[CS_CDHASH_LEN], __unused CEQuery_t q, __unused size_t n)
{
	panic("xnu-um AMFI stand-in: OSEntitlements_query is not implemented");
}

static bool
um_ent_get_transmuted(__unused void *osent, __unused const CS_GenericBlob **blob)
{
	return false;                           /* DER comes from the signature's own DER slot */
}

static bool
um_ent_get_xml(void *osent, CS_GenericBlob **blob)
{
	return um_ent_xml_copy(osent, blob);
}

static bool
um_get_legacy_profile_exemptions(__unused const uint8_t **p, __unused size_t *len)
{
	return false;
}

static bool
um_get_udid(__unused const uint8_t **udid, __unused size_t *len)
{
	return false;
}

static void *
um_query_context_to_object(__unused CEQueryContext_t ctx)
{
	return NULL;
}

static kern_return_t
um_ent_adjustContext(__unused void *osent, __unused struct cs_blob *blob, __unused const CEContext_t *ctx)
{
	return KERN_SUCCESS;
}

static kern_return_t
um_ent_queryBoolean(const void *osent, const char *name)
{
	return um_ent_bool(osent, name);
}

static kern_return_t
um_ent_queryBooleanWithProc(const proc_t p, const char *name)
{
	return um_ent_bool_proc(p, name);
}

static kern_return_t
um_ent_queryString(const void *osent, const char *name, const char *value)
{
	return um_ent_string(osent, name, value);
}

static kern_return_t
um_ent_queryStringWithProc(const proc_t p, const char *name, const char *value)
{
	return um_ent_string_proc(p, name, value);
}

static kern_return_t
um_ent_copyObject(const void *osent, const char *name, void **obj)
{
	return um_ent_object(osent, name, obj);
}

static kern_return_t
um_ent_copyObjectWithProc(const proc_t p, const char *name, void **obj)
{
	return um_ent_object_proc(p, name, obj);
}

/* ---- MTE (no MTE on x86_64) ---- */

static bool
um_mte_soft_mode(__unused const proc_t p)
{
	return false;
}

static bool
um_mte_blob_false(__unused struct cs_blob *blob)
{
	return false;
}

static const amfi_t um_amfi = {
	.OSEntitlements_invalidate      = um_ent_invalidate,
	.OSEntitlements_asdict          = um_ent_asdict,
	.OSEntitlements_query           = um_ent_query,
	.OSEntitlements_get_transmuted  = um_ent_get_transmuted,
	.OSEntitlements_get_xml         = um_ent_get_xml,
	/* .CoreEntitlements: left zero; only the CoreEntitlements kext users read it */
	.get_legacy_profile_exemptions  = um_get_legacy_profile_exemptions,
	.get_udid                       = um_get_udid,
	.query_context_to_object        = um_query_context_to_object,
	.TrustCache = {
		.version                    = 2,        /* fields up to queryGetUUID */
		.loadModule                 = um_tc_loadModule,
		.load                       = um_tc_load,
		.query                      = um_tc_query,
		.getCapabilities            = um_tc_getCapabilities,
		.queryGetTCType             = um_tc_queryGetTCType,
		.queryGetCapabilities       = um_tc_queryGetCapabilities,
		.queryGetHashType           = um_tc_queryGetHashType,
		.queryGetFlags              = um_tc_queryGetFlags,
		.queryGetConstraintCategory = um_tc_queryGetConstraintCategory,
		.queryGetUUID               = um_tc_queryGetUUID,
	},
	.OSEntitlements = {
		.version                           = OSENTITLEMENTS_INTERFACE_VERSION,
		.adjustContext                     = um_ent_adjustContext,
		.queryEntitlementBoolean           = um_ent_queryBoolean,
		.queryEntitlementBooleanWithProc   = um_ent_queryBooleanWithProc,
		.queryEntitlementString            = um_ent_queryString,
		.queryEntitlementStringWithProc    = um_ent_queryStringWithProc,
		.copyEntitlementAsOSObject         = um_ent_copyObject,
		.copyEntitlementAsOSObjectWithProc = um_ent_copyObjectWithProc,
	},
	.has_mte_soft_mode                = um_mte_soft_mode,
	.has_mte_opt_out                  = um_mte_blob_false,
	.has_mte_inheritance_opt_out      = um_mte_blob_false,
	.has_mte_data_tagging_opt_out     = um_mte_blob_false,
	.has_mte_alias_restriction_opt_in = um_mte_blob_false,
};

/*
 * Before trust_cache_runtime_init() (kernel_bootstrap_thread) and before late-const is sealed. Boot kexts are
 * recorded by then (PE_init_iokit runs before EARLY_BOOT): when the real kext is among them it registers its own
 * interface from mac_policy_initmach() -> loadSecurityExtensions(), and a second registration panics ("interface
 * already set"), so the stand-in steps aside.
 */
extern bool um_kext_present(const char *bundle_id);   /* um_kext.cpp */
extern void um_amfi_macf_register(void);              /* um_amfi_macf.c */
extern void um_sandbox_stub_register(void);           /* um_sandbox_stub.c */
extern void um_quarantine_stub_register(void);        /* um_quarantine_stub.c */
static void
um_amfi_shim_register(void)
{
	if (img4if == NULL && !um_kext_present("com.apple.security.AppleImage4")) {
		img4_interface_register(&um_img4if);
	}
	if (amfi == NULL && !um_kext_present("com.apple.driver.AppleMobileFileIntegrity")) {
		amfi_interface_register(&um_amfi);
		um_amfi_macf_register();        /* before mac_policy_initmach() sets mac_late */
	} else if (amfi == NULL) {
		printf("xnu-um: AppleMobileFileIntegrity kext present; AMFI stand-in not registered\n");
	}
	um_sandbox_stub_register();             /* also before mac_policy_initmach() */
	um_quarantine_stub_register();
}
STARTUP(EARLY_BOOT, STARTUP_RANK_LAST, um_amfi_shim_register);
