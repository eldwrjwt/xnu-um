/*
 * xnu-um host runtime, arm64 arch layer: IRQ context redirection via a frame on the interrupted
 * kernel stack, IRQ return through a second signal (arm64 has no scratch-free "return to arbitrary
 * pc with all registers restored" instruction), register dumps.
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#define _GNU_SOURCE
#include "runtime_int.h"
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/syscall.h>
#include <sys/ucontext.h>
#include <unistd.h>

#define FPSIMD_MAGIC_ 0x46508001u
#define SVE_MAGIC_ 0x53564501u
#define FRAME_MAGIC 0x554d495251465231ull /* "UMIRQFR1" */

struct a64_ctx { uint32_t magic, size; };
struct a64_fpsimd { struct a64_ctx head; uint32_t fpsr, fpcr; __uint128_t vregs[32]; };

struct a64_frame {
	uint64_t magic;
	uint64_t x[31];
	uint64_t sp, pc, pstate;
	uint32_t fpsr, fpcr, has_fp, pad;
	__uint128_t v[32];
} __attribute__((aligned(16)));

extern void um_irq_tramp(void);
extern void um_kfault_tramp(void);
#define ESR_MAGIC_ 0x45535201u
struct a64_esr { struct a64_ctx head; uint64_t esr; };

void um_arch_init(void) {}

uint64_t um_arch_uc_pc(void *uc) { return ((ucontext_t *)uc)->uc_mcontext.pc; }
uint64_t um_arch_uc_sp(void *uc) { return ((ucontext_t *)uc)->uc_mcontext.sp; }

/* sve_context (asm/sigcontext.h): header, vl, flags; Z0..Z31 follow at offset 16 when present */
struct a64_sve { struct a64_ctx head; uint16_t vl, flags, res[2]; };

static void *find_rec(ucontext_t *uc, uint32_t magic)
{
	uint8_t *p = (uint8_t *)uc->uc_mcontext.__reserved, *end = p + sizeof(uc->uc_mcontext.__reserved);
	while (p + sizeof(struct a64_ctx) <= end) {
		struct a64_ctx *h = (struct a64_ctx *)p;
		if (h->magic == 0 || h->size == 0)
			return NULL;
		if (h->magic == magic)
			return p;
		/* EXTRA_MAGIC records (moved-out large contexts) are not followed: fpsimd is always inline */
		p += h->size;
	}
	return NULL;
}

static struct a64_fpsimd *find_fpsimd(ucontext_t *uc) { return find_rec(uc, FPSIMD_MAGIC_); }

/* If the signal frame carries SVE register data (always under qemu-aarch64 -cpu max, and on Linux
 * when the thread has live SVE state), sigreturn restores the vector registers from the Z records
 * and ignores fpsimd.  The kernel only uses the 128-bit V view, so write V into the low 128 bits
 * of each Z register and zero the rest (exactly what a V-register write does architecturally). */
static void sve_set_v(ucontext_t *uc, const __uint128_t *v)
{
	struct a64_sve *s = find_rec(uc, SVE_MAGIC_);
	if (!s || s->vl == 0 || s->head.size <= sizeof(*s))
		return;
	uint32_t vl = s->vl;
	if ((uint64_t)16 + 32ull * vl > s->head.size)
		return;
	uint8_t *z = (uint8_t *)s + 16;
	for (int i = 0; i < 32; i++) {
		memset(z + (size_t)i * vl, 0, vl);
		memcpy(z + (size_t)i * vl, &v[i], 16);
	}
}

void um_arch_redirect_irq(void *vuc)
{
	ucontext_t *uc = vuc;
	mcontext_t *m = &uc->uc_mcontext;
	/* Darwin arm64 has a 128-byte red zone below sp: skip it */
	uint64_t fa = (m->sp - 128 - sizeof(struct a64_frame)) & ~15ull;
	struct a64_frame *f = (struct a64_frame *)fa;
	f->magic = FRAME_MAGIC;
	memcpy(f->x, m->regs, sizeof(f->x));
	f->sp = m->sp;
	f->pc = m->pc;
	f->pstate = m->pstate;
	struct a64_fpsimd *fp = find_fpsimd(uc);
	f->has_fp = fp != NULL;
	if (fp) {
		f->fpsr = fp->fpsr;
		f->fpcr = fp->fpcr;
		memcpy(f->v, fp->vregs, sizeof(f->v));
	}
	m->sp = fa;
	m->pc = (uint64_t)(uintptr_t)um_irq_tramp;
	m->pstate &= ~(3ull << 10); /* BTYPE */
}

