/* Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * What mem/mem.c asks for and a Windows host has not: the file window (mem/dax.c, whose files come as Linux
 * descriptors), lazy kernel mappings (mem/memlazy.c) and the native window (mem/memnat.c). Each is optional. */
#include "mem/mem_int.h"
#include "runtime.h"

uint64_t um_dax_window_request(void) { return 0; }
void um_dax_window_init(void *va, uint64_t pa, uint64_t size) { (void)va; (void)pa; (void)size; }
int um_dax_giveback(void) { return 0; }
int um_dax_window(uint64_t *pa, uint64_t *size) { *pa = *size = 0; return 0; }
int um_dax_lookup(uint64_t pa, uint64_t len, struct um_dax_ref *r) { (void)pa; (void)len; (void)r; return -1; }
int64_t um_dax_map_at(void *va, uint64_t pa, uint64_t size, int prot)
{
	(void)va; (void)pa; (void)size; (void)prot;
	return -UM_DARWIN_ENOSYS;
}

void um_lazy_fill_ops(struct um_hostops *ops) { (void)ops; }   /* NULL: the kernel uses kmem_map_phys */

uint64_t um_nat_open(uint64_t want) { (void)want; return 0; }
void um_nat_close(void) { }
int um_nat_place(void *va, uint64_t pa, uint64_t size) { (void)va; (void)pa; (void)size; return 0; }
void um_nat_fill_ops(struct um_hostops *ops) { (void)ops; }
