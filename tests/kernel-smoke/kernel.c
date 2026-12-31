/*
 * xnu-um kernel-smoke: a tiny freestanding "kernel" Mach-O (x86_64 or arm64e, Apple target) that
 * exercises the host runtime and loader through struct um_hostops only:
 *   console, fixups (rebases, binds, auth pointers, C++ vtables), kmem_*, icache_sync, vCPU start,
 *   per-cpu timer IRQs, IPIs, soft-IRQ masking/irq_poll, an EL0-style kernel context switch,
 *   preemption from inside irq_entry with full register + red-zone preservation, per-cpu %gs base
 *   (x86_64), a host-loaded kext bound against this kernel, and a clean exit.
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#include <um/hostops.h>
#include "smoke.h"

const struct um_hostops *ops;
const struct um_boot_info *bi;
static volatile int g_checks, g_fails;

/* ---------------- freestanding libc bits ---------------- */
void *memset(void *d, int c, size_t n) { unsigned char *p = d; while (n--) *p++ = (unsigned char)c; return d; }
void *memcpy(void *d, const void *s, size_t n) { unsigned char *p = d; const unsigned char *q = s; while (n--) *p++ = *q++; return d; }
static size_t kstrlen(const char *s) { size_t n = 0; while (s[n]) n++; return n; }
static int kstrncmp(const char *a, const char *b, size_t n) { for (; n; n--, a++, b++) { if (*a != *b) return (unsigned char)*a - (unsigned char)*b; if (!*a) return 0; } return 0; }

/* ---------------- printing (varargs stay inside the image) ---------------- */
static volatile int g_conlock;
static void lock(volatile int *l) { while (__atomic_exchange_n(l, 1, __ATOMIC_ACQUIRE)) while (*l) ; }
static void unlock(volatile int *l) { __atomic_store_n(l, 0, __ATOMIC_RELEASE); }

static char *fmt_u(char *p, char *e, unsigned long long v, unsigned base, int width)
{
	char t[24];
	int n = 0;
	do { t[n++] = "0123456789abcdef"[v % base]; v /= base; } while (v);
	while (n < width && n < 24) t[n++] = '0';
	while (n && p < e) *p++ = t[--n];
	return p;
}

void kprintf(const char *f, ...)
{
	char buf[256], *p = buf, *e = buf + sizeof(buf) - 1;
	__builtin_va_list ap;
	__builtin_va_start(ap, f);
	for (; *f && p < e; f++) {
		if (*f != '%') { *p++ = *f; continue; }
		f++;
		int lng = 0, width = 0;
		while (*f >= '0' && *f <= '9') width = width * 10 + (*f++ - '0');
		while (*f == 'l') { lng++; f++; }
		switch (*f) {
		case 's': { const char *s = __builtin_va_arg(ap, const char *); while (s && *s && p < e) *p++ = *s++; break; }
		case 'c': *p++ = (char)__builtin_va_arg(ap, int); break;
		case 'd': { long long v = lng ? __builtin_va_arg(ap, long long) : __builtin_va_arg(ap, int);
			if (v < 0) { *p++ = '-'; v = -v; } p = fmt_u(p, e, (unsigned long long)v, 10, width); break; }
		case 'u': p = fmt_u(p, e, lng ? __builtin_va_arg(ap, unsigned long long) : __builtin_va_arg(ap, unsigned), 10, width); break;
		case 'x': p = fmt_u(p, e, lng ? __builtin_va_arg(ap, unsigned long long) : __builtin_va_arg(ap, unsigned), 16, width); break;
		case 'p': *p++ = '0'; if (p < e) *p++ = 'x'; p = fmt_u(p, e, (unsigned long long)(uintptr_t)__builtin_va_arg(ap, void *), 16, 0); break;
		default: *p++ = *f; break;
		}
	}
	__builtin_va_end(ap);
	lock(&g_conlock);
	ops->console_write(buf, (uint64_t)(p - buf));
	unlock(&g_conlock);
}

void check(int ok, const char *what)
{
	__atomic_fetch_add(&g_checks, 1, __ATOMIC_RELAXED);
	if (!ok) {
		__atomic_fetch_add(&g_fails, 1, __ATOMIC_RELAXED);
		kprintf("  FAIL: %s\n", what);
	}
}

static uint64_t parse_hex_arg(const char *name)
{
	const char *s = bi->boot_args;
	size_t nl = kstrlen(name);
	while (s && *s) {
		while (*s == ' ') s++;
		if (!kstrncmp(s, name, nl) && s[nl] == '=') {
			s += nl + 1;
			if (s[0] == '0' && s[1] == 'x') s += 2;
			uint64_t v = 0;
			for (;; s++) {
				int d = (*s >= '0' && *s <= '9') ? *s - '0' : (*s >= 'a' && *s <= 'f') ? *s - 'a' + 10 : -1;
				if (d < 0) break;
				v = v * 16 + (uint64_t)d;
			}
			return v;
		}
		while (*s && *s != ' ') s++;
	}
	return 0;
}

/* the boot-arg NAME= is present (the um_* debug copy of boot_info is optional: the host stopped passing it) */
static int has_arg(const char *name)
{
	const char *s = bi->boot_args;
	size_t nl = kstrlen(name);
	while (s && *s) {
		while (*s == ' ') s++;
		if (!kstrncmp(s, name, nl) && s[nl] == '=')
			return 1;
		while (*s && *s != ' ') s++;
	}
	return 0;
}

/* ---------------- interrupts ---------------- */
struct percpu g_percpu[UM_MAX_CPUS];

static inline struct um_cpu_shared *cs(uint32_t cpu) { return &bi->cpus[cpu]; }
void irq_disable(uint32_t cpu) { cs(cpu)->irq_enabled = 0; __atomic_signal_fence(__ATOMIC_SEQ_CST); }
void irq_enable(uint32_t cpu)
{
	__atomic_signal_fence(__ATOMIC_SEQ_CST);
	cs(cpu)->irq_enabled = 1;
	__atomic_thread_fence(__ATOMIC_SEQ_CST);
	if (cs(cpu)->pending)
		ops->irq_poll(cpu);
}

static volatile int g_preempt_armed, g_preempt_done;
static struct kctx g_ctx_main, g_ctx_a, g_ctx_b;
static volatile int g_current; /* 0 main, 1 A, 2 B */
static volatile uint64_t g_irq_nested_bad;
/* IPI lines are a coalescing pending bit (like a level/edge-merged interrupt): several kicks that
 * land before the target drains merge into one irq_entry.  Replies are therefore counted by the
 * senders, and cpu 0 only checks that it saw at least one IPI batch. */