/* called by the trampoline: x0..x2 for tgkill(pid, tid, UM_SIG_IRET) */
void um_a64_iret_args(uint64_t *a)
{
	a[0] = (uint64_t)getpid();
	a[1] = (uint64_t)syscall(SYS_gettid);
	a[2] = (uint64_t)um_sig_iret();
}

int um_arch_iret(void *vuc)
{
	ucontext_t *uc = vuc;
	mcontext_t *m = &uc->uc_mcontext;
	struct a64_frame *f = (struct a64_frame *)(uintptr_t)m->regs[19];
	if (!f || f->magic != FRAME_MAGIC)
		return -1;
	f->magic = 0;
	memcpy(m->regs, f->x, sizeof(f->x));
	m->sp = f->sp;
	m->pc = f->pc;
	m->pstate = f->pstate;
	struct a64_fpsimd *fp = find_fpsimd(uc);
	if (fp && f->has_fp) {
		fp->fpsr = f->fpsr;
		fp->fpcr = f->fpcr;
		memcpy(fp->vregs, f->v, sizeof(f->v));
		sve_set_v(uc, f->v);
	}
	return 0;
}

int64_t um_arch_set_cpu_base(uint64_t base)
{
	(void)base; /* TPIDR_EL0 is the host's TLS pointer on arm64: never handed to the kernel */
	return -UM_DARWIN_ENOSYS;
}

/* the kfault frame (struct a64_frame, x3 in um_kfault_tramp) <-> the general-register part of um_uregs.
   UM_SIG_IRET resumes from the frame, so x0..x30, sp, pc and NZCV all go back; the rest of pstate stays.
   tpidrro_el0 / tpidr_el0 are Darwin user registers: 0 here, not written back. */
void um_arch_kfault_to_uregs(const uint64_t *save, struct um_uregs *r)
{
	const struct a64_frame *f = (const struct a64_frame *)(const void *)save;
	memcpy(r->x, f->x, sizeof(r->x));
	r->fp = f->x[29];
	r->lr = f->x[30];
	r->sp = f->sp;
	r->pc = f->pc;
	r->cpsr = (uint32_t)f->pstate;
}

int um_arch_kfault_from_uregs(uint64_t *save, const struct um_uregs *r)
{
	struct a64_frame *f = (struct a64_frame *)(void *)save;
	memcpy(f->x, r->x, sizeof(r->x));
	f->x[29] = r->fp;
	f->x[30] = r->lr;
	f->sp = r->sp;
	f->pc = r->pc;
	f->pstate = (f->pstate & ~0xf0000000ull) | (r->cpsr & 0xf0000000u);
	return 0;
}

void um_arch_dump(void *vuc)
{
	ucontext_t *uc = vuc;
	mcontext_t *m = &uc->uc_mcontext;
	char buf[1536];
	int n = 0;
	for (int i = 0; i < 31; i++)
		n += snprintf(buf + n, sizeof(buf) - (size_t)n, "  x%-2d %016llx%s", i, (unsigned long long)m->regs[i],
		              (i % 4 == 3) ? "\n" : "");
	n += snprintf(buf + n, sizeof(buf) - (size_t)n, "\n   sp %016llx   pc %016llx  pstate %016llx  far %016llx\n",
	              (unsigned long long)m->sp, (unsigned long long)m->pc, (unsigned long long)m->pstate,
	              (unsigned long long)m->fault_address);
	write(2, buf, (size_t)n);
}

/* P-M6: same frame as an IRQ (written with process_vm_writev so an unmapped kernel stack falls back
   to the crash dump), x0..x2 = (addr, access, pc) for um_kfault_dispatch; return through UM_SIG_IRET. */
