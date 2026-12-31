/* Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * shost.c: host_darwin.c for the static a64run: the same answers to run.h's questions without libSystem. Traps where XNU has them, two messages where it has not. */
#include "run.h"
#include "um_a64sr.h"
#include "as.h"

#include <errno.h>
#include <fcntl.h>
#include <mach/mach_time.h>
#include <mach/message.h>
#include <mach/ndr.h>
#include <mach/task_info.h>
#include <mach/vm_region.h>
#include <mach/vm_statistics.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/sysctl.h>
#include <unistd.h>

enum { TRAP_FREE = 12, TRAP_MAP = 15 };
#define COMMPAGE 0x7fffffe00000ull	/* the native one; the places are in osfmk/i386/cpu_capabilities.h */
#define CP(type, at) (*(const volatile type *)(COMMPAGE + (at)))

int a64r_call(uint64_t nr, const uint64_t a[8], uint64_t r[2], const volatile uint32_t *pending);
static const volatile uint32_t g_none;

int host_sig(int g) { return g; }
int guest_sig(int h) { return h; }

int host_call(uint64_t nr, const uint64_t a[8], uint64_t r[2], const volatile uint32_t *pending)
{
	int c = a64r_call(0x2000000 | nr, a, r, pending);
	return c == 2 ? -1 : c ? (int)r[0] : 0;
}

void host_trap(int nr, const uint64_t a[8], uint64_t r[2], const volatile uint32_t *pending, bool *skipped)
{
	*skipped = a64r_call(0x1000000 | (uint32_t)-nr, a, r, pending) == 2;
}

/* ---- memory ---- */

int as_vm_map(uint64_t *addr, uint64_t len, uint64_t mask, int flags, int prot)
{
	const uint64_t a[8] = { st_task(), (uint64_t)addr, len, mask, (uint64_t)flags, (uint64_t)prot };
	uint64_t r[2];
	while (a64r_call(0x1000000 | TRAP_MAP, a, r, &g_none) == 2)
		;		/* pushed out before the kernel, as in st.c's raw */
	/* the largest rights are all, a child gets a copy, as with mach_vm_map's usual values */
	return (int)r[0];
}

int host_mmap(uint64_t *addr, uint64_t len, int prot, int flags, int fd, uint64_t off)
{
	void *p = mmap((void *)*addr, len, prot, flags, fd, (off_t)off);
	if (p == MAP_FAILED)
		return errno;
	*addr = (uint64_t)p;
	return 0;
}

static int kr_error(int kr) { return !kr ? 0 : kr == KERN_NO_SPACE ? G_ENOMEM : G_EINVAL; }

int host_reserve(uint64_t hint, uint64_t len, uint64_t align, uint64_t *addr)
{
	uint64_t a = hint;
	const int e = kr_error(as_vm_map(&a, len, align - 1, VM_FLAGS_ANYWHERE, PROT_READ | PROT_WRITE));
	if (!e)
		*addr = a;
	return e;
}

int host_claim(uint64_t addr, uint64_t len) { return kr_error(as_vm_map(&addr, len, 0, VM_FLAGS_FIXED, PROT_NONE)); }
int host_unmap(uint64_t addr, uint64_t len) { return munmap((void *)addr, len) ? errno : 0; }
int host_protect(uint64_t addr, uint64_t len, int prot) { return mprotect((void *)addr, len, prot) ? errno : 0; }

/* A message to our own task and its answer. The thread's reply port is the one st.c keeps in slot 2. */
struct msg { mach_msg_header_t h; NDR_record_t ndr; uint8_t body[256]; } __attribute__((aligned(16)));

static int rpc(struct msg *m, int id, uint32_t body)
{
	uint64_t r[2];
	const uint64_t reply = st_reply_port();
	const uint32_t bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, MACH_MSG_TYPE_MAKE_SEND_ONCE), size = (uint32_t)offsetof(struct msg, body) + body;
	m->h = (mach_msg_header_t){ .msgh_bits = bits, .msgh_size = size, .msgh_remote_port = st_task(), .msgh_local_port = (uint32_t)reply, .msgh_id = id };
	m->ndr = (NDR_record_t){ .int_rep = 1 };		/* little endian */
	/* mach_msg2 (trap 47): send and receive, to a kernel object; the words as in st.c */
	const uint64_t a[8] = { (uint64_t)m, 0x200000003, (uint64_t)size << 32 | bits, reply << 32 | st_task(), (uint64_t)id << 32, reply << 32, sizeof *m, 0 };
	while (a64r_call(0x1000000 | 47, a, r, &g_none) == 2 || (uint32_t)r[0] == 0x10000007)
		;		/* pushed out before the kernel, or interrupted before it was sent */
	if ((uint32_t)r[0] == 0x10004005)		/* interrupted while it waited: the kernel answers itself before the wait, so there is none */
		st_die("an answer of the kernel was lost, message", id);
	if ((uint32_t)r[0])
		return (int)r[0];
	return m->h.msgh_id == id + 100 && !(m->h.msgh_bits & MACH_MSGH_BITS_COMPLEX) ? *(int *)m->body : -1;	/* the routine's own result is first */
}

