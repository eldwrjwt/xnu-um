/*
 * Host unit test for x86_64/devices/um_mmio_dec.h (the device-register window decoder).
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 *
 * The decoder itself is tested on any host (the view, ModRM order). On an x86_64 host the glue to struct um_uregs
 * is tested too: the register-order table by name, and that a finish writes only the destination and rip.
 * Encodings were hand-assembled from the SDM's tables and cross-checked against GNU as listings.
 */
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include "um_mmio_dec.h"

static int failures, checks;

#define CHECK(cond, ...) do { checks++; if (!(cond)) { failures++; printf("FAIL %s:%d: ", __FILE__, __LINE__); \
	printf(__VA_ARGS__); printf("\n"); } } while (0)

static struct um_x86_mview
view(void)
{
	struct um_x86_mview v;

	for (uint32_t n = 0; n < 16; n++) {
		v.r[n] = 0x1111000000000000ull * (n + 1) + 0x1000ull * (n + 1) + n;     /* distinct, upper half set */
	}
	v.rip = 0xffffff8000123400ull;
	return v;
}

struct acc {
	const char *name;
	uint8_t code[UM_MMIO_INSN_MAX];
	uint32_t n;
	uint64_t addr;          /* filled by the case from the view */
	uint32_t size, write, dest, length;
	uint64_t value;         /* store */
};

static void
accept(const char *name, const uint8_t *code, uint32_t n, uint64_t addr, uint32_t size, uint32_t write,
    uint32_t dest, uint64_t value)
{
	const struct um_x86_mview v = view();
	struct um_mmio_op op;
	int r = um_x86_mmio_decode(code, n, &v, &op);

	CHECK(r == 0, "%s: decode %d (%s)", name, r, um_mmio_dec_why(r));
	if (r != 0) {
		return;
	}
	CHECK(op.addr == addr, "%s: addr 0x%llx want 0x%llx", name, (unsigned long long)op.addr, (unsigned long long)addr);
	CHECK(op.size == size, "%s: size %u want %u", name, op.size, size);
	CHECK(op.write == write, "%s: write %u want %u", name, op.write, write);
	CHECK(op.length == n, "%s: length %u want %u", name, op.length, n);
	if (write) {
		CHECK(op.value == value, "%s: value 0x%llx want 0x%llx", name, (unsigned long long)op.value,
		    (unsigned long long)value);
	} else {
		CHECK(op.dest == dest, "%s: dest %u want %u", name, op.dest, dest);
	}
	/* the same bytes with more readable bytes after them decode the same (length does not depend on n) */
	uint8_t more[UM_MMIO_INSN_MAX];
	memset(more, 0xcc, sizeof(more));
	memcpy(more, code, n);
	struct um_mmio_op op2;
	r = um_x86_mmio_decode(more, sizeof(more), &v, &op2);
	CHECK(r == 0 && op2.length == n && op2.addr == op.addr, "%s: with trailing bytes", name);
	/* one byte short of the instruction: SHORT, never a decode */
	r = um_x86_mmio_decode(code, n - 1, &v, &op2);
	CHECK(r == UM_MMIO_DEC_SHORT, "%s: n-1 gives %d", name, r);
}

static void
refuse(const char *name, const uint8_t *code, uint32_t n, int want)
{
	const struct um_x86_mview v = view();
	struct um_mmio_op op;
	int r = um_x86_mmio_decode(code, n, &v, &op);

	CHECK(r == want, "%s: decode %d want %d", name, r, want);
}

#define B(...) (const uint8_t[]){ __VA_ARGS__ }, sizeof((const uint8_t[]){ __VA_ARGS__ })

