/* Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * The way to XNU: arm64 and x86_64 use the same call numbers and argument order, only the registers differ. */
#include "run.h"
#include "um_a64sr.h"
#include "wqflags.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <mach-o/dyld.h>
#include <mach/mach_init.h>
#include <mach/mach_time.h>
#include <mach/vm_region.h>
#include <mach/vm_statistics.h>
#include <pthread.h>
#include <pthread/qos.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/sysctl.h>
#include <unistd.h>

/* Declared here: the generated headers for them carry no licence text. Same order as the routines in XNU's mach_vm.defs and mach_port.defs. */
kern_return_t mach_vm_region_recurse(vm_map_read_t map, mach_vm_address_t *addr, mach_vm_size_t *size, natural_t *depth, vm_region_recurse_info_t info,
	mach_msg_type_number_t *count);
kern_return_t task_info(task_name_t task, task_flavor_t flavor, task_info_t out, mach_msg_type_number_t *count);
kern_return_t mach_vm_map(vm_map_t map, mach_vm_address_t *addr, mach_vm_size_t size, mach_vm_offset_t mask, int flags,
	mem_entry_name_port_t object, memory_object_offset_t offset, boolean_t copy, vm_prot_t cur, vm_prot_t max, vm_inherit_t inherit);
kern_return_t mach_vm_page_range_query(vm_map_read_t map, mach_vm_offset_t addr, mach_vm_size_t size, mach_vm_address_t out, mach_vm_size_t *count);
kern_return_t thread_resume(thread_act_t thread);
kern_return_t mach_port_deallocate(ipc_space_t task, mach_port_name_t name);
kern_return_t mach_vm_region(vm_map_t map, mach_vm_address_t *addr, mach_vm_size_t *size, vm_region_flavor_t flavor, vm_region_info_t info,
	mach_msg_type_number_t *count, mach_port_t *object);

/* libpthread's own interface for libdispatch (xnu-um/drivers/UMPthread/src/private/pthread/workqueue_private.h) */
struct pthread_workqueue_config {
	uint32_t flags, version;
	void (*kevent_cb)(void **events, int *n);
	void (*workloop_cb)(uint64_t *id, void **events, int *n);
	void (*workq_cb)(unsigned long priority);
	uint64_t queue_serialno_offs, queue_label_offs;
};
int pthread_workqueue_setup(struct pthread_workqueue_config *c, size_t size);
int sandbox_check(pid_t pid, const char *operation, int type, ...);	/* libSystem; without an operation: is it in a sandbox at all */

int a64r_call(uint64_t nr, const uint64_t a[8], uint64_t r[2], const volatile uint32_t *pending);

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

int host_mmap(uint64_t *addr, uint64_t len, int prot, int flags, int fd, uint64_t off)
{
	void *p = mmap((void *)*addr, len, prot, flags, fd, (off_t)off);
	if (p == MAP_FAILED)
		return errno;
	*addr = (uint64_t)p;
	return 0;
}

int host_reserve(uint64_t hint, uint64_t len, uint64_t align, uint64_t *addr)
{
	mach_vm_address_t a = hint;
	kern_return_t kr = mach_vm_map(mach_task_self(), &a, len, align - 1, VM_FLAGS_ANYWHERE, MEMORY_OBJECT_NULL, 0, FALSE,
		VM_PROT_READ | VM_PROT_WRITE, VM_PROT_ALL, VM_INHERIT_DEFAULT);
	if (kr != KERN_SUCCESS)
		return kr == KERN_NO_SPACE ? G_ENOMEM : G_EINVAL;
	*addr = a;
	return 0;
}

int host_sign_flags(uint32_t *flags)
{
	static const volatile uint32_t none;
	uint64_t r[2];
	const uint64_t rd[8] = { (uint64_t)getpid(), 0, (uint64_t)flags, 4 };
	return host_call(169, rd, r, &none);
}