static volatile uint64_t g_ipi_replies;

static volatile int g_preempt2_armed, g_preempt2_done, g_preempt_ctx_ok;

static int irq_entry(uint32_t cpu, uint64_t lines)
{
	struct percpu *pc = &g_percpu[cpu];
	if (cs(cpu)->irq_enabled || !cs(cpu)->in_irq)
		g_irq_nested_bad++;
	if (lines & (1ull << UM_IRQ_TIMER)) {
		pc->timer_irqs++;
		if (cpu == 0 && g_preempt_armed && g_current == 1) {
			/* preempt thread A from interrupt context: switch to B on this irq's stack */
			g_preempt_armed = 0;
			g_current = 2;
			smoke_switch(&g_ctx_a, &g_ctx_b);
			g_current = 1;
			pc->preempts++;
		}
		if (pc->timer_irqs < pc->timer_target)
			ops->timer_arm(cpu, ops->now_ns() + 2000000);
	}
	if (lines & (1ull << UM_IRQ_IPI)) {
		pc->ipis++;
		if (cpu != 0 && pc->ipis == 1) {
			__atomic_fetch_add(&g_ipi_replies, 1, __ATOMIC_SEQ_CST);
			ops->cpu_kick(0, UM_IRQ_IPI); /* reply */
		}
	}
	if (!arch_percpu_ok(pc))
		pc->gs_bad++;
	/* hostops v2: ask for preemption of thread A spinning in kernel text; only honoured on the
	   trampoline path (not irq_poll), so keep asking until smoke_preempt_handler runs */
	return (cpu == 0 && g_preempt2_armed && g_current == 1) ? 1 : 0;
}

/* entered through smoke_preempt_tramp on the interrupted thread A, soft IRQs enabled */
void smoke_preempt_handler(void)
{
	if (ops->cpu_self() != 0 || !g_preempt2_armed || g_current != 1)
		return;
	g_preempt_ctx_ok = cs(0)->irq_enabled == 1 && cs(0)->in_irq == 0;
	g_preempt2_armed = 0;
	g_current = 2;
	smoke_switch(&g_ctx_a, &g_ctx_b);
	g_current = 1;
	g_percpu[0].preempts2++;
}

static void wait_until(uint32_t cpu, volatile uint64_t *ctr, uint64_t target, int idle)
{
	uint64_t t0 = ops->now_ns();
	while (*ctr < target) {
		if (ops->now_ns() - t0 > 20000000000ull) {
			kprintf("  cpu %u: timeout waiting (%llu < %llu)\n", cpu, (unsigned long long)*ctr, (unsigned long long)target);
			check(0, "wait timeout");
			return;
		}
		if (idle) {
			irq_disable(cpu);
			if (!cs(cpu)->pending && *ctr < target)
				ops->cpu_idle(cpu, ops->now_ns() + 50000000);
			irq_enable(cpu);
		} else {
			smoke_cpu_relax(); /* kernel-text spin: IRQs arrive via the trampoline */
		}
	}
}

/* ---------------- P-M6 kernel page faults (set_kfault_entry) ----------------
 * Pages of one kmem_reserve region, all left unmapped; kfault maps page i to g_kf_pa + i*KF_PG.
 * Special pages: KF_EXEC (instruction fetch, mapped RX with generated code), KF_REC (kfault touches
 * KF_REC2 first: a nested kernel fault inside kfault), KF_BLOCK (kfault blocks in cpu_idle), KF_IRQ
 * (kfault waits for a timer IRQ delivered while it runs), [KF_CONC, KF_CONC+KF_NCONC) touched by two
 * vCPUs at once, KF_FATAL (kfault returns nonzero: only with boot-arg smoke_kfault_fatal=1, the run
 * must end in the host crash dump). */
#define KF_PG 0x4000ull
enum { KF_READ = 0, KF_WRITE = 1, KF_EXEC = 2, KF_REC = 3, KF_REC2 = 4, KF_BLOCK = 5, KF_IRQ = 6, KF_CONC = 8,
       KF_NCONC = 16, KF_FATAL = 31, KF_N = 32 };
static uint8_t *volatile g_kf_va;
static uint64_t g_kf_pa;
static volatile uint64_t g_kf_count, g_kf_bad, g_kf_depth, g_kf_maxdepth, g_kf_irq_seen, g_kf_blocked;
static volatile uint32_t g_kf_last_access, g_kf_last_irq, g_kf_last_pg;
static volatile uint64_t g_kf_last_pc, g_kf_last_addr;
static volatile int g_kf_go, g_kf_cpu1_done, g_kf_arrive;

static int kfault(uint32_t cpu, uint64_t addr, uint32_t access, uint64_t pc)
{
	uint64_t va = (uint64_t)(uintptr_t)g_kf_va;
	if (!va || addr < va || addr >= va + KF_N * KF_PG || cpu != ops->cpu_self() || cs(cpu)->in_irq) {
		g_kf_bad++;
		return 1;
	}
	uint64_t d = __atomic_add_fetch(&g_kf_depth, 1, __ATOMIC_SEQ_CST);
	if (d > g_kf_maxdepth)
		g_kf_maxdepth = d;
	__atomic_fetch_add(&g_kf_count, 1, __ATOMIC_SEQ_CST);
	uint32_t pg = (uint32_t)((addr - va) / KF_PG);
	if (pg < KF_CONC) {
		g_kf_last_pg = pg;
		g_kf_last_access = access;
		g_kf_last_irq = cs(cpu)->irq_enabled;
		g_kf_last_pc = pc;
		g_kf_last_addr = addr;
	}
	int rc = 0;
	if (pg == KF_FATAL) {
		rc = 1;
		goto out;
	}
	if (pg == KF_REC) /* nested kernel fault on another page while handling this one */
		check(*(volatile uint64_t *)(g_kf_va + KF_REC2 * KF_PG + 8) == 0, "nested kfault: fresh page reads 0");
	if (pg == KF_BLOCK) { /* kfault may block */
		uint64_t t = ops->now_ns();
		ops->cpu_idle(cpu, t + 2000000);
		g_kf_blocked = ops->now_ns() - t;
	}
	if (pg == KF_IRQ) { /* irq_enabled was 1 at the fault: IRQs are delivered while kfault runs */
		uint64_t before = g_percpu[cpu].timer_irqs, t = ops->now_ns();
		ops->timer_arm(cpu, t + 1000000);
		while (g_percpu[cpu].timer_irqs == before && ops->now_ns() - t < 2000000000ull)
			smoke_cpu_relax();
		g_kf_irq_seen = g_percpu[cpu].timer_irqs - before;
	}
	uint32_t prot = UM_PROT_READ | UM_PROT_WRITE;
	if (pg == KF_EXEC) {
		uint8_t *alias = (uint8_t *)bi->physmap + (g_kf_pa + pg * KF_PG - bi->phys_base);
		arch_emit_ret42(alias);
		prot = UM_PROT_READ | UM_PROT_EXEC;
	}
	if (ops->kmem_map_phys(g_kf_va + pg * KF_PG, g_kf_pa + pg * KF_PG, KF_PG, prot) != 0)
		rc = 1;
	if (pg == KF_EXEC)
		ops->icache_sync(g_kf_va + pg * KF_PG, 64);
out:
	__atomic_sub_fetch(&g_kf_depth, 1, __ATOMIC_SEQ_CST);
	return rc;
}

