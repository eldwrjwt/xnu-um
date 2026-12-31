/*
 * xnu-um kernel-smoke: KPI probe kext. Imports symbols that the first real targets (AMFI, Sandbox, IOSurface,
 * AppleFSCompression, apfs) take from the kernel, grouped by owner, so `make kpi-probe` can show which of them
 * our kernel image (xnu/out/xnu-um.kernel) exports without needing the macOS rootfs. Never run, only linked.
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#define IMP(sym) extern char sym[] __asm__(#sym);
#define REF(sym) (void *)sym,
#define SYMS(X) \
	/* libkern / IOKit (C++) */ \
	X(__ZN9IOService5startEPS_) X(__ZN9IOService4stopEPS_) X(__ZN9IOService10gMetaClassE) X(__ZTV9IOService) \
	X(__ZN8OSObject10gMetaClassE) X(__ZN11OSMetaClassC2EPKcPKS_j) X(__ZN11OSMetaClassD2Ev) X(__ZTV11OSMetaClass) \
	X(__ZN12OSDictionary14withCapacityEj) X(__ZN8OSString11withCStringEPKc) X(__ZN12IOUserClient10gMetaClassE) \
	X(_IOLog) X(_IOMalloc) X(_IOFree) X(_IOMallocZeroData) X(_OSKextGetCurrentIdentifier) X(_OSRuntimeInitializeCPP) \
	/* corecrypto (com.apple.kec.corecrypto, in-kernel) */ \
	X(_ccsha256_di) X(_ccsha1_di) X(_cc_clear) X(_ccdigest) X(_cccmac_one_shot_generate) \
	/* mach / osfmk */ \
	X(_lck_mtx_alloc_init) X(_lck_mtx_lock) X(_lck_grp_alloc_init) X(_thread_call_allocate) X(_kernel_thread_start) \
	X(_clock_get_uptime) X(_mach_absolute_time) X(_kalloc_data) X(_zalloc) X(_kprintf) X(_panic) \
	/* bsd: proc, kauth, vnode, vfs, sysctl, MAC */ \
	X(_proc_selfpid) X(_proc_ucred) X(_kauth_cred_get) X(_kauth_cred_getuid) X(_vnode_getattr) X(_vnode_lookup) \
	X(_vnode_put) X(_vfs_context_current) X(_vfs_fsadd) X(_sysctl_register_oid) X(_mac_policy_register) \
	X(_mac_label_get) X(_csblob_get_cdhash) X(_csproc_get_teamid) X(_cs_entitlements_dictionary_copy) \
	X(_decmpfs_validate_compressed_file) X(_buf_map) X(_ubc_getsize)

SYMS(IMP)

static void *const g_refs[] __attribute__((used)) = { SYMS(REF) };

int kpi_probe_count(void) { return (int)(sizeof(g_refs) / sizeof(g_refs[0])); }
