/* Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * host direct|table PROGRAM [-s]: runs a static arm64 Mach-O program in the engine alone, without a64run's other parts.
 * direct: guest addresses are host addresses, as a64run has it. table: memory lies elsewhere in the host program, neighbouring guest pages are never
 * neighbours there, and only the engine's table says where. The host's own protection is then always read and write: every refusal is the table's.
 * -s: figures of the engine at the end. Services for the program: serv.h. */
#include "engine.h"
#ifdef A64_PAGES
#include "pages.h"
#else
#define A64_PAGE 4096ull
#endif
#include "serv.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define STACK_TOP 0x170000000ull
#define STACK_SIZE 0x800000ull
#define MAX_AREAS 64

struct area { uint64_t at, len; char *host; bool code; uint64_t moved; };
static struct area g_area[MAX_AREAS];
static _Atomic int g_areas;
static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
static bool g_table, g_figures;
static const char *g_code;	/* -c: the translated code goes there at the end */
#ifdef A64_PAGES
static struct a64_pages *g_pages;
#endif
static pthread_t g_thread[256];
static int g_threads;

__attribute__((noreturn, format(printf, 1, 2))) static void quit(const char *f, ...)
{
	va_list v;
	va_start(v, f);
	fprintf(stderr, "host: ");
	vfprintf(stderr, f, v);
	fprintf(stderr, "\n");
	_exit(99);
}

static uint64_t up(uint64_t v) { return (v + A64_PAGE - 1) & ~(A64_PAGE - 1); }

static struct area *area_of(uint64_t a)
{
	for (int i = 0; i < g_areas; i++)
		if (a - g_area[i].at < g_area[i].len)
			return &g_area[i];
	return NULL;
}

/* Only for our own use, also where the program has no right. */
static char *host_of(uint64_t a)
{
	struct area *r = area_of(a);
	if (!r)
		quit("nothing at %#llx", (unsigned long long)a);
	return g_table ? r->host + ((a - r->at) ^ A64_PAGE ^ r->moved) : (char *)a;
}

static void right(uint64_t a, uint64_t len, int what)
{
	if (!g_table) {
		if (mprotect((void *)a, len, what == RIGHT_NONE ? PROT_NONE : what == RIGHT_READ ? PROT_READ : PROT_READ | PROT_WRITE))
			quit("mprotect %#llx: %s", (unsigned long long)a, strerror(errno));
		return;
	}
#ifdef A64_PAGES
	for (uint64_t e = a + len; a < e; a += A64_PAGE)
		if (!a64_pages_set(g_pages, a, what == RIGHT_NONE ? NULL : host_of(a), A64_PAGE, what == RIGHT_WRITE))
			quit("no memory for the table");
#endif
}

static void memory(uint64_t a, uint64_t len, int what, bool code)
{
	pthread_mutex_lock(&g_mu);
	struct area *r = &g_area[g_areas];
	if (g_areas == MAX_AREAS || (a | len) & (A64_PAGE - 1))
		quit("bad request for memory at %#llx", (unsigned long long)a);
	/* an even number of pages, as two neighbours change places */
	void *m = mmap(g_table ? NULL : (void *)a, (len + A64_PAGE) & ~(2 * A64_PAGE - 1), PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | (g_table ? 0 : MAP_FIXED_NOREPLACE), -1, 0);
	if (m == MAP_FAILED)
		quit("no memory at %#llx: %s", (unsigned long long)a, strerror(errno));
	*r = (struct area){ a, len, m, code, 0 };
	g_areas++;
	right(a, len, what);
	pthread_mutex_unlock(&g_mu);
}

static void nothing(uint64_t *pc) { (void)pc; }

