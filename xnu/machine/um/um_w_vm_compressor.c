/*
 * xnu-um wrapper TU (scratch nthreads, shape B PROTOTYPE): unmodified osfmk/vm/vm_compressor.c with host_info renamed
 * to the stock function (x86_64/um_w_host.c). With um_shape_b on, host_info reports the host allowance as max_cpus
 * (hw.ncpu for userland), fewer than the slots; vm_compressor_init sized its per-CPU decompression scratch buffers
 * (compressor_cpus) from it, and c_decompress_page indexes them by cpu_number(): a half decompressing on a slot at or
 * above the allowance wrote past them (into the panic scratch buffer, the freezer buffer, then the heap). The stock
 * host_info reports machine_info.max_cpus, which covers every slot. Off (um_allow_cpus == 0): both report the same.
 * Replaces vm_compressor.o (auto-exclusion: same symbols).
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * UM-COMPONENT: osfmk
 */
/* osfmk/conf/Makefile.template: vm_compressor.o_CWARNFLAGS_ADD += -Wno-sign-conversion */
#pragma clang diagnostic ignored "-Wsign-conversion"
#pragma clang diagnostic ignored "-Wunused-but-set-variable"   /* stock: number_yields, yields (release kdebug) */
#define host_info um_host_info_stock
#include <vm/vm_compressor.c>
#undef host_info