int um_arch_redirect_kfault(void *vuc, uint64_t addr, uint32_t access, uint64_t pc)
{
	ucontext_t *uc = vuc;
	mcontext_t *m = &uc->uc_mcontext;
	uint64_t fa = (m->sp - 128 - sizeof(struct a64_frame)) & ~15ull;
	static __thread struct a64_frame f; /* the fault handler may nest (SA_NODEFER), but only after this returns */
	memset(&f, 0, sizeof(f));
	f.magic = FRAME_MAGIC;
	memcpy(f.x, m->regs, sizeof(f.x));
	f.sp = m->sp;
	f.pc = m->pc;
	f.pstate = m->pstate;
	struct a64_fpsimd *fp = find_fpsimd(uc);
	f.has_fp = fp != NULL;
	if (fp) {
		f.fpsr = fp->fpsr;
		f.fpcr = fp->fpcr;
		memcpy(f.v, fp->vregs, sizeof(f.v));
	}
	if (um_safe_write(fa, &f, sizeof(f)))
		return -1;
	m->regs[0] = addr;
	m->regs[1] = access;
	m->regs[2] = pc;
	m->sp = fa;
	m->pc = (uint64_t)(uintptr_t)um_kfault_tramp;
	m->pstate &= ~(3ull << 10); /* BTYPE */
	return 0;
}

/* No esr_context in the signal frame (qemu-user omits it; Linux provides it for data/instruction aborts):
   EXEC if the fault is at pc, else decode the faulting load/store (Arm ARM C4.1.66 load/store group). */
static uint32_t access_from_insn(void *vuc, void *vsi)
{
	mcontext_t *m = &((ucontext_t *)vuc)->uc_mcontext;
	uint64_t addr = (uint64_t)(uintptr_t)((siginfo_t *)vsi)->si_addr;
	if ((addr & ~3ull) == (m->pc & ~3ull))
		return UM_PROT_EXEC;
	uint32_t insn = *(const uint32_t *)(uintptr_t)m->pc; /* kernel text that just executed: readable */
	if ((insn & 0x0a000000u) != 0x08000000u)
		return UM_PROT_READ;            /* not a load/store */
	uint32_t op = (insn >> 27) & 7;     /* bits 29..27 */
	if (op == 5)                        /* load/store pair: L = bit 22 */
		return (insn & (1u << 22)) ? UM_PROT_READ : UM_PROT_WRITE;
	if (op == 7) {                      /* load/store register */
		if ((insn & (1u << 24)) == 0 && (insn & (1u << 21)) && ((insn >> 10) & 3) == 0)
			return UM_PROT_WRITE;           /* atomic memory operation (LDADD, SWP, ...): read-modify-write */
		return ((insn >> 22) & 3) == 0 ? UM_PROT_WRITE : UM_PROT_READ;
	}
	if (op == 1 && ((insn >> 24) & 1) == 0) /* exclusive / ordered / CAS */
		return ((insn & (1u << 21)) || !(insn & (1u << 22))) ? UM_PROT_WRITE : UM_PROT_READ;
	return UM_PROT_READ;                /* literal loads, SIMD structure loads (stores: bit 22 = 0) */
}

/* ESR_EL1 from the signal frame: EC 0x20/0x21 instruction abort -> EXEC; data abort WnR (bit 6) -> WRITE */
uint32_t um_arch_fault_access(void *vuc, void *si)
{
	(void)si;
	struct a64_esr *e = find_rec(vuc, ESR_MAGIC_);
	if (!e)
		return access_from_insn(vuc, si);
	uint32_t ec = (uint32_t)(e->esr >> 26) & 0x3f;
	if (ec == 0x20 || ec == 0x21)
		return UM_PROT_EXEC;
	if ((ec == 0x24 || ec == 0x25) && (e->esr & (1u << 6)))
		return UM_PROT_WRITE;
	return UM_PROT_READ;
}

/* P-M9 (v5) is specified for x86_64 vectors; on arm64 the brk/udf path stays the crash dump for now. */
int um_arch_redirect_ktrap(void *vuc, uint32_t trapno) { (void)vuc; (void)trapno; return -1; }
void um_arch_ktrap_to_uregs(const uint64_t *save, struct um_uregs *r) { (void)save; (void)r; }
void um_arch_ktrap_from_uregs(uint64_t *save, const struct um_uregs *r) { (void)save; (void)r; }
uint64_t um_arch_ktrap_pc(const uint64_t *save, uint32_t trapno) { (void)trapno; return save ? save[0] : 0; }
void um_arch_ktrap_refault(uint64_t *save, uint32_t trapno) { (void)save; (void)trapno; }
