/* Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * a64run: shared parts of the program. run.c = threads, signals, main loop; mem.c = guest mappings and the signature rule;
 * macho.c = loader; arm.c = commpage and machine facts;
 * host_darwin.c = the product's way to XNU; host_linux.c = a test stand-in that knows only the calls of our own tests. */
#ifndef A64_RUN_H
#define A64_RUN_H
#include "engine.h"

#define GPAGE 0x4000ull			/* page size an arm64 program is told */
#define GROUND(n) (((n) + GPAGE - 1) & ~(GPAGE - 1))

/* Darwin constants, the same on both sides */
enum { G_PROT_WRITE = 2, G_PROT_EXEC = 4, G_MAP_SHARED = 1, G_MAP_PRIVATE = 2, G_MAP_FIXED = 0x10, G_MAP_JIT = 0x800, G_MAP_ANON = 0x1000 };
enum { G_EPERM = 1, G_EINTR = 4, G_ENOMEM = 12, G_EFAULT = 14, G_EINVAL = 22, G_EAGAIN = 35, G_ENOSYS = 78 };
enum { G_SIGILL = 4, G_SIGTRAP = 5, G_SIGABRT = 6, G_SIGKILL = 9, G_SIGBUS = 10, G_SIGSEGV = 11, G_SIGSTOP = 17 };
enum { G_SA_ONSTACK = 1, G_SA_RESETHAND = 4, G_SA_NODEFER = 0x10, G_SA_SIGINFO = 0x40, G_SA_RESTART = 2 };

