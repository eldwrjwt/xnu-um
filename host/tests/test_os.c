/* Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * What host/os/os.h promises of memory, plain files, the console, faults and kicks, on the system this is built for. */
#define _GNU_SOURCE
#include "os.h"
#include <errno.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <test_sys.h>                     /* of the system: can_read, can_write, pipe */

static int g_fail;
#define CHECK(x) do { if (!(x)) { printf("FAIL line %d: %s\n", __LINE__, #x); g_fail = 1; } } while (0)

static int g_names, g_mine;
static void name(void *arg, const char *n)
{
	g_names++;
	g_mine += !strcmp(n, arg);
}

/* The folder is the one the test runs in; the file is of this process alone and is gone at the end. */
static void files(void)
{
	const uint64_t pg = os_page_size();
	char n[64];
	uint8_t b[256];
	os_file_t f = -1;
	uint64_t size = 1;
	const void *v;
	void *a;

	for (unsigned i = 0; i < sizeof b; i++)
		b[i] = (uint8_t)i;
	snprintf(n, sizeof n, "test-os.%ld", (long)getpid());
	CHECK(os_kind_of(n) == OS_NOT_THERE && os_file_open(n, &f) == ENOENT && f < 0);
	FILE *o = fopen(n, "wb");
	CHECK(o);
	if (!o)
		return;
	for (uint64_t i = 0; i < 2 * pg + 256; i += sizeof b)
		fwrite(b, 1, sizeof b, o);
	CHECK(!fclose(o));
	CHECK(os_kind_of(n) == OS_FILE && os_kind_of(".") == OS_FOLDER);
	CHECK(!os_folder_each(".", name, n) && g_mine == 1 && g_names >= 1);
	CHECK(os_folder_each("no-such-folder", name, n) == ENOENT);

	CHECK(!os_file_open(n, &f) && f >= 0 && !os_file_size(f, &size) && size == 2 * pg + 256);
	CHECK(!os_file_view(f, size, &v) && !memcmp((const uint8_t *)v + 2 * pg, b, sizeof b));
	CHECK(!os_area_take(NULL, 8 * pg, 0, false, &a));
	uint8_t *p = a;
	CHECK(!os_file_show(p + pg, pg, OS_READ | OS_WRITE, f, pg, true));
	CHECK(!os_file_show(p + 3 * pg, pg, OS_READ, f, pg, false));
	os_file_close(f);                                           /* what is shown stays */
	CHECK(p[pg + 7] == 7 && p[3 * pg + 7] == 7 && !can_read(p) && !can_read(p + 2 * pg) && !can_write(p + 3 * pg));
	p[pg + 7] = 99;
	CHECK(p[3 * pg + 7] == 7 && ((const uint8_t *)v)[pg + 7] == 7);     /* own: nobody else sees it */
	os_file_view_idle(v, size);
	CHECK(((const uint8_t *)v)[pg + 9] == 9);
	os_file_view_end(v, size);
	CHECK(!os_empty(p + pg, pg) && !can_read(p + pg));
	/* an own piece of two pages is cut: what was written in the rest stays */
	CHECK(!os_file_open(n, &f) && !os_file_show(p + 5 * pg, 2 * pg, OS_READ | OS_WRITE, f, 0, true));
	os_file_close(f);
	p[6 * pg + 1] = 77;
	CHECK(!os_zeros(p + 5 * pg, pg, OS_READ) && p[5 * pg + 1] == 0 && p[6 * pg + 1] == 77 && p[6 * pg + 2] == 2);
	os_area_drop(a, 8 * pg);
	CHECK(!remove(n));
}

/* With pipes in place of the terminal */
static void console(void)
{
	int in[2], out[2];
	char b[8] = "";
	uint32_t c, r;
	const int old = dup(1);
	if (old < 0 || pipe(in) || pipe(out) || dup2(in[0], 0) < 0 || dup2(out[1], 1) < 0) {
		CHECK(!"pipes");
		return;
	}
	const bool none = !os_console_ready();
	const bool some = write(in[1], "abc", 3) == 3 && os_console_ready();
	const int64_t got = os_console_read(b, sizeof b), put = os_console_write("xy", 2);
	const bool size = os_console_size(&c, &r);
	dup2(old, 1);
	CHECK(none && some && got == 3 && !memcmp(b, "abc", 3) && !size);
	CHECK(put == 2 && read(out[0], b, 2) == 2 && !memcmp(b, "xy", 2));
	close(in[1]);
	CHECK(!os_console_ready() || os_console_read(b, sizeof b) == 0);     /* the end of the input is not an error */
}
#if defined(__x86_64__)
static struct os_fault g_fault;
static uint64_t g_goes_on, g_rip;          /* where the thread goes on; 0: where it is */
static bool faulted(os_context *c, const struct os_fault *f)
{
	struct os_regs r;
	os_context_get(c, &r);
	g_fault = *f;
	g_rip = r.rip;
	if (g_goes_on)
		r.rip = g_goes_on;
	r.rax += 100;
	r.r15 ^= 0xff;
	r.rflags |= 1;                     /* carry */
	os_context_set(c, &r);
	return true;
}
static uint64_t g_from, g_to;
/* code with one instruction at 1: that faults; the thread goes on at 2:. What the handler did to rax, r15 and carry */
#define FAULT(code, ...) do { \
	uint64_t at, end, a = 1, k = 0xf0; uint8_t carry; \
	__asm__ volatile("lea 1f(%%rip), %0\n\tlea 2f(%%rip), %1\n\tmov %1, %5\n\tmov %3, %%r15\n\tclc\n1:\t" code \
	    "\n2:\tsetc %4\n\tmov %%r15, %3" \
	    : "=&r"(at), "=&r"(end), "+a"(a), "+&r"(k), "=&q"(carry), "=m"(g_goes_on) \
	    : __VA_ARGS__ : "r15", "rdx", "cc", "memory"); \
	CHECK(a == 101 && k == 0x0f && carry == 1); \
	g_from = at; g_to = end; \
} while (0)