/* cpu 0 and cpu 1 meet, then write and read back the same fresh pages at the same time */
static void kf_conc_touch(uint32_t cpu)
{
	__atomic_fetch_add(&g_kf_arrive, 1, __ATOMIC_SEQ_CST);
	uint64_t t = ops->now_ns();
	while (__atomic_load_n(&g_kf_arrive, __ATOMIC_SEQ_CST) < 2 && ops->now_ns() - t < 5000000000ull)
		smoke_cpu_relax();
	for (uint32_t i = 0; i < KF_NCONC; i++) {
		volatile uint64_t *w = (volatile uint64_t *)(g_kf_va + (KF_CONC + i) * KF_PG) + cpu;
		*w = 0xc0c0000000000000ull | ((uint64_t)cpu << 16) | i;
		if (*w != (0xc0c0000000000000ull | ((uint64_t)cpu << 16) | i))
			g_kf_bad++;
	}
}

static int image_has_pc(uint64_t pc) { return pc >= bi->kernel_va && pc < bi->kernel_va + bi->kernel_size; }

static void test_kfault(uint64_t *pa_next)
{
	kprintf("[kfault] P-M6 kernel page-fault upcall (set_kfault_entry)\n");
	g_kf_va = ops->kmem_reserve(KF_N * KF_PG, KF_PG);
	check(g_kf_va != 0, "kmem_reserve for kfault region");
	if (!g_kf_va)
		return;
	g_kf_pa = *pa_next;
	*pa_next += KF_N * KF_PG;
	ops->set_kfault_entry(kfault);
	if (parse_hex_arg("smoke_kfault_fatal") == 1) {
		kprintf("  touching a page kfault refuses: expect the host crash dump\n");
		(void)*(volatile uint64_t *)(g_kf_va + KF_FATAL * KF_PG);
		kprintf("  UNEXPECTED: survived an unresolved kernel fault\n");
		ops->host_exit(3);
	}
	/* read fault, IRQs masked */
	irq_disable(0);
	uint64_t n0 = g_kf_count;
	uint64_t v = *(volatile uint64_t *)(g_kf_va + KF_READ * KF_PG + 0x18);
	irq_enable(0);
	check(v == 0 && g_kf_count == n0 + 1 && g_kf_last_pg == KF_READ, "read fault resolved by kfault, retried");
	check(g_kf_last_access == UM_PROT_READ, "kfault access = READ");
	check(g_kf_last_irq == 0, "kfault leaves irq_enabled = 0 as at the fault");
	check(image_has_pc(g_kf_last_pc) && g_kf_last_addr == (uint64_t)(uintptr_t)(g_kf_va + 0x18), "kfault pc in kernel image, exact addr");
	/* write fault, IRQs enabled; live FP value across the fault */
	volatile double fd = 1.25;
	double f = fd * 3.0;
	*(volatile uint64_t *)(g_kf_va + KF_WRITE * KF_PG + 8) = 0x5151;
	f += fd;
	check(g_kf_last_pg == KF_WRITE && g_kf_last_access == UM_PROT_WRITE, "kfault access = WRITE");
	check(g_kf_last_irq == 1, "kfault leaves irq_enabled = 1 as at the fault");
	check(*(volatile uint64_t *)(g_kf_va + KF_WRITE * KF_PG + 8) == 0x5151 && f == 5.0, "write retried; FP state intact");
	/* instruction fetch */
	int r = smoke_call_code(g_kf_va + KF_EXEC * KF_PG);
	check(r == 42 && g_kf_last_pg == KF_EXEC && g_kf_last_access == UM_PROT_EXEC, "exec fault: access = EXEC, code runs");
	/* nested */
	g_kf_maxdepth = 0;
	*(volatile uint64_t *)(g_kf_va + KF_REC * KF_PG) = 7;
	check(g_kf_maxdepth == 2 && *(volatile uint64_t *)(g_kf_va + KF_REC * KF_PG) == 7, "nested kernel fault inside kfault");
	/* blocking and IRQ delivery inside kfault */
	(void)*(volatile uint64_t *)(g_kf_va + KF_BLOCK * KF_PG);
	check(g_kf_blocked >= 1000000, "kfault may block (cpu_idle)");
	(void)*(volatile uint64_t *)(g_kf_va + KF_IRQ * KF_PG);
	check(g_kf_irq_seen >= 1, "timer IRQ delivered while kfault runs");
	/* two vCPUs faulting on the same fresh pages at once */
	if (bi->ncpus > 1) {
		uint64_t c0 = g_kf_count;
		__atomic_store_n(&g_kf_go, 1, __ATOMIC_SEQ_CST);
		ops->cpu_kick(1, UM_IRQ_IPI);
		kf_conc_touch(0);
		uint64_t t = ops->now_ns();
		while (!__atomic_load_n(&g_kf_cpu1_done, __ATOMIC_SEQ_CST) && ops->now_ns() - t < 10000000000ull) {
			irq_disable(0);
			ops->cpu_idle(0, ops->now_ns() + 1000000);
			irq_enable(0);
		}
		int ok = g_kf_cpu1_done;
		for (uint32_t i = 0; i < KF_NCONC && ok; i++) {
			volatile uint64_t *p = (volatile uint64_t *)(g_kf_va + (KF_CONC + i) * KF_PG);
			ok = p[0] == (0xc0c0000000000000ull | i) && p[1] == (0xc0c0000000000000ull | (1ull << 16) | i);
		}
		uint64_t nf = g_kf_count - c0;
		check(ok && nf >= KF_NCONC && nf <= 2 * KF_NCONC, "concurrent kfaults from two vCPUs");
		kprintf("  concurrent: %llu kfaults for %u pages on 2 vCPUs\n", (unsigned long long)nf, (unsigned)KF_NCONC);
	}
	check(g_kf_bad == 0 && g_kf_depth == 0, "kfault bookkeeping");
	kprintf("  %llu kfaults handled\n", (unsigned long long)g_kf_count);
}