static void
test_accepts(void)
{
	const struct um_x86_mview v = view();
	const uint64_t *r = v.r, rip = v.rip;

	/* plain base forms, 32 and 64 bit */
	accept("mov eax,[rdi]",         B(0x8b, 0x07), r[7], 4, 0, 0, 0);
	accept("mov rax,[rdi+0x10]",    B(0x48, 0x8b, 0x47, 0x10), r[7] + 0x10, 8, 0, 0, 0);
	accept("mov edx,[rbx-0x80]",    B(0x8b, 0x53, 0x80), r[3] - 0x80, 4, 0, 2, 0);
	accept("mov eax,[rdi+0x100]",   B(0x8b, 0x87, 0x00, 0x01, 0x00, 0x00), r[7] + 0x100, 4, 0, 0, 0);
	accept("mov eax,[rdi-0x1000]",  B(0x8b, 0x87, 0x00, 0xf0, 0xff, 0xff), r[7] - 0x1000, 4, 0, 0, 0);
	accept("mov [rdi+8],esi",       B(0x89, 0x77, 0x08), r[7] + 8, 4, 1, 0, r[6] & 0xffffffffull);
	accept("mov [rdi-8],r8",        B(0x4c, 0x89, 0x47, 0xf8), r[7] - 8, 8, 1, 0, r[8]);
	accept("mov [rdi+8],r15",       B(0x4c, 0x89, 0x7f, 0x08), r[7] + 8, 8, 1, 0, r[15]);
	accept("mov [r9],r10d",         B(0x45, 0x89, 0x11), r[9], 4, 1, 0, r[10] & 0xffffffffull);
	accept("mov r15,[r15]",         B(0x4d, 0x8b, 0x3f), r[15], 8, 0, 15, 0);
	accept("mov r11d,[r14+4]",      B(0x45, 0x8b, 0x5e, 0x04), r[14] + 4, 4, 0, 11, 0);
	/* C7 /0 */
	accept("mov dword [rdi+0x20],0x12345678", B(0xc7, 0x47, 0x20, 0x78, 0x56, 0x34, 0x12), r[7] + 0x20, 4, 1, 0,
	    0x12345678ull);
	accept("mov dword [rdi],0x80000000", B(0xc7, 0x07, 0x00, 0x00, 0x00, 0x80), r[7], 4, 1, 0, 0x80000000ull);
	accept("mov qword [rdi],-1",    B(0x48, 0xc7, 0x07, 0xff, 0xff, 0xff, 0xff), r[7], 8, 1, 0, ~0ull);
	accept("mov qword [rdi],0x80000000 (sign-extended)", B(0x48, 0xc7, 0x07, 0x00, 0x00, 0x00, 0x80), r[7], 8, 1, 0,
	    0xffffffff80000000ull);
	accept("mov qword [rdi],0x7fffffff", B(0x48, 0xc7, 0x07, 0xff, 0xff, 0xff, 0x7f), r[7], 8, 1, 0, 0x7fffffffull);
	accept("mov dword [r12+0x10],5", B(0x41, 0xc7, 0x44, 0x24, 0x10, 0x05, 0x00, 0x00, 0x00), r[12] + 0x10, 4, 1, 0, 5);
	/* movzx */
	accept("movzx eax,byte [rsi+3]",  B(0x0f, 0xb6, 0x46, 0x03), r[6] + 3, 1, 0, 0, 0);
	accept("movzx ecx,word [rsi+2]",  B(0x0f, 0xb7, 0x4e, 0x02), r[6] + 2, 2, 0, 1, 0);
	accept("movzx r8d,word [rsi+2]",  B(0x44, 0x0f, 0xb7, 0x46, 0x02), r[6] + 2, 2, 0, 8, 0);
	accept("movzx rax,byte [rdi]",    B(0x48, 0x0f, 0xb6, 0x07), r[7], 1, 0, 0, 0);
	/* rsp as base: the interrupted rsp */
	accept("mov eax,[rsp+8]",       B(0x8b, 0x44, 0x24, 0x08), r[4] + 8, 4, 0, 0, 0);
	accept("mov eax,[rsp]",         B(0x8b, 0x04, 0x24), r[4], 4, 0, 0, 0);
	accept("mov [rsp+0x200],ecx",   B(0x89, 0x8c, 0x24, 0x00, 0x02, 0x00, 0x00), r[4] + 0x200, 4, 1, 0,
	    r[1] & 0xffffffffull);
	/* rip-relative, the address after the instruction (C7: after its imm32) */
	accept("mov eax,[rip+0x10]",    B(0x8b, 0x05, 0x10, 0x00, 0x00, 0x00), rip + 6 + 0x10, 4, 0, 0, 0);
	accept("mov eax,[rip-0x10] REX.B", B(0x41, 0x8b, 0x05, 0xf0, 0xff, 0xff, 0xff), rip + 7 - 0x10, 4, 0, 0, 0);
	accept("mov r9,[rip+0x100]",    B(0x4c, 0x8b, 0x0d, 0x00, 0x01, 0x00, 0x00), rip + 7 + 0x100, 8, 0, 9, 0);
	accept("mov dword [rip+0x40],7", B(0xc7, 0x05, 0x40, 0x00, 0x00, 0x00, 0x07, 0x00, 0x00, 0x00), rip + 10 + 0x40, 4,
	    1, 0, 7);
	/* SIB */
	accept("mov eax,[rdi+rcx*4]",   B(0x8b, 0x04, 0x8f), r[7] + (r[1] << 2), 4, 0, 0, 0);
	accept("mov eax,[rdi+rcx*8+0x10]", B(0x8b, 0x44, 0xcf, 0x10), r[7] + (r[1] << 3) + 0x10, 4, 0, 0, 0);
	accept("mov eax,[rcx*4+0x1000] (no base)", B(0x8b, 0x04, 0x8d, 0x00, 0x10, 0x00, 0x00), (r[1] << 2) + 0x1000, 4, 0,
	    0, 0);
	accept("mov eax,[rdi+r12*4] (REX.X)", B(0x42, 0x8b, 0x04, 0xa7), r[7] + (r[12] << 2), 4, 0, 0, 0);
	accept("mov eax,[r13*1+0x100] (no base, REX.X)", B(0x42, 0x8b, 0x04, 0x2d, 0x00, 0x01, 0x00, 0x00), r[13] + 0x100,
	    4, 0, 0, 0);
	accept("mov eax,[r13+0] (mod 01)", B(0x41, 0x8b, 0x45, 0x00), r[13], 4, 0, 0, 0);
	accept("mov eax,[r12] (SIB)",   B(0x41, 0x8b, 0x04, 0x24), r[12], 4, 0, 0, 0);
	accept("mov eax,[rbp+0] (mod 01)", B(0x8b, 0x45, 0x00), r[5], 4, 0, 0, 0);
	accept("mov eax,[rbp+rsi*2] (SIB base rbp mod 01)", B(0x8b, 0x44, 0x75, 0x00), r[5] + (r[6] << 1), 4, 0, 0, 0);
	accept("mov eax,[0x2000] (SIB no base no index)", B(0x8b, 0x04, 0x25, 0x00, 0x20, 0x00, 0x00), 0x2000, 4, 0, 0, 0);
	accept("mov r14,[r8+r9*2-4]",   B(0x4f, 0x8b, 0x74, 0x48, 0xfc), r[8] + (r[9] << 1) - 4, 8, 0, 14, 0);
}