int host_mark_hard(uint32_t *before, uint32_t *after)
{
	static const volatile uint32_t none;
	uint64_t r[2], self = (uint64_t)getpid();
	/* csops (169): operation 0 reads the flags, 2 is CS_OPS_MARKHARD */
	const uint64_t rd0[8] = { self, 0, (uint64_t)before, 4 }, set[8] = { self, 2 }, rd1[8] = { self, 0, (uint64_t)after, 4 };
	int e = host_call(169, rd0, r, &none);
	if (e)
		return e;
	int m = host_call(169, set, r, &none);
	e = host_call(169, rd1, r, &none);
	return m ? m : e;
}

int host_claim(uint64_t addr, uint64_t len)
{
	mach_vm_address_t a = addr;
	kern_return_t kr = mach_vm_map(mach_task_self(), &a, len, 0, VM_FLAGS_FIXED, MEMORY_OBJECT_NULL, 0, FALSE,
		VM_PROT_NONE, VM_PROT_ALL, VM_INHERIT_DEFAULT);
	return kr == KERN_SUCCESS ? 0 : kr == KERN_NO_SPACE ? G_ENOMEM : G_EINVAL;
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

void host_figures(const char *names[NFIG], int64_t v[NFIG])
{
	/* The last three belong to our own kernel's file mapping; a Mac does not have them. */
	static const char *const n[NFIG] = { "page faults", "page faults that read the file", "vm.cs_blob_count", "machdep.um.dax_validated",
		"machdep.um.dax_fill_noblob", "machdep.um.dax_fill_nohash" };
	struct rusage u;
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

static wq_up *g_up;
static pthread_key_t g_up_key;

static unsigned long thread_qos(void)	/* the thread's own slot 4, __TSD_THREAD_QOS_CLASS: the priority libpthread worked out from the kernel's flags */
{
	unsigned long v;
	__asm__("movq %%gs:0x20, %0" : "=r"(v));
	return v;
}

static void up_work(unsigned long pp)
{
	pthread_setspecific(g_up_key, (void *)1);
	g_up(up_flags(pp), NULL, NULL, NULL);
}

static void up_kevent(void **events, int *n)
{
	pthread_setspecific(g_up_key, (void *)1);
	g_up(up_flags(thread_qos()) | 0x00080000, NULL, events, n);
}

static void up_workloop(uint64_t *id, void **events, int *n)
{
	pthread_setspecific(g_up_key, (void *)1);
	g_up(up_flags(thread_qos()) | 0x00480000, id, events, n);
}

static void up_end(void *v)
{
	int n = -1;
	(void)v;
	g_up(up_flags(thread_qos()), NULL, NULL, &n);
}

int host_wq_setup(const struct wq_config *c, wq_up *up)
{
	static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
	struct pthread_workqueue_config p = { c->flags, c->version, up_kevent, up_workloop, up_work, c->serialno, c->label };
	int e = 0;
	pthread_mutex_lock(&lock);
	if (!g_up) {
		e = pthread_key_create(&g_up_key, up_end);
		if (!e)
			g_up = up;
	}
	pthread_mutex_unlock(&lock);
	return e ? e : pthread_workqueue_setup(&p, sizeof p);
}

uint64_t host_counter(void) { return mach_absolute_time(); }

uint32_t host_counter_hz(void)
{
	mach_timebase_info_data_t t;
	mach_timebase_info(&t);
	return (uint32_t)(1000000000ull * t.denom / t.numer);
}

void host_random(void *p, size_t n) { arc4random_buf(p, n); }
uint32_t host_thread_port(void) { return pthread_mach_thread_np(pthread_self()); }

int host_thread_new(struct host_thread *h, uint32_t f, void *(*fn)(void *), void *arg)
{
	static const qos_class_t class[] = { (qos_class_t)0x05 /* maintenance, in the private header */, QOS_CLASS_BACKGROUND, QOS_CLASS_UTILITY, QOS_CLASS_DEFAULT, QOS_CLASS_USER_INITIATED,
		QOS_CLASS_USER_INTERACTIVE };		/* THREAD_QOS_* from 1, one bit each from bit 8 */
	pthread_attr_t at;
	pthread_t p;
	int e = 0;
	pthread_attr_init(&at);
	pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
	pthread_attr_setstacksize(&at, 1 << 20);
	if (f & 0x02000000) {		/* PTHREAD_START_SETSCHED: policy and importance; our own libpthread makes the same flags again */
		struct sched_param s = { .sched_priority = (int)(f & 0xffff) };
		e = pthread_attr_setschedpolicy(&at, f >> 16 & 0xff);
		if (!e)
			e = pthread_attr_setschedparam(&at, &s);
	} else if (f & 0x08000000)	/* PTHREAD_START_QOSCLASS; the low byte is one less than the place in the class */
		e = pthread_attr_set_qos_class_np(&at, class[__builtin_ctz(f >> 8 & 0x3f)], (int8_t)f + 1);
	if (e)
		quit("a thread's scheduling (flags %#x) can not be passed on: error %d", f, e);
	e = pthread_create_suspended_np(&p, &at, fn, arg);
	pthread_attr_destroy(&at);
	if (!e)
		h->port = pthread_mach_thread_np(p);
	return e;
}

void host_thread_go(struct host_thread *h)
{
	kern_return_t k = thread_resume(h->port);
	if (k != KERN_SUCCESS)
		quit("a new thread does not start: error %d", k);
}

int _pthread_workqueue_supported(void);

uint32_t host_thread_facts(uint64_t *main_qos)
{
	__asm__("movq %%gs:0x20, %0" : "=r"(*main_qos));	/* slot 4: libpthread keeps the kernel's answer there for the main thread */
	return (uint32_t)_pthread_workqueue_supported();
}
/* XNU keeps small memory it chose the place for in slots of its own ("guard objects"). For the empty rest of a slot vm_region and its relatives make
 * up an entry, so that nobody maps there: no rights, no possible rights, not inherited, tag 31, no object (vm_map.c,
 * vm_map_region_synthesize_guard_object_hole). A free over that rest is a free over a hole all the same, so here it counts as nothing mapped (B19).
 * Only memory that somebody gave exactly these properties looks the same. */
static bool made_up(uint64_t addr, const vm_region_basic_info_data_64_t *b)
{
	mach_vm_address_t a = addr;
	mach_vm_size_t n = 0;
	natural_t depth = 0;
	vm_region_submap_short_info_data_64_t i;
	mach_msg_type_number_t c = VM_REGION_SUBMAP_SHORT_INFO_COUNT_64;
	if (b->protection || b->max_protection || b->inheritance != VM_INHERIT_NONE || b->reserved)
		return false;
	return mach_vm_region_recurse(mach_task_self(), &a, &n, &depth, (vm_region_recurse_info_t)&i, &c) == KERN_SUCCESS && a <= addr && !i.is_submap &&
		!i.protection && !i.max_protection && i.inheritance == VM_INHERIT_NONE && i.user_tag == VM_MEMORY_GUARD && !i.ref_count && !i.object_id;
}

bool host_region(uint64_t addr, int *prot)
{
	mach_vm_address_t a = addr;
	mach_vm_size_t n = 0;
	vm_region_basic_info_data_64_t i;
	mach_msg_type_number_t c = VM_REGION_BASIC_INFO_COUNT_64;
	mach_port_t object = MACH_PORT_NULL;
	if (mach_vm_region(mach_task_self(), &a, &n, VM_REGION_BASIC_INFO_64, (vm_region_info_t)&i, &c, &object) != KERN_SUCCESS)
		return false;
	if (object != MACH_PORT_NULL)
		mach_port_deallocate(mach_task_self(), object);
	*prot = i.protection;
	return a <= addr && !made_up(addr, &i);	/* the next region above is given when nothing is mapped at addr */
}

uint64_t host_region_end(uint64_t addr)
{
	mach_vm_address_t a = addr;
	mach_vm_size_t n = 0;
	vm_region_basic_info_data_64_t i;
	mach_msg_type_number_t c = VM_REGION_BASIC_INFO_COUNT_64;
	mach_port_t object = MACH_PORT_NULL;
	if (mach_vm_region(mach_task_self(), &a, &n, VM_REGION_BASIC_INFO_64, (vm_region_info_t)&i, &c, &object) != KERN_SUCCESS)
		return 0;
	if (object != MACH_PORT_NULL)
		mach_port_deallocate(mach_task_self(), object);
	return a <= addr && !made_up(addr, &i) ? a + n : 0;
}

bool host_region_inner(uint64_t addr, int *prot)
{
	mach_vm_address_t a = addr;
	mach_vm_size_t n = 0;
	natural_t depth = 8;
	/* The short form: with the long one XNU looks at every page of the whole mapping to count them, about 42 ms for one question in the
	 * shared cache (vm_map_region_recurse_64, look_for_pages; boot g1). The rights are the same in both. */
	vm_region_submap_short_info_data_64_t i;
	mach_msg_type_number_t c = VM_REGION_SUBMAP_SHORT_INFO_COUNT_64;
	if (mach_vm_region_recurse(mach_task_self(), &a, &n, &depth, (vm_region_recurse_info_t)&i, &c) != KERN_SUCCESS || a > addr || i.is_submap || depth < 1)
		return false;		/* depth 0: an entry of the process's own map */
	*prot = i.protection;
	return true;
}

uint64_t host_space(void)
{
	mach_task_basic_info_data_t i;
	mach_msg_type_number_t c = MACH_TASK_BASIC_INFO_COUNT;
	return task_info(mach_task_self(), MACH_TASK_BASIC_INFO, (task_info_t)&i, &c) == KERN_SUCCESS ? i.virtual_size : 0;
}

int host_maps(struct host_map *m, int max)
{
	int n = 0;
	for (mach_vm_address_t a = 0; n < max; n++) {
		mach_vm_size_t s = 0;
		natural_t depth = 0;		/* a shared region is one entry */
		vm_region_submap_short_info_data_64_t i;
		mach_msg_type_number_t c = VM_REGION_SUBMAP_SHORT_INFO_COUNT_64;
		if (mach_vm_region_recurse(mach_task_self(), &a, &s, &depth, (vm_region_recurse_info_t)&i, &c) != KERN_SUCCESS)
			break;
		m[n] = (struct host_map){ a, a + s, i.user_tag };
		a += s;
	}
	return n;
}

uint64_t host_describe(uint64_t at, char *b, size_t n)
{
	mach_vm_address_t a = at;
	mach_vm_size_t s = 0;
	natural_t depth = 8;
	vm_region_submap_short_info_data_64_t i;
	mach_msg_type_number_t c = VM_REGION_SUBMAP_SHORT_INFO_COUNT_64;
	if (mach_vm_region_recurse(mach_task_self(), &a, &s, &depth, (vm_region_recurse_info_t)&i, &c) != KERN_SUCCESS) {
		snprintf(b, n, "nothing");
		return 0;
	}
	if (a > at) {
		snprintf(b, n, "nothing");
		return a;
	}
	snprintf(b, n, "rights %d of %d inherit %u tag %u share %u shadows %u refs %u wired %u%s", i.protection, i.max_protection, i.inheritance, i.user_tag, i.share_mode,
		i.shadow_depth, i.ref_count, i.user_wired_count, i.external_pager ? " file" : "");
	return a + s;
}

int host_pages(struct host_page *m, int max)
{
	int n = 0;
	for (mach_vm_address_t a = 0; n < max;) {
		mach_vm_size_t s = 0;
		natural_t depth = 0;
		vm_region_submap_info_data_64_t i;
		mach_msg_type_number_t c = VM_REGION_SUBMAP_INFO_COUNT_64;
		if (mach_vm_region_recurse(mach_task_self(), &a, &s, &depth, (vm_region_recurse_info_t)&i, &c) != KERN_SUCCESS)
			break;
		if (!i.is_submap && (i.pages_dirtied || i.pages_swapped_out))
			m[n++] = (struct host_page){ a, a + s, i.user_tag, i.pages_dirtied + i.pages_swapped_out };
		a += s;
	}
	return n;
}

int host_unmap(uint64_t addr, uint64_t len) { return munmap((void *)addr, len) ? errno : 0; }

int host_region_call(const void *req, size_t n, void *rep, size_t m)
{
	size_t k = m;
	if (sysctlbyname("machdep.um.a64sr", rep, &k, (void *)(uintptr_t)req, n))
		return errno;
	return k == m ? 0 : G_EINVAL;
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

uint32_t host_task_port(void) { return mach_task_self(); }
int host_page_query(uint64_t at, uint32_t n, uint32_t *out)
{
	mach_vm_size_t c = n;
	const kern_return_t kr = mach_vm_page_range_query(mach_task_self(), at, (mach_vm_size_t)n * 4096, (mach_vm_address_t)out, &c);
	return kr ? kr : c == n ? KERN_SUCCESS : KERN_FAILURE;
}
int host_protect(uint64_t addr, uint64_t len, int prot) { return mprotect((void *)addr, len, prot) ? errno : 0; }
bool host_setid(void) { return issetugid() != 0; }
bool host_sandboxed(void) { return sandbox_check(getpid(), NULL, 0) != 0; }

int host_quarantined(int fd)
{
	enum { ENTRY_NONE = 93, NOT_SUPPORTED = 45 };	/* ENOATTR, ENOTSUP: a file system without attributes */
	static const volatile uint32_t none;
	const uint64_t a[8] = { (uint64_t)fd, (uint64_t)"com.apple.quarantine" };	/* fgetxattr, no buffer: only its size */
	uint64_t r[2];
	int e = host_call(235, a, r, &none);
	return !e ? 1 : e == ENTRY_NONE || e == NOT_SUPPORTED ? 0 : -1;
}

bool host_own_path(char path[1024])
{
	char p[1024];
	uint32_t n = sizeof p;
	_Static_assert(PATH_MAX == 1024, "realpath writes PATH_MAX bytes");
	return !_NSGetExecutablePath(p, &n) && realpath(p, path);
}

bool host_fd_path(int fd, char path[1024]) { return fcntl(fd, F_GETPATH, path) != -1; }

void host_facts(struct host_facts *f)
{
	struct timeval t = { 0, 0 };
	size_t l = sizeof f->ncpu, m = sizeof f->memsize, b = sizeof t, p = sizeof f->mutex_policy;
	f->cont_base = mach_continuous_time() - mach_absolute_time();
	if (g_started) {	/* a sandbox may refuse the questions. The native commpage has the same numbers (osfmk/i386/cpu_capabilities.h) */
		const uint64_t cp = 0x7fffffe00000;	/* _COMM_PAGE64_BASE_ADDRESS */
		pthread_mutexattr_t at;
		int policy = 0;
		f->ncpu = *(const volatile uint8_t *)(cp + 0x36);	/* _COMM_PAGE_LOGICAL_CPUS */
		f->memsize = *(const volatile uint64_t *)(cp + 0x38);	/* _COMM_PAGE_MEMORY_SIZE */
		f->boot_usec = *(const volatile uint64_t *)(cp + 0xc8);	/* _COMM_PAGE_BOOTTIME_USEC */
		/* Our own libpthread got the policy when it registered: 1 fair share, 3 first fit. Apple's arm64 one takes 1, and 0 or 3 for first fit.
		 * Bits 8 and 9 (how locks wait) do not come through; this kernel sets them only from a boot-arg. */
		if (!f->ncpu || !f->memsize || !f->boot_usec || pthread_mutexattr_init(&at) || pthread_mutexattr_getpolicy_np(&at, &policy))
			quit("this process does not know how many CPUs, how much memory, since when, or how locks wait");
		pthread_mutexattr_destroy(&at);
		f->mutex_policy = (uint32_t)policy;
		return;
	}
	if (sysctlbyname("hw.ncpu", &f->ncpu, &l, NULL, 0) || sysctlbyname("hw.memsize", &f->memsize, &m, NULL, 0)
		|| sysctlbyname("kern.boottime", &t, &b, NULL, 0))
		quit("the kernel does not say how many CPUs, how much memory or since when (errno %d)", errno);
	f->boot_usec = (uint64_t)t.tv_sec * 1000000 + (uint64_t)t.tv_usec;
	if (sysctlbyname("kern.pthread_mutex_default_policy", &f->mutex_policy, &p, NULL, 0))
		f->mutex_policy = 0;
}