/* ---------------- secondary vCPUs ---------------- */
static volatile int g_cpus_done;

static void secondary(uint32_t cpu, void *arg)
{
	(void)arg;
	struct percpu *pc = &g_percpu[cpu];
	arch_percpu_setup(pc, cpu);
	check(ops->cpu_self() == cpu, "cpu_self on secondary");
	pc->timer_target = 6;
	irq_enable(cpu);
	ops->timer_arm(cpu, ops->now_ns() + 1000000);
	wait_until(cpu, &pc->timer_irqs, 3, 0);  /* spinning in kernel text */
	wait_until(cpu, &pc->timer_irqs, 6, 1);  /* idle (cpu_idle + irq_poll) */
	wait_until(cpu, &pc->ipis, 1, 1);
	check(arch_percpu_ok(pc), "per-cpu base intact on secondary");
	kprintf("  cpu %u: %llu timer irqs, %llu ipi, per-cpu base %s\n", cpu, (unsigned long long)pc->timer_irqs,
	        (unsigned long long)pc->ipis, arch_percpu_ok(pc) && !pc->gs_bad ? "ok" : "BAD");
	__atomic_fetch_add(&g_cpus_done, 1, __ATOMIC_SEQ_CST);
	for (;;) {
		irq_disable(cpu);
		if (!(g_kf_go && cpu == 1 && !g_kf_cpu1_done))
			ops->cpu_idle(cpu, UINT64_MAX);
		irq_enable(cpu);
		if (g_kf_go && cpu == 1 && !g_kf_cpu1_done) {
			kf_conc_touch(cpu);
			__atomic_store_n(&g_kf_cpu1_done, 1, __ATOMIC_SEQ_CST);
		}
	}
}

/* ---------------- context switch tests ---------------- */
static volatile int g_spin_flag, g_spin_flag2;
static volatile long g_spin_result = -1, g_spin2_result = -1;
static volatile int g_pingpong;
static uint32_t g_mx_a, g_mx_b;

static void thread_a(void *arg)
{
	(void)arg;
	/* ping-pong with B: callee-saved registers and FP control state per thread */
	arch_set_fpctl(1);
	for (int i = 0; i < 1000; i++) {
		g_pingpong++;
		smoke_switch(&g_ctx_a, &g_ctx_b);
	}
	g_mx_a = arch_get_fpctl();
	check(smoke_cs_probe(&g_ctx_a, &g_ctx_b) == 0, "callee-saved registers across switch (A)");
	/* preemption: spin with every register holding a pattern until B (run from irq_entry) sets the flag */
	g_current = 1;
	g_preempt_armed = 1;
	g_spin_result = smoke_irq_spin(&g_spin_flag, 0);
	/* hostops v2 preemption: irq_entry returns 1, the host leaves the IRQ through the preempt
	   trampoline, which switches to B with interrupts enabled */
	g_preempt2_armed = 1;
	g_spin2_result = smoke_irq_spin(&g_spin_flag2, SMOKE_PREEMPT_RZ_SKIP);
	g_current = 0;
	smoke_switch(&g_ctx_a, &g_ctx_main);
}

static void thread_b(void *arg)
{
	(void)arg;
	arch_set_fpctl(0);
	for (int i = 0; i < 1000; i++) {
		g_pingpong++;
		smoke_switch(&g_ctx_b, &g_ctx_a);
	}
	g_mx_b = arch_get_fpctl();
	smoke_cs_clobber_and_return(&g_ctx_b, &g_ctx_a);
	/* now resumed from irq_entry on cpu 0 (interrupts masked) */
	g_spin_flag = 1;
	g_preempt_done = 1;
	smoke_switch(&g_ctx_b, &g_ctx_a);
	/* now resumed from smoke_preempt_handler on cpu 0 (interrupts enabled) */
	g_spin_flag2 = 1;
	g_preempt2_done = 1;
	smoke_switch(&g_ctx_b, &g_ctx_a);
	for (;;)
		;
}

static void *kmem_stack(uint64_t *pa_next, uint64_t size)
{
	void *va = ops->kmem_reserve(size, 0x4000);
#if defined(__x86_64__) || defined(__arm64__)
	check((uintptr_t)va >= UM_KWIN_BASE && (uintptr_t)va + size <= UM_KWIN_END, "kmem_reserve inside the kernel window");
#endif
	if (!va || ops->kmem_map_phys(va, *pa_next, size, UM_PROT_READ | UM_PROT_WRITE) != 0)
		return 0;
	*pa_next += size;
	return va;
}

static void test_switch(uint64_t *pa_next)
{
	kprintf("[switch] two kernel threads on kmem stacks\n");
	void *sa = kmem_stack(pa_next, 64 * 1024), *sb = kmem_stack(pa_next, 64 * 1024);
	check(sa && sb, "kmem stacks");
	if (!sa || !sb)
		return;
	smoke_ctx_init(&g_ctx_a, (uint8_t *)sa + 64 * 1024, thread_a, 0);
	smoke_ctx_init(&g_ctx_b, (uint8_t *)sb + 64 * 1024, thread_b, 0);
	g_percpu[0].timer_target = g_percpu[0].timer_irqs + 1000;
	irq_enable(0);
	ops->timer_arm(0, ops->now_ns() + 3000000);
	smoke_switch(&g_ctx_main, &g_ctx_a);
	check(g_pingpong == 2000, "ping-pong count");
	check(g_mx_a == arch_fpctl_value(1) && g_mx_b == arch_fpctl_value(0), "per-thread FP control register");
	check(g_preempt_done && g_percpu[0].preempts == 1, "preempted from irq_entry");
	check(g_spin_result == 0, "all registers + red zone preserved across IRQ + preemption");
	check(g_preempt2_done && g_percpu[0].preempts2 == 1, "preempted via set_preempt_trampoline");
	check(g_preempt_ctx_ok, "preempt trampoline runs with irqs enabled, outside irq");
	check(g_spin2_result == 0, "all registers preserved across preempt trampoline");
	kprintf("  ping-pong %d switches, fpctl A=%x B=%x, preempted from irq: %s, register check: %ld\n", g_pingpong,
	        g_mx_a, g_mx_b, g_preempt_done ? "yes" : "no", g_spin_result);
	kprintf("  preempt trampoline (irq_entry -> 1): %s, register check: %ld\n", g_preempt2_done ? "yes" : "no",
	        g_spin2_result);
	g_percpu[0].timer_target = 0;
	ops->timer_arm(0, UINT64_MAX);
}