/* The first mapping at or above *a, inside submaps down to depth: false when there is none. words: which form of the answer, i has room for it. */
static bool look_form(uint64_t *a, uint64_t *n, uint32_t *depth, void *i, uint32_t words)
{
	struct msg m;
	struct __attribute__((packed)) ask { uint64_t addr; uint32_t depth, count; } q = { *a, *depth, words };
	struct __attribute__((packed)) say_ { int ret; uint64_t addr, size; uint32_t depth, count; uint8_t info[VM_REGION_SUBMAP_INFO_COUNT_64 * 4]; } s;
	_Static_assert(sizeof s <= sizeof m.body, "room for the answer");
	memset(&m, 0, sizeof m);
	memcpy(m.body, &q, sizeof q);
	if (rpc(&m, 4815, sizeof q))		/* mach_vm_region_recurse, the 16th from 4800 */
		return false;
	memcpy(&s, m.body, sizeof s);
	if (s.count != words)
		quit("the kernel describes a mapping with %u words", s.count);
	*a = s.addr, *n = s.size, *depth = s.depth;
	memcpy(i, s.info, words * 4);
	return true;
}

static bool look(uint64_t *a, uint64_t *n, uint32_t *depth, vm_region_submap_short_info_data_64_t *i)	/* the short form: the long one counts every page */
{
	return look_form(a, n, depth, i, VM_REGION_SUBMAP_SHORT_INFO_COUNT_64);
}

bool host_region(uint64_t addr, int *prot)
{
	uint64_t a = addr, n;
	uint32_t depth = 0;		/* a submap is one entry, as for mach_vm_region */
	vm_region_submap_short_info_data_64_t i;
	if (!look(&a, &n, &depth, &i))
		return false;
	*prot = i.protection;
	return a <= addr;		/* the next region above is given when nothing is mapped at addr */
}

uint64_t host_region_end(uint64_t addr)
{
	uint64_t a = addr, n;
	uint32_t depth = 0;
	vm_region_submap_short_info_data_64_t i;
	return look(&a, &n, &depth, &i) && a <= addr ? a + n : 0;
}

bool host_region_inner(uint64_t addr, int *prot)
{
	uint64_t a = addr, n;
	uint32_t depth = 8;
	vm_region_submap_short_info_data_64_t i;
	if (!look(&a, &n, &depth, &i) || a > addr || i.is_submap || depth < 1)
		return false;		/* depth 0: an entry of the process's own map */
	*prot = i.protection;
	return true;
}

int host_maps(struct host_map *m, int max)
{
	int k = 0;
	for (uint64_t a = 0, n; k < max; k++, a += n) {
		uint32_t depth = 0;
		vm_region_submap_short_info_data_64_t i;
		if (!look(&a, &n, &depth, &i))
			break;
		m[k] = (struct host_map){ a, a + n, i.user_tag };
	}
	return k;
}

uint64_t host_describe(uint64_t at, char *b, size_t n)
{
	uint64_t a = at, s;
	uint32_t depth = 8;
	vm_region_submap_short_info_data_64_t i;
	const bool there = look(&a, &s, &depth, &i);
	if (!there || a > at) {
		snprintf(b, n, "nothing");
		return there ? a : 0;
	}
	snprintf(b, n, "rights %d of %d inherit %u tag %u share %u shadows %u refs %u wired %u%s", i.protection, i.max_protection, i.inheritance, i.user_tag, i.share_mode,
		i.shadow_depth, i.ref_count, i.user_wired_count, i.external_pager ? " file" : "");
	return a + s;
}

int host_pages(struct host_page *m, int max)
{
	int k = 0;
	for (uint64_t a = 0, s; k < max; a += s) {
		uint32_t depth = 0;
		vm_region_submap_info_data_64_t i;
		if (!look_form(&a, &s, &depth, &i, VM_REGION_SUBMAP_INFO_COUNT_64))
			break;
		if (!i.is_submap && (i.pages_dirtied || i.pages_swapped_out))
			m[k++] = (struct host_page){ a, a + s, i.user_tag, i.pages_dirtied + i.pages_swapped_out };
	}
	return k;
}

