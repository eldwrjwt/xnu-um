/*
 * xnu-um arm64e: the kernel's copy of the host-ops table, re-signed for type-discriminated calls.
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * UM-COMPONENT: osfmk
 *
 * XNU's arm64e objects are built with -fptrauth-function-pointer-type-discrimination: a call through a
 * member of struct um_hostops authenticates with key IA and that member's type discriminator (um_puts:
 * `braa x2, x16` with x16 = 0xd507). The host is built without PAC and hands over a table that is either
 * IA-signed with discriminator 0 (sign mode, qemu-user: the process keys stay live) or raw (keys disabled,
 * real kernel: PAC instructions are no-ops). This file authenticates every function pointer with the host's
 * schema and re-signs it with the member's type discriminator into a kernel-owned copy; the kernel then
 * uses only the copy. In raw mode both steps are identities. A pointer the host did not sign the way it
 * says faults here, at entry, instead of at the first call.
 *
 * Pointers the kernel hands to the host (irq entry, trampolines, cpu_start entries) are stripped by the host
 * (xpaci) and need nothing here. The member list is generated from include/um/hostops.h
 * (um_hostops_fields.h); the static assert below fails the arm64 build when the struct grows without it.
 */
#include <stddef.h>
#include <stdint.h>
#include <ptrauth.h>
#include <um/hostops.h>
#include "um_hostops_fields.h"

const struct um_hostops *um_a64_hostops_resign(const struct um_hostops *ops);

#define UM_A64_MSZ(m) + sizeof(((struct um_hostops *)0)->m)
_Static_assert(0 UM_A64_HOSTOPS_MEMBERS(UM_A64_MSZ, UM_A64_MSZ) == sizeof(struct um_hostops),
    "struct um_hostops changed: regenerate xnu/machine/um/arm64/generated/um_hostops_fields.h");

#if __has_feature(ptrauth_function_pointer_type_discrimination)
#define UM_A64_FN_DISC(T) ptrauth_function_pointer_type_discriminator(T)
#else
#define UM_A64_FN_DISC(T) 0
#endif

static struct um_hostops um_a64_kops __attribute__((aligned(64)));

const struct um_hostops *
um_a64_hostops_resign(const struct um_hostops *ops)
{
	const size_t have = ops->size < sizeof(um_a64_kops) ? ops->size : sizeof(um_a64_kops);
	const unsigned char *s = (const unsigned char *)ops;
	unsigned char *d = (unsigned char *)&um_a64_kops;

	/* byte copy: runs before anything else in the kernel; members past the host's size stay zero (= absent) */
	for (size_t i = 0; i < have; i++) {
		d[i] = s[i];
	}
	/* what was not copied (shape D, hostops_d.h) counts as absent */
	um_a64_kops.size = (uint32_t)have;
#define UM_A64_RESIGN(m)                                                                                     \
	if (offsetof(struct um_hostops, m) + sizeof(ops->m) <= have) {                                       \
	        void *raw = *(void *const *)(const void *)&ops->m;                                           \
	        if (raw != NULL) {                                                                           \
	                *(void **)(void *)&um_a64_kops.m = ptrauth_auth_and_resign(raw, ptrauth_key_asia, 0, \
	                    ptrauth_key_asia, UM_A64_FN_DISC(__typeof__(ops->m)));                          \
	        }                                                                                            \
	}
#define UM_A64_SKIP(m)
	UM_A64_HOSTOPS_MEMBERS(UM_A64_RESIGN, UM_A64_SKIP)
#undef UM_A64_RESIGN
#undef UM_A64_SKIP
	return &um_a64_kops;
}