static void
test_refusals(void)
{
	refuse("66 mov ax",            B(0x66, 0x8b, 0x07), UM_MMIO_DEC_PREFIX);
	refuse("67 addr32",            B(0x67, 0x8b, 0x07), UM_MMIO_DEC_PREFIX);
	refuse("f0 lock",              B(0xf0, 0x89, 0x07), UM_MMIO_DEC_PREFIX);
	refuse("f2",                   B(0xf2, 0x8b, 0x07), UM_MMIO_DEC_PREFIX);
	refuse("f3",                   B(0xf3, 0x8b, 0x07), UM_MMIO_DEC_PREFIX);
	refuse("fs",                   B(0x64, 0x8b, 0x07), UM_MMIO_DEC_PREFIX);
	refuse("gs",                   B(0x65, 0x8b, 0x07), UM_MMIO_DEC_PREFIX);
	refuse("cs",                   B(0x2e, 0x8b, 0x07), UM_MMIO_DEC_PREFIX);
	refuse("ds",                   B(0x3e, 0x8b, 0x07), UM_MMIO_DEC_PREFIX);
	refuse("es",                   B(0x26, 0x8b, 0x07), UM_MMIO_DEC_PREFIX);
	refuse("ss",                   B(0x36, 0x8b, 0x07), UM_MMIO_DEC_PREFIX);
	refuse("VEX2 vmovd",           B(0xc5, 0xf9, 0x7e, 0x07), UM_MMIO_DEC_PREFIX);
	refuse("VEX3",                 B(0xc4, 0xe1, 0xf9, 0x7e, 0x07), UM_MMIO_DEC_PREFIX);
	refuse("EVEX",                 B(0x62, 0xf1, 0x7d, 0x08, 0x7e, 0x07), UM_MMIO_DEC_PREFIX);
	refuse("REX then 66",          B(0x48, 0x66, 0x8b, 0x07), UM_MMIO_DEC_PREFIX);
	refuse("two REX",              B(0x48, 0x48, 0x8b, 0x07), UM_MMIO_DEC_OPCODE);
	refuse("mov al,[rdi] (8A)",    B(0x8a, 0x07), UM_MMIO_DEC_OPCODE);
	refuse("mov [rdi],al (88)",    B(0x88, 0x07), UM_MMIO_DEC_OPCODE);
	refuse("mov byte [rdi],1 (C6)", B(0xc6, 0x07, 0x01), UM_MMIO_DEC_OPCODE);
	refuse("cmp eax,[rdi]",        B(0x3b, 0x07), UM_MMIO_DEC_OPCODE);
	refuse("test [rdi],eax",       B(0x85, 0x07), UM_MMIO_DEC_OPCODE);
	refuse("and eax,[rdi]",        B(0x23, 0x07), UM_MMIO_DEC_OPCODE);
	refuse("add [rdi],eax",        B(0x01, 0x07), UM_MMIO_DEC_OPCODE);
	refuse("xchg [rdi],eax",       B(0x87, 0x07), UM_MMIO_DEC_OPCODE);
	refuse("movsx eax,byte [rdi]", B(0x0f, 0xbe, 0x07), UM_MMIO_DEC_OPCODE);
	refuse("movnti [rdi],eax",     B(0x0f, 0xc3, 0x07), UM_MMIO_DEC_OPCODE);
	refuse("C7 /1",                B(0xc7, 0x4f, 0x08, 0x01, 0x00, 0x00, 0x00), UM_MMIO_DEC_OPCODE);
	refuse("mov eax,eax (mod 3)",  B(0x8b, 0xc0), UM_MMIO_DEC_REGFORM);
	refuse("movzx eax,cl (mod 3)", B(0x0f, 0xb6, 0xc1), UM_MMIO_DEC_REGFORM);
	refuse("mov esp,[rsp]",        B(0x8b, 0x24, 0x24), UM_MMIO_DEC_DEST);
	refuse("mov rsp,[rsp+8]",      B(0x48, 0x8b, 0x64, 0x24, 0x08), UM_MMIO_DEC_DEST);
	refuse("movzx esp,byte [rdi]", B(0x0f, 0xb6, 0x27), UM_MMIO_DEC_DEST);
	refuse("empty",                (const uint8_t[]){ 0x8b }, 0, UM_MMIO_DEC_SHORT);
	refuse("opcode only",          B(0x8b), UM_MMIO_DEC_SHORT);
	refuse("REX only",             B(0x48), UM_MMIO_DEC_SHORT);
	refuse("0F only",              B(0x0f), UM_MMIO_DEC_SHORT);
	refuse("disp32 cut",           B(0x48, 0x8b, 0x87, 0x00, 0x01), UM_MMIO_DEC_SHORT);
	refuse("imm32 cut",            B(0xc7, 0x07, 0x01, 0x02, 0x03), UM_MMIO_DEC_SHORT);
	refuse("SIB cut",              B(0x8b, 0x04), UM_MMIO_DEC_SHORT);
}