/* Other host memory for the one page of an area, as pages.h says it. The old memory is spoilt: who still reads it is seen. */
static void move(uint64_t a)
{
	if (!g_table)
		return;
	pthread_mutex_lock(&g_mu);
	struct area *r = area_of(a);
	if (!r || r->len != A64_PAGE)
		quit("not one page of memory: %#llx", (unsigned long long)a);
	char *old = host_of(r->at);
#ifdef A64_PAGES
	a64_pages_change(g_pages);
#endif
	right(r->at, A64_PAGE, RIGHT_NONE);
	a64_visit(nothing);
	r->moved ^= A64_PAGE;
	memcpy(host_of(r->at), old, A64_PAGE);
	memset(old, 0xee, A64_PAGE);
	right(r->at, A64_PAGE, RIGHT_WRITE);
#ifdef A64_PAGES
	a64_pages_changed(g_pages);
#endif
	pthread_mutex_unlock(&g_mu);
}

/* Was the access refused only because its page was being moved? */
static bool again(uint64_t a, bool write)
{
	bool yes = false;
#ifdef A64_PAGES
	pthread_mutex_lock(&g_mu);
	yes = g_table && a64_pages_at(g_pages, a, write);
	pthread_mutex_unlock(&g_mu);
#endif
	(void)a, (void)write;
	return yes;
}

/* The page may be in use by copies and moves of other threads at this moment; the child has only this thread. */
static bool forked(uint64_t a)
{
	pthread_mutex_lock(&g_mu);
	a64_fork_before();
	const pid_t p = fork();
	if (p >= 0)
		a64_fork_after(!p);
	else
		quit("no child: %s", strerror(errno));
	pthread_mutex_unlock(&g_mu);
	if (!p) {
		uint64_t v[2] = { 0, 0 }, w[2] = { 0, 0 };
		alarm(20);	/* a lock that nobody gives back must not hang the test */
		bool ok = a64_copy_in(v, a + 2048, sizeof v);
		v[0] += 5;
		v[1] = ~v[0];
		ok = ok && a64_copy_out(a + 2048, v, sizeof v);
		move(a);
		ok = ok && a64_copy_in(w, a + 2048, sizeof w) && !memcmp(v, w, sizeof v);
		_exit(ok ? 0 : 1);
	}
	int s = 0;
	while (waitpid(p, &s, 0) < 0 && errno == EINTR)
		;
	return s == 0;
}

/* ---- the program: LC_SEGMENT_64 and LC_UNIXTHREAD ---- */
static uint64_t load(const char *name)
{
	const int fd = open(name, O_RDONLY);
	struct stat st;
	if (fd < 0 || fstat(fd, &st))
		quit("%s: %s", name, strerror(errno));
	const char *f = mmap(NULL, (size_t)st.st_size, PROT_READ, MAP_PRIVATE, fd, 0);
	close(fd);
	const uint32_t *h = (const void *)f;
	if (f == MAP_FAILED || st.st_size < 32 || h[0] != 0xfeedfacf || h[1] != 0x0100000c)
		quit("%s is no arm64 Mach-O program", name);
	uint64_t pc = 0;
	const char *c = f + 32;
	for (uint32_t i = 0; i < h[4]; i++, c += ((const uint32_t *)c)[1]) {
		const uint32_t cmd = ((const uint32_t *)c)[0];
		if (cmd == 0x19) {
			uint64_t v[4];	/* vmaddr, vmsize, fileoff, filesize */
			uint32_t prot[2];
			memcpy(v, c + 24, sizeof v);
			memcpy(prot, c + 56, sizeof prot);
			if (!v[1] || !prot[1])
				continue;
			memory(v[0], up(v[1]), RIGHT_WRITE, prot[1] & 4);
			for (uint64_t o = 0; o < v[3]; o++)
				*host_of(v[0] + o) = f[v[2] + o];
			right(v[0], up(v[1]), prot[1] & 2 ? RIGHT_WRITE : RIGHT_READ);
		} else if (cmd == 5) {
			memcpy(&pc, c + 16 + 32 * 8, 8);
		}
	}
	if (!pc)
		quit("%s: no start address", name);
	return pc;
}