static _Atomic int g_kicked, g_ready;
static __thread int t_mine;
static _Atomic os_thread_t g_thread;
static void kicked(os_context *c)
{
	struct os_regs r;
	os_context_get(c, &r);
	r.rbx = 77;                        /* what the loop waits for */
	os_context_set(c, &r);
	atomic_fetch_add(&g_kicked, t_mine);
}
static void *computes(void *arg)
{
	uint64_t b = 0;
	(void)arg;
	t_mine = 1;
	atomic_store(&g_thread, os_thread_self());
	__asm__ volatile("movl $1, %1\n1:\tpause\n\tcmp $77, %0\n\tjne 1b" : "+b"(b), "=m"(g_ready) :: "cc");
	return NULL;
}

static void interrupted(void)
{
	const uint64_t pg = os_page_size();
	void *v = NULL;
	CHECK(!os_on_fault(faulted) && !os_area_take(NULL, 2 * pg, 0, false, &v));
	uint8_t *const p = v;
	CHECK(!os_zeros(p, pg, OS_READ));

	FAULT("mov (%6), %%edx", "r"(p + pg + 8));
	CHECK(g_fault.kind == OS_FAULT_MEMORY && g_fault.access == OS_READ && g_fault.addr == (uintptr_t)p + pg + 8);
	CHECK(g_rip == g_from);
	FAULT("movb $1, (%6)", "r"(p + 16));
	CHECK(g_fault.kind == OS_FAULT_MEMORY && g_fault.access == OS_WRITE && g_fault.addr == (uintptr_t)p + 16);
	FAULT("jmp *%6", "r"(p + 32));
	CHECK(g_fault.kind == OS_FAULT_MEMORY && g_fault.access == OS_EXEC && g_fault.addr == (uintptr_t)p + 32);
	CHECK(g_rip == (uintptr_t)p + 32);
	FAULT("mov (%6), %%edx", "r"(0x1234567800000000ull));
	CHECK(g_fault.kind == OS_FAULT_MEMORY && g_fault.addr == ~0ull && g_rip == g_from);
	FAULT("ud2", "r"(p));
	CHECK(g_fault.kind == OS_FAULT_ILLEGAL && g_rip == g_from);
	FAULT("int3", "r"(p));
	CHECK(g_fault.kind == OS_FAULT_BREAK && g_rip == g_to);
	FAULT("xor %%edx, %%edx\n1:\tdiv %b6", "q"(0));
	CHECK(g_fault.kind == OS_FAULT_DIVIDE);
	os_area_drop(v, 2 * pg);

	pthread_t t;
	CHECK(!os_on_kick(kicked));
	for (int i = 1; i <= 100; i++) {
		atomic_store(&g_ready, 0);
		CHECK(!pthread_create(&t, NULL, computes, NULL));
		while (!atomic_load(&g_ready))
			os_yield();
		CHECK(!os_kick(atomic_load(&g_thread)) && !pthread_join(t, NULL));
		CHECK(atomic_load(&g_kicked) == i);
	}
}
#endif