/* ---------------- hostops host stacks (B17) ----------------
   A kernel thread on a 1 KiB stack (the stack top is 1 KiB above the bottom of the only mapped page of a
   64 KiB reservation, so anything deeper faults) calls hostops whose host implementations need more stack
   than that (SKAS stub creation, the blocking cpu_idle). The host must run them on its own per-vCPU host
   stack (runtime/hstack.c). XNU_UM_HSTACK=0 turns the thunks off; this test then dies with a host fault. */
static volatile int g_hs_done;
static volatile int64_t g_hs_as_rc;
static volatile uint64_t g_hs_sp;
static void thread_hs(void *arg)
{
	(void)arg;
	g_hs_sp = (uint64_t)(uintptr_t)__builtin_frame_address(0);
	um_as_t as = 0;
	ops->console_write("  [hstack] hostops from a 1 KiB kernel stack\n", 46);
	g_hs_as_rc = ops->as_create ? ops->as_create(&as) : -78;
	if (g_hs_as_rc == 0)
		ops->as_destroy(as);
	irq_disable(0);
	ops->cpu_idle(0, ops->now_ns() + 1000000);
	irq_enable(0);
	g_hs_done = 1;
	smoke_switch(&g_ctx_a, &g_ctx_main);
}

/* ---------------- P-M9: kernel-mode exception upcall (x86_64) ---------------- */
#if defined(__x86_64__)
static volatile uint32_t g_kt_n, g_kt_last_trap, g_kt_refuse, g_kt_nest;
static int ktrap(uint32_t cpu, uint32_t trapno, void *vr)
{
	struct um_uregs *r = vr;
	const uint8_t *ip = (const uint8_t *)(uintptr_t)r->rip;
	(void)cpu;
	g_kt_n++;
	g_kt_last_trap = trapno;
	if (g_kt_nest)
		__asm__ volatile("ud2");                                /* a trap inside ktrap: the host must not come back here */
	if (g_kt_refuse)
		return 1;
	if (trapno == 6 && ip[0] == 0x0f && ip[1] == 0x0b) {            /* ud2 */
		r->rax = 0x55; r->rip += 2; return 0;
	}
	if (trapno == 6 && ip[0] == 0x67 && ip[1] == 0x0f && ip[2] == 0xb9 && ip[3] == 0x40) { /* ud1l d8(%eax),%eax */
		r->rax = 0x100u + ip[4]; r->rip += 5; return 0;
	}
	if (trapno == 3) {                                               /* int3: rip is already past it */
		r->rbx = 0x77; return 0;
	}
	return 1;
}

static void test_ktrap(void)
{
	kprintf("[ktrap] P-M9 kernel exception upcall (set_ktrap_entry)\n");
	ops->set_ktrap_entry(ktrap);
	if (parse_hex_arg("smoke_ktrap_fatal") == 1) {
		kprintf("  ud2 with ktrap refusing: expect the host crash dump\n");
		g_kt_refuse = 1;
		__asm__ volatile("ud2");
		kprintf("  UNEXPECTED: survived a refused kernel trap\n");
		ops->host_exit(3);
	}
	if (parse_hex_arg("smoke_ktrap_nested") == 1) {
		kprintf("  ud2 inside ktrap: expect the host crash dump\n");
		g_kt_nest = 1;
		__asm__ volatile("ud2");
		kprintf("  UNEXPECTED: survived a trap inside ktrap (%u calls)\n", g_kt_n);
		ops->host_exit(3);
	}
	uint64_t a = 0, b = 0, keep = 0x1122334455667788ull, keep_out = 0;
	__asm__ volatile("movq %3, %%r12\n\tud2\n\tmovq %%r12, %2" : "=a"(a), "+b"(b), "=r"(keep_out) : "r"(keep), "a"(0) : "r12", "memory");
	check(a == 0x55 && keep_out == keep, "ud2: ktrap(6) set rax, advanced rip by 2, other registers intact");
	__asm__ volatile(".byte 0x67,0x0f,0xb9,0x40,0x2a" : "=a"(a) : "a"(0) : "memory");
	check(a == 0x12a && g_kt_last_trap == 6, "ud1l 0x2a(%eax),%eax: ktrap(6) decoded the code, rip + 5");
	__asm__ volatile("int3" : "+b"(b) : : "memory");
	check(b == 0x77 && g_kt_last_trap == 3, "int3: ktrap(3), resumed after it");
	kprintf("  %u ktraps handled\n", g_kt_n);
	check(g_kt_n == 3, "three kernel traps delivered");
}
#endif

static void test_hstack(uint64_t *pa_next)
{
	kprintf("[hstack] hostops on a 1 KiB kernel stack\n");
	void *va = ops->kmem_reserve(64 * 1024, 0x4000);
	check(va != 0, "kmem_reserve 64 KiB");
	if (!va)
		return;
	uint8_t *top = (uint8_t *)va + 64 * 1024;
	check(ops->kmem_map_phys(top - 4096, *pa_next, 4096, UM_PROT_READ | UM_PROT_WRITE) == 0, "map the top page");
	*pa_next += 4096;
	uint8_t *stop = top - 4096 + 1024;
	smoke_ctx_init(&g_ctx_a, stop, thread_hs, 0);
	smoke_switch(&g_ctx_main, &g_ctx_a);
	check(g_hs_done, "hostops returned on the 1 KiB stack");
	check(g_hs_sp > (uint64_t)(uintptr_t)top - 4096 && g_hs_sp <= (uint64_t)(uintptr_t)stop, "thread ran on the small stack");
	kprintf("  as_create rc %lld (0 = SKAS stub created and destroyed), cpu_idle 1 ms\n", (long long)g_hs_as_rc);
}

