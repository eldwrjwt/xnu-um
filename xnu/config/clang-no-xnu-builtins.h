/* SPDX-License-Identifier: BSD-2-Clause-Patent
 * Fallback for compilers without UniXNU's llvm-xnu-builtin-type.patch (e.g. Debian clang-19).
 * DISCOVERY BUILDS ONLY: every type is treated as data-only with an empty signature, so kalloc_type
 * puts pointer-carrying types in data heaps (functional, but loses type isolation). The real build
 * uses the patched clang (xnu/build/toolchain.md). Forced in with -include by compile.sh when
 * UM_NO_XNU_BUILTINS=1. */
#if !__has_builtin(__builtin_xnu_type_summary)
#define __builtin_xnu_type_summary(...)        (0x4u)  /* KT_SUMMARY_GRANULE_TO_IDX(KT_GRANULE_DATA) */
#define __builtin_xnu_type_signature(...)      ""
#define __builtin_xnu_types_compatible(...)    1
#endif