static void
test_finish_view(void)
{
	struct um_x86_mview v = view(), w;
	struct um_mmio_op op;

	/* a 32-bit load clears the upper half */
	w = v;
	CHECK(um_x86_mmio_decode(B(0x8b, 0x07), &w, &op) == 0, "decode");
	um_x86_mmio_finish_view(&w, &op, 0xdeadbeefcafef00dull);
	CHECK(w.r[0] == 0xcafef00dull, "32-bit load: 0x%llx", (unsigned long long)w.r[0]);
	CHECK(w.rip == v.rip + 2, "rip");
	for (uint32_t n = 1; n < 16; n++) {
		CHECK(w.r[n] == v.r[n], "32-bit load changed r%u", n);
	}
	/* 64-bit load keeps all of it */
	w = v;
	CHECK(um_x86_mmio_decode(B(0x4d, 0x8b, 0x3f), &w, &op) == 0, "decode");
	um_x86_mmio_finish_view(&w, &op, 0xdeadbeefcafef00dull);
	CHECK(w.r[15] == 0xdeadbeefcafef00dull && w.rip == v.rip + 3, "64-bit load");
	/* movzx byte / word: zero-extended from the access size, whatever the device returned above it */
	w = v;
	CHECK(um_x86_mmio_decode(B(0x48, 0x0f, 0xb6, 0x07), &w, &op) == 0, "decode");
	um_x86_mmio_finish_view(&w, &op, 0xffffffffffff12ffull);
	CHECK(w.r[0] == 0xffull, "movzx byte: 0x%llx", (unsigned long long)w.r[0]);
	w = v;
	CHECK(um_x86_mmio_decode(B(0x0f, 0xb7, 0x4e, 0x02), &w, &op) == 0, "decode");
	um_x86_mmio_finish_view(&w, &op, 0xffffffff8001ull);
	CHECK(w.r[1] == 0x8001ull, "movzx word: 0x%llx", (unsigned long long)w.r[1]);
	/* a store changes no register, only rip */
	w = v;
	CHECK(um_x86_mmio_decode(B(0xc7, 0x47, 0x20, 0x78, 0x56, 0x34, 0x12), &w, &op) == 0, "decode");
	um_x86_mmio_finish_view(&w, &op, 0);
	CHECK(memcmp(w.r, v.r, sizeof(v.r)) == 0 && w.rip == v.rip + 7, "store");
}

