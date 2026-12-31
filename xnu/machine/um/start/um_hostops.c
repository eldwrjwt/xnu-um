/*
 * xnu-um machine layer: host-ops table storage, validation, early console.
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#include <sys/cdefs.h>
#include "um_private.h"
#include "um_slot.h"
#if defined(__x86_64__)
#include "um_heapf.h"
#endif

const struct um_hostops *um_ops;
/* strong definitions of the names xnu/stubs/common/um_stub_runtime.c declares weak (UM-STUB console) */
const struct um_hostops *um_host;
const struct um_boot_info *um_boot;
struct um_boot_info      um_bi;
uint32_t                 um_ncpus;
uint32_t                 um_ip_on;      /* 1: in-process mode, guest processes have this kernel mapped (set once at start) */
struct um_vcpu           um_vcpus[UM_MAX_CPUS];

static size_t
um_strlen(const char *s)
{
	size_t n = 0;
	while (s[n] != '\0') {
		n++;
	}
	return n;
}

void
um_early_puts(const char *s)
{
	if (um_ops != NULL && um_ops->console_write != NULL) {
		um_ops->console_write(s, um_strlen(s));
	}
}

void
um_early_putx(const char *label, uint64_t v)
{
	char buf[19];
	static const char hex[] = "0123456789abcdef";

	buf[0] = '0';
	buf[1] = 'x';
	for (int i = 0; i < 16; i++) {
		buf[2 + i] = hex[(v >> (60 - 4 * i)) & 0xf];
	}
	buf[18] = '\0';
	um_early_puts(label);
	um_early_puts(buf);
	um_early_puts("\n");
}

void
um_fatal(const char *msg)
{
	if (um_ops != NULL && um_ops->host_abort != NULL) {
		um_ops->host_abort(msg);
	}
	for (;;) {
		/* no host: nothing sane left to do; spin (no hlt: we run at CPL3) */
#if defined(__x86_64__)
		__asm__ volatile ("pause");
#else
		__asm__ volatile ("yield");
#endif
	}
}

int
um_host_errno(int64_t r)
{
	return r < 0 ? (int)-r : 0;
}