/* ---- what the engine asks ---- */
static bool may_exec(uint64_t a) { const struct area *r = area_of(a); return r && r->code; }
static uint64_t counter(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
}
static void stuck(unsigned s, uint64_t who) { (void)who; fprintf(stderr, "host: a thread stays in translated code, %u s\n", s); }

static void on_signal(int sig, siginfo_t *si, void *uc)
{
	if (a64_host_fault(sig, si->si_code, (uint64_t)si->si_addr, uc))
		return;
	static const char m[] = "host: a fault that is nobody's\n";
	(void)!write(2, m, sizeof m - 1);
	signal(sig, SIG_DFL);
}

static void signals_on(void)
{
	struct sigaction s = { .sa_sigaction = on_signal, .sa_flags = SA_SIGINFO | SA_ONSTACK | SA_NODEFER };
	sigaction(SIGSEGV, &s, NULL);
	sigaction(SIGBUS, &s, NULL);
}

static void own_stack(void)
{
	stack_t s = { .ss_sp = malloc(1 << 16), .ss_size = 1 << 16 };
	if (!s.ss_sp || sigaltstack(&s, NULL))
		quit("no signal stack");
}

/* What the engine has made, for a disassembler: all memory of this process that may be run and belongs to no file on disk. */
static void code_to(const char *file)
{
	FILE *maps = fopen("/proc/self/maps", "r"), *out = fopen(file, "w");
	char line[512], right[5];
	unsigned long long from, to, inode;
	while (maps && out && fgets(line, sizeof line, maps))
		if (sscanf(line, "%llx-%llx %4s %*s %*s %llu", &from, &to, right, &inode) == 4 && right[0] == 'r' && right[2] == 'x' && (!inode || strstr(line, "(deleted)")) &&
		    !strstr(line, "[v"))
			fwrite((void *)from, 1, to - from, out);
	if (!maps || !out || fclose(out))
		quit("no %s", file);
}

static void leave(int code)
{
	if (g_figures) {
		struct a64_stats s;
		a64_get_stats(&s);
		fprintf(stderr, "blocks %llu, guest instructions %llu, code bytes %llu, translated in %llu us", (unsigned long long)s.blocks, (unsigned long long)s.guest_insns, (unsigned long long)s.code_bytes, (unsigned long long)s.translate_ns / 1000);
#ifdef A64_PAGES
		if (g_table)
			fprintf(stderr, ", table %llu KiB of addresses", (unsigned long long)a64_pages_bytes(g_pages) >> 10);
#endif
		fprintf(stderr, "\n");
	}
	if (g_code)
		code_to(g_code);
	_exit(code);
}