/* ---------------- kmem ---------------- */
static void test_kmem(uint64_t *pa_next)
{
	kprintf("[kmem] reserve/map_phys/protect/unmap/icache_sync\n");
	uint64_t size = 0x10000;
	uint8_t *va = ops->kmem_reserve(1 << 20, 1 << 20);
	check(va && ((uintptr_t)va & ((1 << 20) - 1)) == 0, "kmem_reserve aligned");
	if (!va)
		return;
	check(ops->kmem_map_phys(va, *pa_next, size, UM_PROT_READ | UM_PROT_WRITE) == 0, "kmem_map_phys");
	for (uint64_t i = 0; i < size; i += 8)
		*(volatile uint64_t *)(va + i) = 0xa5a5000000000000ull | i;
	volatile uint64_t *alias = (volatile uint64_t *)((uint8_t *)bi->physmap + (*pa_next - bi->phys_base));
	check(alias[0x100 / 8] == (0xa5a5000000000000ull | 0x100), "physmap alias sees kmem writes");
	alias[0x200 / 8] = 0x1234;
	check(*(volatile uint64_t *)(va + 0x200) == 0x1234, "kmem sees physmap writes");
	check(ops->kmem_protect(va, size, UM_PROT_READ) == 0, "kmem_protect RO");
	check(*(volatile uint64_t *)(va + 0x100) == (0xa5a5000000000000ull | 0x100), "read after protect");
	check(ops->kmem_map_phys(va + 3, *pa_next, size, UM_PROT_READ) < 0, "unaligned map rejected");
	check(ops->kmem_map_phys((void *)0x1000, *pa_next, size, UM_PROT_READ) < 0, "map outside reservations rejected");
	check(ops->kmem_unmap(va, size) == 0, "kmem_unmap");
	/* executable page: write code through RW, flip to RX, icache_sync, call */
	uint8_t *code = va + 0x80000;
	check(ops->kmem_map_phys(code, *pa_next + size, 0x4000, UM_PROT_READ | UM_PROT_WRITE) == 0, "map code page");
	arch_emit_ret42(code);
	check(ops->kmem_protect(code, 0x4000, UM_PROT_READ | UM_PROT_EXEC) == 0, "protect RX");
	ops->icache_sync(code, 64);
	check(smoke_call_code(code) == 42, "execute generated code");
	*pa_next += size + 0x4000;
}

/* ---------------- fixups ---------------- */
static char g_buf[32];
static char *volatile g_bufp = g_buf;                    /* rebase */
static const char *volatile g_msg = "smoke-msg";         /* rebase into __cstring */
static int f_one(int x) { return x + 1; }
static int f_two(int x) { return x * 2; }
static int (*volatile g_fns[2])(int) = { f_one, f_two };  /* arm64e: auth rebases (IA) */
static int (*volatile g_fnp)(int) = f_two;
static int *__ptrauth_data_ptr volatile g_dp = (int *)&g_checks; /* arm64e: DA + address diversity */

#ifndef SMOKE_NO_IMPORTS
extern uint64_t um_host_test_value;                   /* flat lookup (-U) */
extern int64_t um_host_test_add(int64_t, int64_t);    /* two-level bind via libumhost.dylib */
extern int um_missing_weak __attribute__((weak_import));
static uint64_t *volatile g_hostval = &um_host_test_value;     /* bind */
static int64_t (*volatile g_hostadd)(int64_t, int64_t) = um_host_test_add; /* (auth) bind */
#endif

int smoke_kernel_data = 4242;                         /* used by the kext */
int smoke_kernel_service(int x) { return x * 10; }

static void test_fixups(void)
{
	kprintf("[fixups] rebases, auth pointers, binds, C++ vtables\n");
	check(g_bufp == g_buf, "data pointer rebase");
	check(g_msg[0] == 's' && g_msg[5] == '-', "cstring pointer rebase");
	check(g_fns[0](1) == 2 && g_fns[1](5) == 10, "function pointer table");
	check(g_fnp(21) == 42, "function pointer");
	check(g_dp == (int *)&g_checks, "signed data pointer (address-diversified)");
#ifndef SMOKE_NO_IMPORTS
	check(*g_hostval == 0x5555aaaa1234ull && &um_host_test_value == g_hostval, "bind to host data symbol");
	check(um_host_test_add(2, 3) == 1005, "call host function through stub");
	check(g_hostadd(10, 20) == 1030, "bound function pointer");
	check(&um_missing_weak == 0, "missing weak import is NULL");
#endif
	int v = smoke_cxx_test();
	check(v == 0, "C++ vtables (static + constructed objects)");
}

/* ---------------- kext ---------------- */
struct mh64 { uint32_t magic, cputype, cpusubtype, filetype, ncmds, sizeofcmds, flags, reserved; };
struct lc { uint32_t cmd, cmdsize; };
struct seg64 { uint32_t cmd, cmdsize; char segname[16]; uint64_t vmaddr, vmsize, fileoff, filesize; uint32_t maxprot, initprot, nsects, flags; };
struct symtab { uint32_t cmd, cmdsize, symoff, nsyms, stroff, strsize; };
struct nl64 { uint32_t n_strx; uint8_t n_type, n_sect; uint16_t n_desc; uint64_t n_value; };

static uint64_t macho_find_symbol(const struct mh64 *mh, const char *name)
{
	const uint8_t *p = (const uint8_t *)(mh + 1);
	const struct seg64 *text = 0, *le = 0;
	const struct symtab *st = 0;
	for (uint32_t i = 0; i < mh->ncmds; i++) {
		const struct lc *c = (const struct lc *)p;
		if (c->cmd == 0x19) {
			const struct seg64 *s = (const struct seg64 *)p;
			if (!kstrncmp(s->segname, "__TEXT", 16)) text = s;
			if (!kstrncmp(s->segname, "__LINKEDIT", 16)) le = s;
		} else if (c->cmd == 0x2) {
			st = (const struct symtab *)p;
		}
		p += c->cmdsize;
	}
	if (!text || !le || !st)
		return 0;
	uint64_t slide = (uint64_t)(uintptr_t)mh - text->vmaddr;
	const uint8_t *lebase = (const uint8_t *)(uintptr_t)(le->vmaddr + slide);
	const struct nl64 *sy = (const struct nl64 *)(lebase + (st->symoff - le->fileoff));
	const char *str = (const char *)(lebase + (st->stroff - le->fileoff));
	for (uint32_t i = 0; i < st->nsyms; i++)
		if ((sy[i].n_type & 0x0e) == 0x0e && !kstrncmp(str + sy[i].n_strx, name, kstrlen(name) + 1))
			return sy[i].n_value + slide;
	return 0;
}