int main(void)
{
	const uint64_t pg = os_page_size(), n = 64 * pg, big = 2ull << 20;
	const int rw = OS_READ | OS_WRITE;
	void *v, *w, *x;
	uint64_t used0 = 0, used = 0;
	uint8_t here[4] = { 0 };
	os_ram_t ram = -1;

	CHECK(pg && !(pg & (pg - 1)));
	CHECK(!os_area_take(NULL, n, 0, false, &v));
	CHECK(!can_read(v) && !can_read((uint8_t *)v + n - 1));
	CHECK(!os_area_take(NULL, n, big, false, &w) && !((uintptr_t)w & (big - 1)));
	CHECK(os_area_take(w, n, 0, true, &x) && !x);               /* taken already */
	CHECK(!os_area_take(w, n, 0, false, &x) && x != w);         /* then elsewhere */
	os_area_drop(x, n);
	os_area_drop(w, n);
	CHECK(!os_area_take(w, n, 0, true, &x) && x == w);          /* and after the drop exactly there */

	uint8_t *a = v, *b = w;
	CHECK(!os_ram_make("test-os", n, &ram) && ram >= 0);
	const bool counts = os_ram_used(ram, &used0) != ENOTSUP;
	CHECK(!used0);
	CHECK(!os_ram_show(a, 8 * pg, rw, ram, 0) && !os_ram_show(b + 4 * pg, 2 * pg, OS_READ, ram, 2 * pg));
	CHECK(!can_read(a + 8 * pg) && !can_read(b + 3 * pg) && !can_read(b + 6 * pg));
	CHECK(a[2 * pg] == 0 && !can_write(b + 4 * pg));
	a[2 * pg] = 1;
	a[3 * pg + 5] = 2;
	CHECK(b[4 * pg] == 1 && b[5 * pg + 5] == 2);
	CHECK(!counts || (!os_ram_used(ram, &used) && used >= 2 * pg));
	CHECK(!os_resident(a + 2 * pg, 2, here) && (here[0] & 1) && (here[1] & 1));

	/* rights of a part; what the pages hold stays */
	CHECK(!os_protect(a + 2 * pg, pg, 0) && !can_read(a + 2 * pg) && can_write(a + 3 * pg + 9));
	CHECK(!os_protect(a + 2 * pg, pg, OS_READ) && a[2 * pg] == 1 && !can_write(a + 2 * pg));
	CHECK(!os_protect(a + 2 * pg, pg, rw) && can_write(a + 2 * pg + 1));

	/* a piece out of the middle of a shown range, other RAM in its place, and empty again */
	CHECK(!os_empty(a + 3 * pg, pg) && !can_read(a + 3 * pg) && a[2 * pg] == 1 && b[5 * pg + 5] == 2);
	CHECK(!os_ram_show(a + 3 * pg, pg, rw, ram, 20 * pg) && a[3 * pg + 5] == 0);
	CHECK(!os_ram_show(a + 3 * pg, pg, rw, ram, 3 * pg) && a[3 * pg + 5] == 2);
	CHECK(!os_zeros(b + 5 * pg, pg, rw) && b[5 * pg + 5] == 0);
	b[5 * pg + 5] = 7;
	CHECK(a[3 * pg + 5] == 2 && b[4 * pg] == 1);

	/* given back: zero at every address */
	CHECK(!os_undumped(a, 8 * pg));
	const int gone = os_ram_give_back(ram, 2 * pg, 2 * pg);
	CHECK(gone == ENOTSUP || (!gone && a[2 * pg] == 0 && b[4 * pg] == 0 && a[3 * pg + 5] == 0));
	a[2 * pg] = 9;
	CHECK(b[4 * pg] == 9);

	/* single pages: one is replaced, its neighbours stay, also what is written there */
	CHECK(!os_ram_show_pages(a + 32 * pg, 4 * pg, rw, ram, 32 * pg));
	a[32 * pg] = 3;
	a[34 * pg] = 4;
	CHECK(!os_empty(a + 33 * pg, pg) && !can_read(a + 33 * pg) && a[32 * pg] == 3 && a[34 * pg] == 4);

	/* zeros are cut: the rests keep their contents and their rights */
	CHECK(!os_zeros(b + 40 * pg, 5 * pg, rw));
	b[40 * pg] = 5;
	b[44 * pg] = 6;
	CHECK(!os_protect(b + 44 * pg, pg, OS_READ) && !os_empty(b + 42 * pg, pg) && !can_read(b + 42 * pg));
	CHECK(b[40 * pg] == 5 && b[41 * pg] == 0 && b[44 * pg] == 6 && can_write(b + 41 * pg) && !can_write(b + 44 * pg));

	/* a range over two pieces and the empty pages around them; the first keeps its rest */
	CHECK(!os_zeros(b + 50 * pg, 2 * pg, rw) && !os_ram_show(b + 53 * pg, 2 * pg, rw, ram, 0));
	b[50 * pg] = 8;
	CHECK(!os_empty(b + 51 * pg, 6 * pg) && b[50 * pg] == 8 && !can_read(b + 51 * pg) && !can_read(b + 54 * pg));

	CHECK(!os_empty(a, n) && !os_empty(b, n) && !can_read(a) && !can_read(b + 4 * pg));
	os_area_drop(a, n);
	os_area_drop(b, n);
	os_ram_drop(ram);
	files();
	console();
#if defined(__x86_64__)
	interrupted();
#endif
	printf("test-os: %s\n", g_fail ? "FAIL" : "PASS");
	return g_fail;
}
