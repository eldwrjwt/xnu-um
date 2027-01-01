/* SPDX-License-Identifier: BSD-2-Clause-Patent
 * A wait for the helper thread of another guest process, which changes that process's user mappings for us.
 *
 * The one that waits holds the lock of the address space, and XNU's page map lock perhaps. So it prints nothing and
 * takes no lock: after one second it fills in a record. The watcher thread of the server, which holds nothing, looks at the
 * helper and prints the record as one line. A record is used once; with all of them used, waits are only counted.
 * The records are static data, which the guest processes share. Also used by tests/test_iplate.c. */
#ifndef UM_IPLATE_H
#define UM_IPLATE_H
#include <errno.h>
#include <fcntl.h>
#include <linux/futex.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#define UM_LATE_NS  1000000000ull
#define UM_LATE_N   32u                 /* records, and so lines */
#define UM_LATE_OPS 16u                 /* operations kept of each batch */
#define UM_LATE_LOOK_US 20000u          /* the helper's CPU time is read twice, this far apart */

struct um_late_rec {
	_Atomic uint32_t ready;         /* filled in */
	int      from, to;              /* processes */
	uint32_t tid, n;                /* the thread that waits; operations in the batch */
	void    *ip;                    /* the caller's name for the target */
	uint64_t t0;
	_Atomic uint64_t ns;            /* how long it took; 0: still waits */
	uint64_t op[UM_LATE_OPS][3];    /* number, address, size */
};
struct um_late {
	_Atomic uint64_t max;           /* the longest wait, ns */
	_Atomic uint32_t over;          /* waits of more than UM_LATE_NS */
	uint32_t shown;                 /* the watcher's: a bit for each record that is printed */
	struct um_late_rec r[UM_LATE_N];
};

static inline uint64_t um_late_now(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
}

static inline struct um_late_rec *um_late_new(struct um_late *l, void *ip, int to, const uint64_t (*ops)[7], uint32_t n,
					      uint64_t t0)
{
	const uint32_t i = atomic_fetch_add(&l->over, 1);
	if (i >= UM_LATE_N)
		return NULL;
	struct um_late_rec *r = &l->r[i];
	r->from = getpid();
	r->tid = (uint32_t)syscall(SYS_gettid);
	r->to = to;
	r->ip = ip;
	r->n = n;
	r->t0 = t0;
	for (uint32_t k = 0; k < n && k < UM_LATE_OPS; k++)
		for (int j = 0; j < 3; j++)
			r->op[k][j] = ops[k][j];
	atomic_store_explicit(&r->ready, 1, memory_order_release);
	return r;
}

/* returns when *done is s. Called only when it was not s yet */
static inline void um_late_wait(struct um_late *l, void *ip, int to, const uint64_t (*ops)[7], uint32_t n,
				_Atomic uint32_t *done, uint32_t s)
{
	const uint64_t t0 = um_late_now();
	struct um_late_rec *r = NULL;
	uint64_t ns = 0;
	int told = 0;
	for (uint32_t d; (d = atomic_load(done)) != s; ns = um_late_now() - t0) {
		if (!told && ns >= UM_LATE_NS) {
			told = 1;
			r = um_late_new(l, ip, to, ops, n, t0);
		}
		const uint64_t left = told ? 0 : UM_LATE_NS - ns;
		const struct timespec ts = { (time_t)(left / 1000000000ull), (long)(left % 1000000000ull) };
		syscall(SYS_futex, done, FUTEX_WAIT, d, told ? NULL : &ts, NULL, 0);
	}
	if (r)
		atomic_store(&r->ns, ns);
	uint64_t m = atomic_load_explicit(&l->max, memory_order_relaxed);
	while (ns > m && !atomic_compare_exchange_weak(&l->max, &m, ns))
		;
}

/* ------------------------------------------------ the watcher's side */
static inline void um_late_read(int pid, uint32_t tid, const char *what, char *b, size_t z)
{
	char n[64];
	snprintf(n, sizeof(n), "/proc/%d/task/%u/%s", pid, tid, what);
	const int fd = open(n, O_RDONLY | O_CLOEXEC);
	const ssize_t r = fd >= 0 ? read(fd, b, z - 1) : -1;
	if (fd >= 0)
		close(fd);
	b[r > 0 ? r : 0] = 0;
	b[strcspn(b, "\n")] = 0;
}