static void test_kext(void)
{
	uint64_t mh = 0, fn = 0;
	check(!bi->nkexts || !has_arg("um_kext0") || bi->kext_mh[0] == parse_hex_arg("um_kext0"),
	      "boot_info.kext_mh[0] == um_kext0 boot-arg (when the debug copy is passed)");
	for (uint32_t i = 0; i < bi->nkexts && i < 16 && !fn; i++) {
		mh = bi->kext_mh[i];
		fn = mh ? macho_find_symbol((const struct mh64 *)(uintptr_t)mh, "_smoke_kext_main") : 0;
	}
	if (!bi->nkexts) {
		kprintf("[kext] none loaded (pass --kext smoke-kext.kext)\n");
		return;
	}
	kprintf("[kext] kext mach header at %p\n", (void *)(uintptr_t)mh);
	check(fn != 0, "kext symbol lookup");
	if (!fn)
		return;
	int (*kmain)(const struct um_hostops *) = (int (*)(const struct um_hostops *))smoke_sign_fn((void *)(uintptr_t)fn);
	int r = kmain(ops);
	kprintf("  smoke_kext_main() = %d\n", r);
	check(r == 4242 + 50 + 70 + 4 + 1, "kext relocations against kernel symbols");
}

/* PROPOSALS.md P-K1: the host's table of linked kexts (mirrors host/loader/kext.h) */
struct kinfo_hdr { uint32_t magic, version, count, entry_size; uint64_t prelink_xml, prelink_len; };
struct kinfo {
	uint64_t mh, size, kmod_info, start, stop, bundle_id, version, plist, plist_len, deps;
	uint32_t ndeps, nunresolved, flags, reserved;
};
int smoke_kext_nstarted(void);
const char *smoke_kext_started_name(int i);

static int kstreq(const char *a, const char *b) { return !kstrncmp(a, b, kstrlen(b) + 1); }
static int kcontains(const char *h, uint64_t n, const char *w)
{
	uint64_t l = kstrlen(w);
	for (uint64_t i = 0; i + l <= n; i++)
		if (!kstrncmp(h + i, w, l)) return 1;
	return 0;
}

static void test_kext_info(void)
{
	uint64_t a = parse_hex_arg("um_kext_info");
	if (!a) {
		kprintf("[kext-info] no um_kext_info table\n");
		return;
	}
	const struct kinfo_hdr *h = (const struct kinfo_hdr *)(uintptr_t)a;
	kprintf("[kext-info] P-K1 table at %p: %u entries, prelink XML %llu bytes\n", (void *)h, h->count,
	        (unsigned long long)h->prelink_len);
	check(h->magic == 0x314b4d55u && h->version == 1 && h->entry_size == sizeof(struct kinfo), "P-K1 header");
	if (h->magic != 0x314b4d55u || h->entry_size != sizeof(struct kinfo))
		return;
	const struct kinfo *e = (const struct kinfo *)(h + 1);
	int lib = -1, child = -1;
	for (uint32_t i = 0; i < h->count; i++) {
		const char *id = (const char *)(uintptr_t)e[i].bundle_id;
		kprintf("  [%u] %s mh %p kmod_info %p start %p deps %u unresolved %u flags %u\n", i, id,
		        (void *)(uintptr_t)e[i].mh, (void *)(uintptr_t)e[i].kmod_info, (void *)(uintptr_t)e[i].start,
		        e[i].ndeps, e[i].nunresolved, e[i].flags);
		if (kstreq(id, "org.xnu-um.smoke.lib")) lib = (int)i;
		if (kstreq(id, "org.xnu-um.smoke.child")) child = (int)i;
	}
	if (lib < 0 && child < 0) {
		kprintf("  (no C++ smoke kexts; pass --kext-dir kexts --kext org.xnu-um.smoke.child)\n");
		return;
	}
	check(lib >= 0 && child > lib, "dependency (lib) is ordered before its client (child)");
	if (lib < 0 || child < 0)
		return;
	const struct kinfo *L = &e[lib], *C = &e[child];
	const uint32_t *cd = (const uint32_t *)(uintptr_t)C->deps;
	check(C->ndeps == 1 && cd[0] == (uint32_t)lib, "child deps[] names the lib entry");
	check(L->nunresolved == 0 && C->nunresolved == 1, "unresolved imports: lib 0, child 1 (_smoke_missing_fn)");
	check(C->kmod_info && C->start && L->start, "kmod_info and start routines found");
	const char *pl = (const char *)(uintptr_t)C->plist;
	check(pl && kcontains(pl, C->plist_len, "_PrelinkExecutableLoadAddr") &&
	      kcontains(pl, C->plist_len, "IOKitPersonalities"), "per-kext plist carries Info.plist + _Prelink* keys");
	const char *x = (const char *)(uintptr_t)h->prelink_xml;
	check(x && kcontains(x, h->prelink_len, "_PrelinkInfoDictionary") && kcontains(x, h->prelink_len, "org.xnu-um.smoke.child"),
	      "prelink XML lists the kexts");
	/* what OSKext does after loading: kmod start, dependencies first */
	for (uint32_t i = 0; i < h->count; i++) {
		if (!e[i].start || e[i].flags)
			continue;
		int (*st)(void *, void *) = (int (*)(void *, void *))smoke_sign_fn((void *)(uintptr_t)e[i].start);
		int r = st((void *)(uintptr_t)e[i].kmod_info, 0);
		check(r == 0, "kmod start returns KERN_SUCCESS");
	}
	check(smoke_kext_nstarted() == 2 && kstreq(smoke_kext_started_name(0), "org.xnu-um.smoke.lib") &&
	      kstreq(smoke_kext_started_name(1), "org.xnu-um.smoke.child"), "kmod start order lib, child");
}