#if defined(__x86_64__)
/* the register-order table, by name: um_uregs keeps x86_thread_state64_t order, the decoder ModRM order */
static void
test_glue(void)
{
	struct um_uregs u, u0;
	struct um_x86_mview v;
	struct um_mmio_op op;

	memset(&u, 0, sizeof(u));
	u.rax = 0xa0; u.rcx = 0xa1; u.rdx = 0xa2; u.rbx = 0xa3; u.rsp = 0xa4; u.rbp = 0xa5; u.rsi = 0xa6; u.rdi = 0xa7;
	u.r8 = 0xa8; u.r9 = 0xa9; u.r10 = 0xaa; u.r11 = 0xab; u.r12 = 0xac; u.r13 = 0xad; u.r14 = 0xae; u.r15 = 0xaf;
	u.rip = 0xffffff8000200000ull;
	u.rflags = 0x246;
	u.cs = 0x8; u.fs = 0; u.gs = 0; u.fs_base = 0x1234; u.gs_base = 0x5678;
	um_x86_mview_of(&u, &v);
	for (uint32_t n = 0; n < 16; n++) {
		CHECK(v.r[n] == 0xa0u + n, "view r%u = 0x%llx (order table)", n, (unsigned long long)v.r[n]);
	}
	CHECK(v.rip == u.rip, "view rip");
	CHECK(um_mmio_pc(&u) == u.rip, "pc");

	/* for each ModRM destination: mov r64,[rdi] (rsp refused), only that named field and rip change */
	for (uint32_t d = 0; d < 16; d++) {
		const uint8_t code[3] = { (uint8_t)(0x48 | (d & 8 ? 4 : 0)), 0x8b, (uint8_t)(((d & 7) << 3) | 7) };
		const int r = um_mmio_decode(code, 3, &u, &op);
		if (d == 4) {
			CHECK(r == UM_MMIO_DEC_DEST, "dest rsp refused");
			continue;
		}
		CHECK(r == 0 && op.dest == d && op.addr == u.rdi, "decode dest %u: %d", d, r);
		u0 = u;
		um_mmio_finish(&u, &op, 0x5500000000000000ull | d);
		CHECK(*um_x86_ureg(&u, d) == (0x5500000000000000ull | d), "finish dest %u", d);
		CHECK(u.rip == u0.rip + 3, "finish rip %u", d);
		CHECK(u.rflags == 0x246, "rflags changed");
		*um_x86_ureg(&u, d) = *um_x86_ureg(&u0, d);
		u.rip = u0.rip;
		CHECK(memcmp(&u, &u0, sizeof(u)) == 0, "finish dest %u touched something else", d);
	}
	/* a store from each source, by name */
	for (uint32_t s = 0; s < 16; s++) {
		const uint8_t code[3] = { (uint8_t)(0x48 | (s & 8 ? 4 : 0)), 0x89, (uint8_t)(((s & 7) << 3) | 7) };
		CHECK(um_mmio_decode(code, 3, &u, &op) == 0 && op.write && op.value == 0xa0u + s, "store source %u", s);
	}
	/* a store: rip only */
	u0 = u;
	CHECK(um_mmio_decode((const uint8_t[]){ 0x89, 0x07 }, 2, &u, &op) == 0, "decode store");
	um_mmio_finish(&u, &op, 0);
	u.rip -= 2;
	CHECK(memcmp(&u, &u0, sizeof(u)) == 0, "store changed registers");
}
#endif

int
main(void)
{
	test_accepts();
	test_refusals();
	test_finish_view();
#if defined(__x86_64__)
	test_glue();
#endif
	printf("test_mmio_dec_x86: %d checks, %d failures\n", checks, failures);
	return failures != 0;
}