struct start { uint64_t pc, x0, sp; };
static void *run(void *v)
{
	const struct start s = *(struct start *)v;
	free(v);
	own_stack();
	struct a64_cpu *c = a64_cpu_new();
	struct a64_regs r = { .pc = s.pc, .sp = s.sp };
	if (!c)
		quit("no more threads");
	r.x[0] = s.x0;
	r.x[30] = 0;		/* returning there ends the thread */
	a64_set_regs(c, &r);
	uint64_t note = 0;
	for (;;) {
		struct a64_event ev;
		a64_run(c, &ev);
		uint64_t *x = a64_x(c);
		if (ev.why == A64_FETCH && ev.addr == 0)
			break;
		if (ev.why == A64_FAULT && note) {
			a64_get_regs(c, &r);
			struct fault f = { .count = 1, .addr = ev.addr, .write = ev.arg, .pc = r.pc, .sp = r.sp };
			memcpy(f.x, r.x, sizeof f.x);
			if (!a64_copy_out(note, &f, sizeof f))
				quit("no place for the note of a fault");
			note = 0;
			*a64_pc(c) += 4;
			continue;
		}
		if (ev.why == A64_FAULT && again(ev.addr, ev.arg))
			continue;
		if (ev.why != A64_SVC)
			quit("stopped: reason %d, argument %#x, address %#llx, pc %#llx", ev.why, ev.arg, (unsigned long long)ev.addr, (unsigned long long)*a64_pc(c));
		a64_set_carry(c, false);
		switch (x[16]) {
		case SERV_EXIT:
			leave((int)x[0]);
			break;
		case SERV_WRITE: {
			char b[4096];
			uint64_t n = x[2] < sizeof b ? x[2] : sizeof b;
			if (!a64_copy_in(b, x[1], n))
				quit("write from a bad address");
			x[0] = (uint64_t)write((int)x[0], b, n);
			break;
		}
		case SERV_THREAD: {
			struct start *n = malloc(sizeof *n);
			*n = (struct start){ x[0], x[1], x[2] };
			if (g_threads == 256 || pthread_create(&g_thread[g_threads++], NULL, run, n))
				quit("no thread");
			break;
		}
		case SERV_JOIN:
			for (int i = 0; i < g_threads; i++)
				pthread_join(g_thread[i], NULL);
			g_threads = 0;
			break;
		case SERV_MEMORY:
			memory(x[0], x[1], (int)x[2], false);
			break;
		case SERV_RIGHT:
			pthread_mutex_lock(&g_mu);
#ifdef A64_PAGES
			if (g_table)
				a64_pages_change(g_pages);
#endif
			right(x[0], x[1], (int)x[2]);
			a64_visit(nothing);
#ifdef A64_PAGES
			if (g_table)
				a64_pages_changed(g_pages);
#endif
			pthread_mutex_unlock(&g_mu);
			break;
		case SERV_COPY: {
			char b[256];
			if (x[2] > sizeof b)
				quit("too much to copy");
			x[0] = a64_copy_in(b, x[1], x[2]) && a64_copy_out(x[0], b, x[2]);
			break;
		}
		case SERV_FORK:
			x[0] = forked(x[0]);
			break;
		case SERV_MOVE:
			move(x[0]);
			break;
		case SERV_FAULT:
			note = x[0];
			break;
		case SERV_MODE:
			x[0] = g_table;
			break;
		default:
			quit("no service %#llx", (unsigned long long)x[16]);
		}
	}
	a64_cpu_free(c);
	return NULL;
}

int main(int argc, char **argv)
{
	if (argc < 3 || (strcmp(argv[1], "direct") && strcmp(argv[1], "table")))
		quit("usage: host direct|table PROGRAM [-s | -c FILE]");
	g_table = argv[1][0] == 't';
	g_figures = argc > 3 && !strcmp(argv[3], "-s");
	g_code = argc > 4 && !strcmp(argv[3], "-c") ? argv[4] : NULL;
	struct a64_config cfg = { .may_exec = may_exec, .counter = counter, .stuck = stuck, .counter_hz = 1000000000, .code_cache_bytes = 128 << 20,
		.keys = { .k = { { 1, 2 }, { 3, 4 }, { 5, 6 }, { 7, 8 }, { 0, 0 } } } };	/* pointers are signed, as insn.c checks; PACGA with the key 0, as in ref/insn.txt */
#ifdef A64_PAGES
	if (g_table && !(cfg.pages = g_pages = a64_pages_new()))
		quit("no memory for the table");
#else
	if (g_table)
		quit("this build has no table");
#endif
	struct start *s = malloc(sizeof *s);
	s->pc = load(argv[2]);
	memory(STACK_TOP - STACK_SIZE, STACK_SIZE, RIGHT_WRITE, false);
	s->sp = STACK_TOP - 64;	/* zeros: no arguments */
	s->x0 = 0;
	signals_on();
	if (a64_engine_init(&cfg))
		quit("the engine does not start");
	if (g_table)		/* nothing of the program may be where it thinks it is */
		for (int i = 0; i < g_areas; i++)
			for (uint64_t a = g_area[i].at; a < g_area[i].at + g_area[i].len; a += A64_PAGE)
				if (!msync((void *)a, A64_PAGE, MS_ASYNC) || errno != ENOMEM)
					quit("the host program has something at the guest address %#llx", (unsigned long long)a);
	run(s);
	quit("the first thread ended without exit");
}