/* ---------------- entry ---------------- */
void um_kernel_entry(const struct um_hostops *o, const struct um_boot_info *b)
{
	ops = o;
	bi = b;
	kprintf("kernel-smoke: hello from the %s kernel image (hostops v%u size %u, boot v%u)\n", SMOKE_ARCH_NAME,
	        o->version, o->size, b->version);
	if (o->version != UM_HOSTOPS_VERSION || o->size != sizeof(struct um_hostops) || b->version != UM_HOSTOPS_VERSION)
		o->host_abort("hostops version/size mismatch");
	kprintf("  %u vCPUs, RAM %llu MiB at pa %p mapped at %p, host page %llu\n", b->ncpus,
	        (unsigned long long)(b->phys_size >> 20), (void *)(uintptr_t)b->phys_base, b->physmap,
	        (unsigned long long)b->host_page_size);
	kprintf("  boot-args: %s\n", b->boot_args);
	uint64_t t0 = o->now_ns(), w = o->wall_ns();
	check(w > 1700000000ull * 1000000000ull, "wall clock plausible");
	check(o->cpu_self() == 0, "boot cpu is vCPU 0");
	/* v3: placement facts in um_boot_info; the um_* boot-args are a debug copy */
	uint64_t pa_next = b->phys_free;
	check(pa_next >= b->phys_base && pa_next < b->phys_avail_end && b->phys_avail_end <= b->phys_base + b->phys_size,
	      "boot_info phys_free / phys_avail_end");
	check(b->kernel_va == (uint64_t)(uintptr_t)smoke_image_base() && b->kernel_mh == b->kernel_va, "boot_info kernel_va/mh");
	check(b->kernel_pa >= b->phys_base && b->kernel_pa + b->kernel_size <= b->phys_free, "boot_info kernel_pa/size");
	check(!has_arg("um_kernel_va") ||
	      (parse_hex_arg("um_kernel_va") == b->kernel_va && parse_hex_arg("um_phys_free") == b->phys_free &&
	       parse_hex_arg("um_kernel_slide") == b->kernel_slide && parse_hex_arg("um_phys_avail_end") == b->phys_avail_end),
	      "boot-args debug copy (when passed) matches boot_info");
#if defined(__x86_64__) || defined(__arm64__)
	check((uintptr_t)smoke_image_base() >= UM_KIMAGE_BASE && (uintptr_t)smoke_image_base() < UM_KWIN_END,
	      "image inside the kernel window, above the kext basement");
	if (b->kernel_slide == 0)
		kprintf("  image mapped at its link address %p (slide 0)\n", smoke_image_base());
	{
		/* P-M5: like pmap_bootstrap, the first reservation takes the whole kext basement
		   [UM_KWIN_BASE, UM_KIMAGE_BASE) (kmem_reserve is first-fit from UM_KWIN_BASE) */
		void *bm = ops->kmem_reserve(UM_KIMAGE_BASE - UM_KWIN_BASE, 0x4000);
		check(bm == (void *)(uintptr_t)UM_KWIN_BASE, "first kmem_reserve takes the kext basement at UM_KWIN_BASE");
		kprintf("  kext basement reserved at %p\n", bm);
	}
#endif
	arch_percpu_setup(&g_percpu[0], 0);

	test_fixups();
	test_kmem(&pa_next);

	kprintf("[irq] timers on every vCPU, IPIs, irq masking\n");
	o->set_irq_entry(irq_entry);
	o->set_preempt_trampoline(smoke_preempt_tramp);
	/* masked: a kicked IPI stays pending until irq_enable() -> irq_poll */
	irq_disable(0);
	o->cpu_kick(0, UM_IRQ_IPI);
	for (volatile int i = 0; i < 100000; i++)
		;
	check(g_percpu[0].ipis == 0 && (cs(0)->pending & (1ull << UM_IRQ_IPI)), "masked IPI stays pending");
	irq_enable(0);
	check(g_percpu[0].ipis == 1 && !cs(0)->pending, "irq_poll delivers on unmask");
	g_percpu[0].ipis = 0;
	g_percpu[0].timer_target = 5;
	o->timer_arm(0, o->now_ns() + 1000000);
	wait_until(0, &g_percpu[0].timer_irqs, 3, 0);
	wait_until(0, &g_percpu[0].timer_irqs, 5, 1);
	kprintf("  cpu 0: %llu timer irqs\n", (unsigned long long)g_percpu[0].timer_irqs);
	for (uint32_t c = 1; c < b->ncpus; c++)
		check(o->cpu_start(c, secondary, 0) == 0, "cpu_start");
	check(o->cpu_start(0, secondary, 0) < 0, "cpu_start(0) rejected");
	/* wait for secondaries' timers, then IPI each and expect a reply */
	for (uint32_t c = 1; c < b->ncpus; c++)
		wait_until(0, &g_percpu[c].timer_irqs, 6, 1);
	for (uint32_t c = 1; c < b->ncpus; c++)
		o->cpu_kick(c, UM_IRQ_IPI);
	wait_until(0, &g_ipi_replies, b->ncpus - 1, 1);
	if (b->ncpus > 1)
		wait_until(0, &g_percpu[0].ipis, 1, 1);
	uint64_t td = o->now_ns();
	while (g_cpus_done != (int)b->ncpus - 1 && o->now_ns() - td < 20000000000ull) {
		irq_disable(0);
		o->cpu_idle(0, o->now_ns() + 10000000);
		irq_enable(0);
	}
	check(g_cpus_done == (int)b->ncpus - 1, "all secondaries done");
	kprintf("  IPI replies to cpu 0: %llu/%u (delivered in %llu coalesced batch(es))\n",
	        (unsigned long long)g_ipi_replies, b->ncpus - 1, (unsigned long long)g_percpu[0].ipis);

	test_kfault(&pa_next);
	test_switch(&pa_next);
	if (parse_hex_arg("smoke_no_hstack") != 1)            /* 1: for XNU_UM_HSTACK=0, where test_hstack must die */
		test_hstack(&pa_next);
#if defined(__x86_64__)
	test_ktrap();
#endif
	test_kext();
	test_kext_info();

	check(arch_percpu_ok(&g_percpu[0]) && !g_percpu[0].gs_bad, "per-cpu base intact on cpu 0");
	check(!g_irq_nested_bad, "irq_entry always called masked with in_irq set");
	uint64_t t1 = o->now_ns();
	check(t1 > t0, "monotonic clock advances");
	kprintf("kernel-smoke: %s (%d checks, %d failures, %llu ms)\n", g_fails ? "FAIL" : "PASS", g_checks, g_fails,
	        (unsigned long long)((t1 - t0) / 1000000));
	o->host_exit(g_fails ? 1 : 0);
}
