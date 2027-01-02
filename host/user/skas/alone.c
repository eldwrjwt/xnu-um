/* SPDX-License-Identifier: BSD-2-Clause-Patent
 * alone.c: stand-ins for what the engine calls elsewhere in the host, for libumskas.a only (tests/skas). Never part of
 * xnu-um. The engine reaches the in-process functions only for tasks of fast mode, which these tests do not make; a call
 * ends the test. */
#include "um/hostops.h"
#include "runtime_int.h"
#include "inproc.h"
#include "iplk.h"
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>

void um_log(const char *fmt, ...)
{
	va_list a;
	va_start(a, fmt);
	fputs("engine: ", stderr);
	vfprintf(stderr, fmt, a);
	fputc('\n', stderr);
	va_end(a);
}

static void __attribute__((noreturn)) none(const char *what)
{
	fprintf(stderr, "FAIL: the engine called %s without fast mode\n", what);
	abort();
}

__thread struct ipp *um_ip_self;
__thread struct ipthr *um_ip_thr;
__thread struct ipp *um_ip_lk_for;
extern uint64_t um_ip_rfbm;
uint64_t um_ip_rfbm;

uint64_t UM_HCALL um_map_limit(void) { none(__func__); }
int64_t um_ip_anon(struct ipp *p) { (void)p; none(__func__); }
int um_ip_asked(const struct ipp *p) { (void)p; none(__func__); }
void um_ip_bell(struct ipp *p) { (void)p; none(__func__); }
uint32_t um_ip_bell_seq(struct ipp *p) { (void)p; none(__func__); }
int um_ip_enter(struct ipthr *h, const struct um_uregs *u, const void *x, uint64_t m) { (void)h, (void)u, (void)x, (void)m; none(__func__); }
void um_ip_far_wait(struct ipp *p, const uint64_t (*ops)[7], uint32_t n, _Atomic uint32_t *done, uint32_t s)
{
	(void)p, (void)ops, (void)n, (void)done, (void)s;
	none(__func__);
}
void um_ip_finish(struct ipp *p) { (void)p; none(__func__); }
int um_ip_fork(struct ipp *p, void (*run)(void *), void *a, const uint64_t (*r)[2], uint32_t n, int *pid)
{
	(void)p, (void)run, (void)a, (void)r, (void)n, (void)pid;
	none(__func__);
}
void um_ip_in(void) { none(__func__); }
void um_ip_lazy_mark(struct ipp *p) { (void)p; none(__func__); }
int64_t um_ip_lazy_of(int pid) { (void)pid; none(__func__); }
struct ipp *um_ip_new(void *as, int fresh) { (void)as, (void)fresh; none(__func__); }
struct ipp *um_ip_new_slot(void *as) { (void)as; none(__func__); }
void um_ip_out(void) { none(__func__); }
int um_ip_own(struct ipp *p) { (void)p; none(__func__); }
uint64_t um_ip_ram_va(uint64_t pa, uint64_t size) { (void)pa, (void)size; none(__func__); }
void um_ip_reuse_drain(void) { none(__func__); }
void um_ip_reuse_set(int on) { (void)on; none(__func__); }
void um_ip_serve(struct ipp *p) { (void)p; none(__func__); }
long um_ip_spawn(struct ipp *p, void (*run)(void *), void *a) { (void)p, (void)run, (void)a; none(__func__); }
void um_ip_stray(uint64_t addr, uint64_t pc) { (void)addr, (void)pc; none(__func__); }
int um_ip_thread(struct ipp *p, void (*fn)(void *), void *a) { (void)p, (void)fn, (void)a; none(__func__); }
void um_ip_trim(struct ipp *p) { (void)p; none(__func__); }
int um_ip_trim_old(void) { none(__func__); }
void um_ip_trim_steps(struct ipp *p, pthread_mutex_t *l, uint32_t seen) { (void)p, (void)l, (void)seen; none(__func__); }
int um_ip_wait_idle(struct ipp *p, uint32_t seen) { (void)p, (void)seen; none(__func__); }