#define UM_REQUIRE(field) \
	do { if (ops->field == NULL) { um_fatal("xnu-um: host-ops entry missing: " #field); } } while (0)

/*
 * P-BI1: hostops.boot_ext (v6 extension). um_bext is the host's read-only struct (NULL: no op, an older host: the
 * um_* boot-args are used as before). Its tunables block (NUL-separated "key=value" strings, double-NUL terminated)
 * is turned into one space-separated string here, which PE_parse_boot_argn() / PE_parse_boot_arg_str() search
 * before the boot-args (xnu/patches/um/pexpert-boot-ext-tunables.patch), so TUNABLE()s and boot-arg lookups find
 * um_* tunables there without them being in the guest-visible boot-args (kern.bootargs).
 */
const struct um_boot_ext *um_bext;
static char um_bext_args_buf[sizeof(((struct um_boot_ext *)0)->tunables) + 1];

char *
um_boot_ext_args(void)
{
	return um_bext_args_buf[0] != '\0' ? um_bext_args_buf : NULL;
}

static void
um_boot_ext_attach(const struct um_hostops *ops)
{
	const struct um_boot_ext *e;
	size_t n = 0;

	if (ops->version < 6u || ops->boot_ext == NULL || (e = ops->boot_ext()) == NULL ||
	    e->size < __builtin_offsetof(struct um_boot_ext, kext_info) + sizeof(e->kext_info)) {
		return;
	}
	um_bext = e;
	if (!UM_BEXT_HAS(tunables)) {
		return;
	}
	for (size_t i = 0; i < sizeof(e->tunables) && n < sizeof(um_bext_args_buf) - 1; i++) {
		char c = e->tunables[i];
		if (c == '\0') {
			if (i + 1 >= sizeof(e->tunables) || e->tunables[i + 1] == '\0') {
				break;
			}
			c = ' ';
		}
		um_bext_args_buf[n++] = c;
	}
	um_bext_args_buf[n] = '\0';
}

void
um_hostops_attach(const struct um_hostops *ops, const struct um_boot_info *bi)
{
	if (ops == NULL || bi == NULL) {
		um_fatal("xnu-um: no host-ops");
	}
	um_ops = ops;   /* console usable from here on */
	um_host = ops;  /* xnu/stubs/um_stubs.h names (UM-STUB messages) */
	um_boot = bi;
	/* hostops.h: accept [UM_HOSTOPS_MIN_VERSION, UM_HOSTOPS_VERSION]; v6 entries are optional (um_hostop_v6) */
	if (ops->version < UM_HOSTOPS_MIN_VERSION || ops->version > UM_HOSTOPS_VERSION ||
	    bi->version < UM_HOSTOPS_MIN_VERSION || bi->version > UM_HOSTOPS_VERSION) {
		um_fatal("xnu-um: host-ops version mismatch");
	}
	/*
	 * Fields appended after reserved[1] (P-PERF5 b slide_share, slide_share_commit) are optional: a host built
	 * before them has a smaller table, and the kernel reads them only through um_hostop_sz() (NULL when absent).
	 */
	if (ops->size < __builtin_offsetof(struct um_hostops, slide_share)) {
		um_fatal("xnu-um: host-ops table too small");
	}
	UM_REQUIRE(console_write);
	UM_REQUIRE(host_abort);
	UM_REQUIRE(host_exit);
	UM_REQUIRE(now_ns);
	UM_REQUIRE(wall_ns);
	UM_REQUIRE(timer_arm);
	UM_REQUIRE(cpu_self);
	UM_REQUIRE(cpu_kick);
	UM_REQUIRE(cpu_idle);
	UM_REQUIRE(irq_poll);
	UM_REQUIRE(set_irq_entry);
	UM_REQUIRE(set_preempt_trampoline);
	UM_REQUIRE(cpu_start);
	UM_REQUIRE(kmem_reserve);
	UM_REQUIRE(kmem_map_phys);
	UM_REQUIRE(kmem_unmap);
	UM_REQUIRE(kmem_protect);
	UM_REQUIRE(as_create);
	UM_REQUIRE(as_destroy);
	UM_REQUIRE(as_map);
	UM_REQUIRE(as_unmap);
	UM_REQUIRE(as_protect);
	UM_REQUIRE(as_batch);
	UM_REQUIRE(uthread_create);
	UM_REQUIRE(uthread_destroy);
	UM_REQUIRE(uthread_run);
	UM_REQUIRE(uthread_kick);

	um_bi = *bi;
	um_boot_ext_attach(ops);
	if (bi->ncpus == 0 || bi->ncpus > UM_MAX_CPUS || bi->cpus == NULL) {
		um_fatal("xnu-um: bad cpu count");
	}
	if (bi->physmap == NULL || bi->phys_size == 0) {
		um_fatal("xnu-um: no RAM");
	}
	um_ncpus = bi->ncpus;
	for (uint32_t i = 0; i < um_ncpus; i++) {
		um_vcpus[i].sh = &bi->cpus[i];
		um_vcpus[i].index = i;
		um_vcpus[i].started = (i == 0);
		um_vcpus[i].timer_deadline_abs = UINT64_MAX;
		um_vcpus[i].running_uthread = 0;
		/* kernel interrupts start masked on every vCPU (like a CPU coming out of reset) */
		bi->cpus[i].irq_enabled = 0;
	}
#if defined(__x86_64__)
	um_slot_attach(bi);   /* shape B B0 (um_slot.c): off unless um_shape_b + XNU_UM_SHAPE_B=1 */
#endif
}

void *
um_phystokv(uint64_t pa)
{
#if defined(__x86_64__)
	if (__improbable(um_hf_is_pa(pa))) {
		return (void *)(uintptr_t)um_hf_kv(pa);
	}
#endif
	return (void *)((uintptr_t)um_bi.physmap + (uintptr_t)(pa - um_bi.phys_base));
}