uint64_t host_space(void)
{
	struct msg m;
	struct __attribute__((packed)) { uint32_t flavor, count; } q = { MACH_TASK_BASIC_INFO, MACH_TASK_BASIC_INFO_COUNT };
	mach_task_basic_info_data_t i;
	memset(&m, 0, sizeof m);
	memcpy(m.body, &q, sizeof q);
	if (rpc(&m, 3405, sizeof q))		/* task_info */
		return 0;
	memcpy(&i, m.body + 8, sizeof i);	/* after the result and the count */
	return i.virtual_size;
}

/* ---- signatures ---- */

int host_sign_flags(uint32_t *flags) { return st_sys(169, (uint64_t)getpid(), 0, (uint64_t)flags, 4, 0, 0, NULL); }	/* csops, CS_OPS_STATUS */

int host_mark_hard(uint32_t *before, uint32_t *after)
{
	int e = host_sign_flags(before);
	if (e)
		return e;
	const int m = st_sys(169, (uint64_t)getpid(), 2, 0, 0, 0, 0, NULL);	/* CS_OPS_MARKHARD */
	e = host_sign_flags(after);
	return m ? m : e;
}

int host_register_code(int fd, uint64_t slice, uint32_t off, uint32_t size, uint64_t *end, struct code_id *id)
{
	fsignatures_t s = { .fs_file_start = (off_t)slice, .fs_blob_start = (void *)(uintptr_t)off, .fs_blob_size = size,
		.fs_fsignatures_size = sizeof s, .fs_hash_type = -1 };
	if (fcntl(fd, F_ADDFILESIGS_INFO, &s) == -1)
		return errno;
	id->type = s.fs_hash_type;
	memcpy(id->cdhash, s.fs_cdhash, sizeof id->cdhash);
	*end = (uint64_t)s.fs_file_start;
	return s.fs_file_start >= (off_t)off ? 0 : EPERM; /* the signature must cover the code */
}

int host_quarantined(int fd)
{
	enum { ENTRY_NONE = 93, NOT_SUPPORTED = 45 };	/* ENOATTR, ENOTSUP: a file system without attributes */
	const int e = st_sys(235, (uint64_t)fd, (uint64_t)"com.apple.quarantine", 0, 0, 0, 0, NULL);	/* fgetxattr, no buffer: only its size */
	return !e ? 1 : e == ENTRY_NONE || e == NOT_SUPPORTED ? 0 : -1;
}

void host_figures(const char *names[NFIG], int64_t v[NFIG])
{
	/* The last three belong to our own kernel's file mapping; a Mac does not have them. */
	static const char *const n[NFIG] = { "page faults", "page faults that read the file", "vm.cs_blob_count", "machdep.um.dax_validated",
		"machdep.um.dax_fill_noblob", "machdep.um.dax_fill_nohash" };
	struct rusage u;
	memset(&u, 0, sizeof u);
	getrusage(RUSAGE_SELF, &u);
	for (int i = 0; i < NFIG; i++) {
		uint64_t x = 0;
		size_t l = sizeof x;
		names[i] = n[i];
		if (i < 2)
			v[i] = i ? u.ru_majflt : u.ru_minflt;
		else
			v[i] = sysctlbyname(n[i], &x, &l, NULL, 0) ? -1 : (int64_t)x;
	}
}

int host_region_call(const void *req, size_t n, void *rep, size_t m)
{
	size_t k = m;
	if (sysctlbyname("machdep.um.a64sr", rep, &k, (void *)(uintptr_t)req, n))
		return errno;
	return k == m ? 0 : G_EINVAL;
}

/* ---- threads ---- */

static _Atomic(wq_up *) g_up;

static void up(uint32_t flags, uint64_t *id, void **events, int *n)
{
	enum { REUSE = 0x20000, TSD_SET = 0x200000 };	/* WQ_FLAG_THREAD_: about the native thread; run.c says it for the arm64 one */
	const bool end = n && *n == -1;
	g_up(flags & ~(REUSE | TSD_SET), id, events, n);
	if (end)
		as_thread_ends();
}

int host_wq_setup(const struct wq_config *c, wq_up *f)
{
	wq_up *none = NULL;		/* no lock: a child of fork could find it taken for ever */
	atomic_compare_exchange_strong(&g_up, &none, f);
	return st_wq_setup(c->serialno, c->label, c->version, up);
}

uint32_t host_thread_port(void) { return st_port(); }
uint32_t host_task_port(void) { return st_task(); }

int host_page_query(uint64_t at, uint32_t n, uint32_t *out)
{
	struct msg m;
	const uint64_t q[4] = { at, (uint64_t)n * 4096, (uint64_t)out, n };
	uint64_t c;
	memset(&m, 0, sizeof m);
	memcpy(m.body, q, sizeof q);
	const int kr = rpc(&m, 4820, sizeof q);
	memcpy(&c, m.body + 4, 8);
	return kr ? kr : c == n ? KERN_SUCCESS : KERN_FAILURE;
}

