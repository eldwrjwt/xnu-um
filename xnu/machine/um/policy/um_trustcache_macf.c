/*
 * xnu-um: promote binaries whose exact CDHash is in the static trust cache to CS_PLATFORM_BINARY.
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * UM-COMPONENT: bsd
 *
 * Apple's macOS 26 x86_64 AMFI kext accepts the static trust cache loaded from
 * /chosen/memory-map/TrustCache, but does not mark ad-hoc entries there as platform binaries on
 * Intel. This policy sits behind AMFI in mac_policy_list and promotes only exact CDHash matches
 * from the static trust cache (registered only when num_static_trust_caches > 0). Page-level code
 * signature hashes stay enforced by cs_validate_page().
 */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/vnode.h>
#include <sys/codesign.h>
#include <sys/ubc_internal.h>
#include <sys/trust_caches.h>
#include <kern/cs_blobs.h>
#include <kern/kalloc.h>
#include <kern/startup.h>
#include <security/mac_policy.h>

static int
um_tc_vnode_check_signature(struct vnode *vp, __unused struct label *label,
    __unused cpu_type_t cpu_type, struct cs_blob *cs_blob, unsigned int *cs_flags,
    __unused unsigned int *signer_type, __unused int flags, __unused unsigned int platform,
    __unused char **fatal_failure_desc, __unused size_t *fatal_failure_desc_len)
{
	TrustCacheQueryToken_t qt;

	if (cs_blob == NULL) {
		return 0;
	}
	if (query_trust_cache(kTCQueryTypeStatic, cs_blob->csb_cdhash, &qt) == KERN_SUCCESS) {
		*cs_flags = (*cs_flags & ~(unsigned int)CS_ADHOC) | CS_SIGNED | CS_VALID | CS_PLATFORM_BINARY;
		char *path = kalloc_data(MAXPATHLEN, Z_WAITOK | Z_ZERO);
		int len = MAXPATHLEN;
		if (path != NULL) {
			if (vp == NULL || vn_getpath(vp, path, &len) != 0) {
				strlcpy(path, "?", 2);
			}
			printf("xnu-um: trust cache: %s (cdhash %02x%02x%02x%02x) -> CS_PLATFORM_BINARY\n",
			    path, cs_blob->csb_cdhash[0], cs_blob->csb_cdhash[1],
			    cs_blob->csb_cdhash[2], cs_blob->csb_cdhash[3]);
			kfree_data(path, MAXPATHLEN);
		}
	}
	return 0;
}

static struct mac_policy_ops um_tc_macf_ops = {
	.mpo_vnode_check_signature = um_tc_vnode_check_signature,
};

static struct mac_policy_conf um_tc_macf_conf = {
	.mpc_name            = "um_trustcache",
	.mpc_fullname        = "xnu-um static trust cache promotion",
	.mpc_ops             = &um_tc_macf_ops,
	.mpc_loadtime_flags  = 0,
};

static mac_policy_handle_t um_tc_macf_handle;

static void
um_trustcache_macf_register(void)
{
	int err;

	if (num_static_trust_caches == 0) {
		return;
	}
	err = mac_policy_register(&um_tc_macf_conf, &um_tc_macf_handle, NULL);
	printf("xnu-um: trust cache MACF policy %s (err %d, static caches %u)\n",
	    err ? "not registered" : "registered", err, num_static_trust_caches);
}
STARTUP(LOCKDOWN, STARTUP_RANK_LAST, um_trustcache_macf_register);