/* run.c */
struct image {
	uint64_t entry, header, lo, hi, dev, ino;
	uint64_t stack;			/* the main stack's size as LC_MAIN asks for it; 0: the limit decides */
	uint32_t sig, sig_size;		/* by exec: where its signature lies, after the slice's start */
	bool entry_is_main, arm64e;
	int saved;			/* which saved translations it may use, SAVE_... */
	bool no_dyld_names;		/* DYLD_ variables are not for this program */
	char dyld[256];			/* the program asks for this dynamic linker; empty = none */
};
extern bool g_trace, g_check, g_jit;	/* g_jit: -J, no rule at all for generated code, own tests only */
extern bool g_stats;			/* -s: figures at the end */
extern bool g_makes;			/* -G: the program may make code in MAP_JIT memory */
extern const char *g_path;
extern bool g_exact;			/* -K */
bool signs_pointers(bool arm64e);	/* does this program's code really sign and check pointers? The one place that decides it */
void say(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
_Noreturn void quit(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

extern bool g_started;			/* exec started a64run for this process's own program (um_a64exec): the kernel has judged it, there are no options */

/* mem.c; all return 0 or a Darwin error number */
void mem_init(void);
/* Around each change of the program's memory and its entry in the lists here; fork waits until none is half done. */
void mem_enter(void);
void mem_leave(void);
void mem_fork_before(void);		/* before the engine's locks; then mem_fork_locks after them */
void mem_fork_locks(void);
void mem_fork_after(bool child);
void mem_fork_made(void);		/* in the child, last: does it still have the right to run the code the program made? */
int mem_map(uint64_t *addr, uint64_t len, int prot, int flags, int fd, uint64_t off);
int mem_protect(uint64_t addr, uint64_t len, int prot);
int mem_unmap(uint64_t addr, uint64_t len);
bool mem_may_exec(uint64_t addr);
void mem_inherit(uint64_t at, uint64_t len, int how);	/* what a child gets of this range */
extern _Atomic uint64_t g_pages_asked;	/* pages the kernel was asked about before their first translation */
/* A file's signature was registered with the kernel: slice = its start in the file, blob = the signature's place after that.
 * Without this no code of the file is mapped. */
struct code_id { int type; uint8_t cdhash[20]; uint32_t at, size; };	/* the signature the kernel holds: hash algorithm, hash of its code directory; and where it lies in the slice */
const char *sig_check(int fd, uint64_t at, uint64_t size, uint64_t end, bool *k16, const struct code_id *kernel, struct code_id *file);
void mem_signed(int fd, uint64_t slice, uint64_t blob, uint64_t blob_size);
void mem_ours(uint64_t at, uint64_t len, bool strict);	/* the translated code is here: the program may not change this memory; strict: the program may run signed code only */
/* mincore: the kernel answers for each 4 KiB, an arm64 program wants one byte for each 16 KiB. What an arm64 kernel would say about one page:
 * - in core, referenced, modified, copied: the page is, when any part of it is;
 * - paged out: only when no part is in core, for one page is never both;
 * - anonymous: only when all parts are. The kernel says it for every page without a file, also for one that is not mapped, so the unmapped rest of a
 *   block does not hide a file, and one part with a file is a page with a file. */
static inline uint8_t mincore16(const uint8_t p[4])
{
	enum { INCORE = 1, REFERENCED = 2, MODIFIED = 4, PAGED_OUT = 0x20, COPIED = 0x40, ANONYMOUS = 0x80 };
	const uint8_t any = p[0] | p[1] | p[2] | p[3], all = p[0] & p[1] & p[2] & p[3];
	return (uint8_t)((any & (INCORE | REFERENCED | MODIFIED | COPIED)) | (any & INCORE ? 0 : any & PAGED_OUT) | (all & ANONYMOUS));
}

/* The same for the dispositions of mach_vm_page_range_query (VM_PAGE_QUERY_PAGE_*, vm_statistics.h). Present, fictitious, referenced, dirty, copied,
 * external, tainted, no execute: when any part is. Paged out: only when no part is present. Speculative, validated, reusable: when all parts that
 * are present are; a part that is not in memory does not count against it. */
static inline uint32_t query16(const uint32_t p[4])
{
	enum { PRESENT = 1, PAGED_OUT = 0x10, OF_ALL = 0x40 | 0x100 | 0x800 };
	uint32_t any = 0, all = OF_ALL;
	for (int i = 0; i < 4; i++) {
		any |= p[i];
		if (p[i] & PRESENT)
			all &= p[i];
	}
	return any & PRESENT ? (any & ~(uint32_t)(OF_ALL | PAGED_OUT)) | all : any;
}

void mem_ours_saved(uint64_t at, uint64_t len);	/* and here the code of saved files; len 0: nowhere */
void mem_not_ours(uint64_t at, uint64_t len);	/* stops when the program's range touches it */
void mem_adopt(uint64_t at, uint64_t len, uint64_t code);	/* the kernel mapped this segment at exec; code: so many bytes of it are the file's code */
void mem_known(uint64_t dev, uint64_t ino, uint64_t slice, uint64_t blob, uint64_t blob_size);	/* and accepted this signature */
void mem_opened(int fd, bool cut);	/* the program got this file descriptor from an open call; cut: with O_TRUNC */
void mem_say_search(void);		/* -c: what the search for writable descriptors cost */
void mem_truncated(const char *path);	/* the program changed the file's length by its path */
/* The Mach memory traps with 16 KiB rules; false = not one of them, or not about this process */
void mem_received(int nr, const uint64_t a[8], uint32_t result);	/* after a message call that was made */
void mem_events(uint64_t list, int n);					/* events the kernel gave to the program */
/* -t only: a map call as the program made it, and the answer */
struct map_line {
	uint32_t id;			/* Mach message, 0: the trap itself */
	bool seen, unread, done;	/* it is a map call; its address could not be read; the message's answer was read */
	uint64_t asked, got, size, mask;
	uint32_t flags, kr;
};
/* line: NULL without -t */
bool mem_trap(int nr, const uint64_t a[8], uint64_t r[2], const volatile uint32_t *pending, bool *skipped, struct map_line *line);

void mem_region(uint64_t lo, uint64_t hi, bool code);	/* the kernel's list of the shared region says so */

void mem_say_pages(void);
extern _Thread_local struct call_now { int nr; uint64_t a[8]; } t_now;	/* the call this thread is in, or its last one; only with -c */
bool mem_sum_known(uint64_t page, uint8_t sum[32], uint64_t *list);
void mem_sum_keep(uint64_t page, const uint8_t sum[32], uint64_t list);
bool mem_page_ok(uint64_t page);		/* may the 4 KiB page run now, and is it not code the program made; asks the kernel as mem_may_exec does */

/* save.c: saved translations */
bool save_option(char which, const char *value);	/* -A, -L, -X */
bool save_wanted(void);
size_t save_space(void);	/* address space that the engine reserves for the code of mapped files; 0: none are mapped */
void save_code(int fd, uint64_t at, uint64_t len, uint64_t off, uint64_t slice, const struct code_id *id);	/* this code was mapped from a signed file */
void save_region(uint64_t start, uint64_t lo, uint64_t hi, const char *program, uint64_t slice);	/* the shared cache starts at start and has code in [lo, hi) */
void save_stretch(uint64_t pc);	/* the block at pc is not there: is there a file for its part of the shared cache? */
#ifdef A64_SAY_TIME
void save_missing(uint64_t pc);	/* save_stretch, and notes for save_made whose code it is */
void save_made(uint64_t pc, unsigned why);
struct a64_saved_use;
size_t save_made_text(char *b, size_t size, const struct a64_saved_use *u);	/* what was translated here, by source and reason, and where the time for units went */
#endif
void save_fork_before(void);
void save_fork_after(bool child);
void save_leaving(uint64_t lo, uint64_t hi);	/* before its blocks are dropped: the last chance for a hint */
void save_left(void);		/* writes it, when no lock is held */
void save_gone(uint64_t lo, uint64_t hi);	/* what was code there is not any more */
/* Which a program may use, by the flags of its signature. The hardened runtime and CS_RESTRICT are on every program of Apple's when it runs (the kernel
 * sets them): only from the one fixed folder, whatever a64run was told. Hard, kill, signed pages only, library validation: nothing. */
enum { SAVE_ANY, SAVE_FIXED, SAVE_NOTHING };
#define SAVE_FOLDER "/private/var/db/xnu-um/a64sys"
#define HINT_FOLDER "/private/var/db/xnu-um/a64-hints"
int save_kind(int kind, uint32_t flags);
int save_by_exec(void);
void save_start(bool signs, int kind);
int save_open(int d, const char *name, int flags, bool hint);
bool save_helper(void);		/* is there a folder to write to */
void save_what(uint8_t what[32], const struct code_id *id, uint64_t slice, uint64_t off);
void save_name(uint8_t key[32], const uint8_t what[32], bool signs);
#define SAVE_PIECES 8		/* files of one image */
#define SAVE_STRETCH (4u << 20)	/* the shared cache is one image for each so many bytes of its addresses */
bool save_fits(size_t size);	/* may this process write a file of this size */
unsigned save_pieces(const uint8_t key[32]);	/* how many there are */
bool save_put(const uint8_t key[32], unsigned pieces, bool all, const uint8_t *p, size_t size);
bool save_find(const uint8_t what[32], bool region, uint32_t first, uint64_t *lo, uint64_t *hi);
enum save_end { SAVE_NEW, SAVE_JOINED, SAVE_NOTHING_NEW, SAVE_TOO_LARGE, SAVE_NO_JOIN };
uint8_t *save_translate(const uint32_t *starts, size_t n, unsigned pieces, bool joined, size_t *size, enum save_end *end);

/* help.c: the root helper for saved translations */
void hint_folder(const char *dir);	/* -H */
bool hint_wanted(void);
bool hint_there(void);
void hint_fixed(void);			/* no other folder than HINT_FOLDER */
#ifndef STARTS			/* less only in a test */
#define STARTS 65536		/* block starts of one hint: this is what bounds a worker. More of them are more hints */
#endif
void hint_write(const char *path, uint64_t slice, uint64_t off, const struct code_id *id, const uint8_t what[32], bool region, bool signs, const uint32_t *starts, size_t n);
void keeper(void);			/* -F; returns only in a worker */
bool worker(void);
bool worker_signs(void);
bool worker_read(uint64_t addr, void *to, size_t n);
void worker_map(void);
_Noreturn void worker_run(void);
void save_end(bool figures);
void save_more_threads(void);	/* each thread that the program made: hints of a program that never ends */
void save_exec(void);		/* another program is about to take this process: the hints that save_end would leave */

/* region.c */
extern bool g_region;			/* -R */
void region_enter(int fd, uint64_t slice, bool arm64e);
struct um_a64_who;
struct um_a64_file;
const struct um_a64_who *region_who(char **apple);	/* did exec start us, and what does it tell us? NULL: by hand. Before anything of the process is used */
bool region_in(void);
uint64_t region_at(void);			/* the start of the cache in it, 0 if there is none */
uint64_t region_size(void);			/* of its addresses, filled or not. Known after region_who */
void region_program(int fd, uint64_t slice);	/* by exec: whose region it is, for hints */
void region_keys(struct a64_pac_keys *k);
int region_check(uint64_t out);
int region_list(void);		/* for the helper's worker: the kernel's list, no answer for a program */
int region_map(const uint64_t a[4]);

/* macho.c */
enum { M_PROGRAM = 2, M_DYLD = 7 };
void macho_load(const char *path, uint32_t type, struct image *im);
void macho_code(int fd, const char *path, uint64_t slice, uint64_t off);	/* for the helper: only the code at off, checked and mapped as always */
void macho_adopt(const struct um_a64_file *f, uint32_t type, struct image *im);	/* it is mapped already, by the kernel */
void macho_saved(const struct um_a64_file *f, const char *path, const struct image *im);	/* then: its code on the list for saved translations */

/* static/entry/entry.c, in the static a64run only: one entry into the app sandbox */
#ifdef A64_STATIC
extern bool g_entry_waits;		/* the program belongs into the app sandbox and is not proven to be in it */
void entry_begin(const struct image *dyld);
void entry_look(void);			/* the program has stopped, nothing is done for it yet */
void entry_call(const uint64_t a[8], int e);	/* its call 381 returned e */
void entry_code(uint64_t addr);		/* code is about to be read for the first time */
#else
enum { g_entry_waits = 0 };
static inline void entry_begin(const struct image *dyld) { (void)dyld; }
static inline void entry_look(void) { }
static inline void entry_call(const uint64_t a[8], int e) { (void)a, (void)e; }
static inline void entry_code(uint64_t addr) { (void)addr; }
#endif

/* proc.c; exec and spawn return like host_call */
void proc_setup(int nopts, char **opts);	/* the options a64run was started with: the programs it starts get the same */
void proc_no_self(void);
int proc_exec(const uint64_t a[8], uint64_t r[2], const volatile uint32_t *pending);
int proc_spawn(const uint64_t a[8], uint64_t r[2], const volatile uint32_t *pending);
const char *proc_env(const char *s, bool no_dyld_names);	/* an environment string as the program must see it; NULL = not at all */
bool dyld_names_off(uint32_t flags, uint32_t platform);	/* from a code directory */
const char *rights_missing(uint32_t mode, bool other_user, bool other_group, const uint32_t *index, uint32_t n);

/* arm.c */
extern struct host_facts g_facts;
void arm_setup(void);
#define ARM_PFZ 0xFFFFF7000ull	/* start string pfz= */
bool arm_pfz(struct a64_cpu *cpu, struct a64_event *ev);
bool arm_sysctl(int nr, const uint64_t *a, int *e);

/* prof.c: measuring, only with -P or -M */
extern bool g_prof, g_memcheck;
void prof_kinds(void);
void prof_start(void);
void prof_point(const char *what);
void prof_before(const uint64_t *x);
void prof_after(void);
void prof_end(const struct image *im, const struct image *dy);

/* place.c: measuring, only with -U or in the measuring build */
extern bool g_places;
struct host_map { uint64_t lo, hi; uint32_t tag; };
struct host_page { uint64_t lo, hi; uint32_t tag, dirty; };	/* dirty: this process's own 4 KiB pages in it, those in the compressor too */
void place_error(int nr, int e, const uint64_t a[8]);	/* the program's system call has failed */
void place_fork_before(void);
void place_fork_after(bool child);
bool guest_memory(uint64_t a);	/* does it belong to the program and not to a64run */
bool mem_owns(uint64_t a);
void guest_stack(uint64_t *c, int n);	/* as guest_callers, n of them */
void place_before(void);
void place_after(int nr, uint32_t id);
void place_request(int nr, uint32_t id, uint64_t at, uint64_t len, const bool own[2]);
void place_failed(int nr, uint32_t id, uint64_t at, uint64_t len);
void place_end(void);
void place_note(int nr, uint32_t id, uint64_t at, uint64_t len, uint64_t to, uint64_t n);	/* a free or protect as asked, and as passed on */
void place_short(uint64_t k, int nr, uint32_t id, uint64_t at, uint64_t len, uint64_t lo, uint64_t end, uint64_t hi);
void place_on(uint64_t program, uint64_t cache);
uint64_t free_end(uint64_t lo, uint64_t hi);	/* place.c; not a measurement: every free asks it, and madvise */
uint64_t mem_shortened(void);		/* how many frees were made shorter */
uint64_t mem_advice(uint64_t at, uint64_t len);	/* how much of a madvise to pass on; never more than len */
uint64_t mem_advised(void);		/* how many of them were made shorter */
void place_last(uint64_t far);		/* after a deadly signal: the last of them that touched the 16 KiB page of far */
void guest_callers(uint64_t c[4]);	/* of the call the program is making now */

/* host_*.c */
uint64_t host_space(void);	/* how much address space is mapped */
int host_maps(struct host_map *m, int max);	/* the process's mappings in rising order */
uint64_t host_describe(uint64_t a, char *b, size_t n);	/* what is mapped at a, as text; returns where that ends, 0: nothing from a on */
int host_pages(struct host_page *m, int max);	/* the same with their pages, without shared regions; slow */
int host_call(uint64_t nr, const uint64_t a[8], uint64_t r[2], const volatile uint32_t *pending); /* 0, error, or -1 = signal first */
int call_now(uint64_t nr, const uint64_t a[8], uint64_t r[2]);	/* run.c: made in any case; a signal that waits is delivered after it. Never -1 */
void host_trap(int nr, const uint64_t a[8], uint64_t r[2], const volatile uint32_t *pending, bool *skipped);
int host_mmap(uint64_t *addr, uint64_t len, int prot, int flags, int fd, uint64_t off);
int host_reserve(uint64_t hint, uint64_t len, uint64_t align, uint64_t *addr);
int host_sign_flags(uint32_t *flags); /* our own signing flags (csops, read only) */
int host_mark_hard(uint32_t *before, uint32_t *after); /* csops on ourselves only; the signing flags around it */
int host_claim(uint64_t addr, uint64_t len); /* reserve exactly this range; error if any of it is in use */
int host_register_code(int fd, uint64_t slice, uint32_t off, uint32_t size, uint64_t *end, struct code_id *id); /* end = first byte the kernel does not check */
#define NFIG 6
void host_figures(const char *names[NFIG], int64_t v[NFIG]); /* page faults and the kernel's page check counters; -1 = not there */
uint64_t host_counter(void);
uint32_t host_counter_hz(void);
void host_random(void *p, size_t n);
uint32_t host_thread_port(void);
/* A thread that is made but does not run before host_thread_go. sched = a guest's bsdthread_create flags: scheduling of the new thread. */
struct host_thread { uint32_t port; void *gate; };
int host_thread_new(struct host_thread *h, uint32_t sched, void *(*fn)(void *), void *arg);
void host_thread_go(struct host_thread *h);
/* What the kernel told this process's own libpthread: features (the result), the main thread's priority */
uint32_t host_thread_facts(uint64_t *main_qos);
uint32_t host_task_port(void);
/* Workqueue threads. up: the kernel gave this thread work; flags as the kernel's (WQ_FLAG_THREAD_*), id = the workloop's number or NULL, events and n
 * in and out, NULL when there are none. n = -1: the thread is about to end. Called on the workqueue thread itself. */
typedef void wq_up(uint32_t flags, const uint64_t *id, void **events, int *n);
struct wq_config { uint32_t version, flags; uint64_t serialno, label; };	/* struct workq_dispatch_config */
int host_wq_setup(const struct wq_config *c, wq_up *up);
int host_page_query(uint64_t at, uint32_t n, uint32_t *out);	/* mach_vm_page_range_query for n pages of 4 KiB: 0 or its error */
bool host_region(uint64_t addr, int *prot);	/* is something mapped there, and with which protection */
uint64_t host_region_end(uint64_t addr);	/* first byte after that; 0 when nothing is there */
int host_protect(uint64_t addr, uint64_t len, int prot);
int host_unmap(uint64_t addr, uint64_t len);
bool host_region_inner(uint64_t addr, int *prot);	/* the protection of a page inside a shared region; false: not there, or something else is mapped over it */
int host_region_call(const void *req, size_t n, void *rep, size_t m);	/* machdep.um.a64sr */
struct host_facts { uint32_t ncpu, mutex_policy; uint64_t memsize, boot_usec, cont_base; };
void host_facts(struct host_facts *f);	/* started by exec: read from memory, the kernel is not asked */
bool host_fd_path(int fd, char path[1024]);
bool host_own_path(char path[1024]);	/* the file a64run itself was started from */
bool host_exec_told(char **apple);	/* do the kernel's strings say that exec's page is there */
const char *host_exec_path(char **apple);	/* the started program's path, from the kernel's strings; NULL = not there */
const char *host_exec_string(char **apple, const char *key);	/* the first of the kernel's strings that begins with key ("name="), whole; NULL = not there */
bool host_sandboxed(void);
bool host_setid(void);	/* did exec give this process other rights than its caller has */
int host_quarantined(int fd);	/* has the file the attribute com.apple.quarantine: 1 yes, 0 no, -1 the kernel does not say */
int host_sig(int guest);	/* number of a guest signal on this host */
int guest_sig(int host);
#endif