int host_thread_new(struct host_thread *h, uint32_t f, void *(*fn)(void *), void *arg)
{
	/* the caller's scheduling (policy and importance, or class) as it is; the stack is ours; it waits for host_thread_go */
	return st_thread_new((f & 0x0affffff) | 0x20000000, 1 << 20, fn, arg, &h->port);
}

void host_thread_go(struct host_thread *h)
{
	const int k = st_thread_resume(h->port);
	if (k)
		quit("a new thread does not start: error %d", k);
}

uint32_t host_thread_facts(uint64_t *main_qos)
{
	*main_qos = st_facts.main_qos;
	return st_facts.features;
}

/* ---- the clock, as mach_absolute_time in libsyscall ---- */

uint64_t mach_absolute_time(void)
{
	uint32_t g, lo, hi, shift, scale;
	uint64_t base, ns;
	do {
		while (!(g = CP(uint32_t, 0x68)))
			;
		__asm__ volatile("lfence\n rdtsc\n lfence" : "=a"(lo), "=d"(hi) : : "memory");
		base = CP(uint64_t, 0x50);
		scale = CP(uint32_t, 0x58);
		shift = CP(uint32_t, 0x5c);
		ns = CP(uint64_t, 0x60);
	} while (g != CP(uint32_t, 0x68));
	return ns + (uint64_t)((unsigned __int128)((((uint64_t)hi << 32 | lo) - base) << (shift & 63)) * scale >> 32);
}

uint64_t host_counter(void) { return mach_absolute_time(); }

uint32_t host_counter_hz(void)
{
	mach_timebase_info_data_t t = { 1, 1 };
	st_trap(89, (uint64_t)&t, 0, 0, 0);
	return (uint32_t)(1000000000ull * t.denom / t.numer);
}

/* ---- the process ---- */

void host_random(void *p, size_t n)
{
	for (char *b = p; n;) {
		const size_t k = n < 256 ? n : 256;	/* the most getentropy gives at once */
		const int e = st_sys(500, (uint64_t)b, k, 0, 0, 0, 0, NULL);
		if (e)
			quit("the kernel gives no random numbers: error %d", e);
		b += k, n -= k;
	}
}

bool host_exec_told(char **apple)
{
	for (; apple && *apple; apple++)
		if (!strcmp(*apple, UM_A64_WHO_APPLE))
			return true;
	return false;
}

const char *host_exec_path(char **apple)
{
	for (; apple && *apple; apple++)
		if (!strncmp(*apple, "executable_path=", 16))
			return *apple + 16;
	return NULL;
}

const char *host_exec_string(char **apple, const char *key)
{
	for (; apple && *apple; apple++)
		if (!strncmp(*apple, key, strlen(key)))
			return *apple;
	return NULL;
}

bool host_setid(void) { return issetugid() != 0; }

bool host_sandboxed(void)
{
	/* What libsystem_sandbox's sandbox_check(pid, NULL, 0) asks: where to put the answer, process, no operation, no filter. Unclear counts as yes: this is only asked to refuse. */
	uint64_t answer = 1, q[32] = { (uint64_t)&answer, (uint64_t)getpid() };
	return st_sys(381, (uint64_t)"Sandbox", 2, (uint64_t)q, 0, 0, 0, NULL) || answer;
}

bool host_fd_path(int fd, char path[1024]) { return fcntl(fd, F_GETPATH, path) != -1; }

bool host_own_path(char path[1024])
{
	const char *p = host_exec_path(as_apple);
	const int fd = p ? open(p, O_RDONLY | O_CLOEXEC) : -1;
	if (fd < 0)
		return false;
	const bool good = host_fd_path(fd, path);
	close(fd);
	return good;
}

void host_facts(struct host_facts *f)
{
	f->cont_base = CP(uint64_t, 0xc0);	/* mach_continuous_time is this much ahead */
	f->ncpu = CP(uint8_t, 0x36);
	f->memsize = CP(uint64_t, 0x38);
	f->boot_usec = CP(uint64_t, 0xc8);
	if (!f->ncpu || !f->memsize || !f->boot_usec)
		quit("this process does not know how many CPUs, how much memory or since when");
	f->mutex_policy = st_facts.mutex_policy;
}

/* ---- prof.c needs task_threads, dladdr and the like: -P and -M are in the ordinary build only ---- */
bool g_prof, g_memcheck;
static _Noreturn void no_prof(void) { quit("-P and -M are not in the static a64run"); }
void prof_kinds(void) { no_prof(); }
void prof_start(void) { no_prof(); }
void prof_point(const char *what) { (void)what, no_prof(); }
void prof_before(const uint64_t *x) { (void)x, no_prof(); }
void prof_after(void) { no_prof(); }
void prof_end(const struct image *im, const struct image *dy) { (void)im, (void)dy, no_prof(); }