/* what a thread does now, in words and without addresses. r: its batch, to find the operation it is in; or NULL */
static inline void um_late_look(int pid, uint32_t tid, const struct um_late_rec *r, char *out, size_t z)
{
	char b[512], w[48], in[96];
	uint64_t run[2] = { 0, 0 }, rdy[2] = { 0, 0 };
	int known = 1;
	for (int k = 0; k < 2; k++) {
		if (k)
			usleep(UM_LATE_LOOK_US);
		um_late_read(pid, tid, "schedstat", b, sizeof(b));
		char *e = b;
		run[k] = strtoull(b, &e, 10);
		rdy[k] = strtoull(e, NULL, 10);
		known &= e != b;
	}
	um_late_read(pid, tid, "stat", b, sizeof(b));
	const char *q = strrchr(b, ')');
	const char st = q && q[1] && q[2] ? q[2] : '?';
	um_late_read(pid, tid, "wchan", w, sizeof(w));
	um_late_read(pid, tid, "syscall", b, sizeof(b));
	char *e = b;
	const long nr = strtol(b, &e, 10);
	if (st == '?') {
		snprintf(in, sizeof(in), "is gone");
	} else if (st == 'T' || st == 't') {
		snprintf(in, sizeof(in), "is stopped");
	} else if (e == b) {                     /* "running", or the file cannot be read */
		snprintf(in, sizeof(in), b[0] == 'r' ? "runs or is ready to run" : "is in an unknown place");
	} else if (nr < 0) {
		snprintf(in, sizeof(in), "sleeps outside a system call, in a page fault");
	} else {
		const uint64_t a = strtoull(e, NULL, 16);
		uint32_t k = 0;
		const uint32_t n = r ? r->n < UM_LATE_OPS ? r->n : UM_LATE_OPS : 0;
		while (k < n && !(r->op[k][0] == (uint64_t)nr && r->op[k][1] == a))
			k++;
		if (k < n)
			snprintf(in, sizeof(in), "is in operation %u, system call %ld", k + 1, nr);
		else
			snprintf(in, sizeof(in), "is in system call %ld%s", nr, r ? ", none of these" : "");
	}
	int l = snprintf(out, z, "%s (state %c, waits in %s", in, st, w[0] && strcmp(w, "0") ? w : "-");
	if (known && l > 0 && (size_t)l < z)
		l += snprintf(out + l, z - (size_t)l, "; in %u ms it ran %llu us, was ready without a CPU %llu us",
			      UM_LATE_LOOK_US / 1000, (unsigned long long)(run[1] - run[0]) / 1000,
			      (unsigned long long)(rdy[1] - rdy[0]) / 1000);
	if (l > 0 && (size_t)l < z)
		snprintf(out + l, z - (size_t)l, ")");
}

/* the next record to print, or NULL */
static inline struct um_late_rec *um_late_next(struct um_late *l)
{
	const uint32_t n = atomic_load_explicit(&l->over, memory_order_relaxed);
	for (uint32_t i = 0; i < n && i < UM_LATE_N; i++)
		if (!(l->shown >> i & 1) && atomic_load_explicit(&l->r[i].ready, memory_order_acquire)) {
			l->shown |= 1u << i;
			return &l->r[i];
		}
	return NULL;
}

static inline const char *um_late_op(uint64_t nr)
{
	return nr == SYS_mmap ? "mmap" : nr == SYS_munmap ? "munmap" : nr == SYS_mprotect ? "mprotect" :
	       nr == SYS_madvise ? "madvise" : nr == 0x7fff0001u ? "new thread" : "move or copy of Linux-owned memory";
}

/* who waits for whom and for what; the helper's state comes from um_late_look */
static inline int um_late_head(const struct um_late_rec *r, char *b, size_t z)
{
	const uint64_t ns = atomic_load(&r->ns);
	char o[128] = "its start";
	if (r->n)
		snprintf(o, sizeof(o), "%u operations, the first: %s, %llu KiB", r->n, um_late_op(r->op[0][0]),
			 (unsigned long long)(r->op[0][0] >> 16 == 0x7fff ? 0 : r->op[0][2] >> 10));
	return snprintf(b, z, "inproc: process %d thread %u %s %llu ms for the helper of process %d (%s)", r->from, r->tid,
			ns ? "waited" : "waits", (unsigned long long)(ns ? ns : um_late_now() - r->t0) / 1000000, r->to, o);
}
#endif
