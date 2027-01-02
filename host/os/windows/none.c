/* Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * What the shared files ask for and a Windows host has not. All of it is optional: an op that is not there is NULL or
 * answers ENOSYS, a window has size 0, a measurement says nothing. The file window (mem/dax.c), lazy kernel mappings
 * (mem/memlazy.c) and the native window (mem/memnat.c) come first. */
#include "mem/mem_int.h"
#include "runtime_int.h"
#include "cpu_int.h"
#include "loader.h"
#include "where.h"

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

/* ---------------- what the rest of the host asks for ---------------- */

void um_slideshare_setup(struct um_hostops *ops) { (void)ops; }        /* shared pages of the dyld cache */
void um_slideshare_log(void) { }
void um_kmem_lazy_log(void) { }
int um_nat_window(uint64_t *pa, uint64_t *size, int *memfd) { *pa = *size = 0; *memfd = -1; return 0; }
int um_nat_pa_in_window(uint64_t pa, uint64_t len) { (void)pa; (void)len; return 0; }
int64_t um_nat_discard(uint64_t pa, uint64_t size) { (void)pa; (void)size; return -UM_DARWIN_ENOSYS; }

/* Images are read from their own files: no copies in a cache. */
void um_image_cache_init(const char *kernel) { (void)kernel; }
int um_image_snapshot(const char *path, char *out, size_t outlen) { (void)path; (void)out; (void)outlen; return -1; }
void um_filemap_add(const void *p, uint64_t len, const char *path) { (void)p; (void)len; (void)path; }

/* measuring memory */
void um_memacct_add(const char *cat, const char *name, const void *p, uint64_t len)
{
	(void)cat; (void)name; (void)p; (void)len;
}
void um_memacct_report(FILE *f, int per_range, int memfd, const char *when)
{
	(void)f; (void)per_range; (void)memfd; (void)when;
}
void um_memlog_start(void) { }
void um_memlog_sample(const char *tag) { (void)tag; }

/* processes of the guest: none, so nobody asks where a slot's thread is, and no thread is the kernel's own */
_Atomic int um_ip_exit_status;
int um_where_on;
int um_where_init(void) { return 0; }
void um_where_claim(uint32_t slot) { (void)slot; }
int64_t UM_HCALL um_where(struct um_slot_where *w, uint32_t n, uint32_t ask)
{
	(void)w; (void)n; (void)ask;
	return -UM_DARWIN_ENOSYS;
}
int UM_HCALL um_kb_thread_create(void (UM_HCALL *fn)(void *), void *arg)
{
	(void)fn; (void)arg;
	return -UM_DARWIN_ENOSYS;
}
void um_kb_mem_stats(void) { }

/* signals: kicks and faults are in context.c */
int um_signals_init(void) { return 0; }
int um_sig_irq(void) { return 0; }
void um_thread_state(uint32_t cpu, int tid) { (void)cpu; (void)tid; }
