/* Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * Neutral arm64 engine interface: the rest of a64run knows nothing about the translator behind it.
 * Guest addresses are host addresses. One engine per process, one a64_cpu per guest thread. */
#ifndef A64_ENGINE_H
#define A64_ENGINE_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

struct a64_regs {
	uint64_t x[31], sp, pc;
	uint32_t nzcv; /* as in PSTATE: bits 31..28, DIT (24) and SSBS (12) */
	uint32_t fpcr, fpsr, pad;
	_Alignas(16) uint8_t v[32][16];
};

/* Per-process pointer authentication keys: IA, IB, DA, DB, GA; low half first. */
struct a64_pac_keys {
	uint64_t k[5][2];
};

enum a64_stop {
	A64_NONE,
	A64_SVC,	/* pc is after the svc, arg = immediate */
	A64_BRK,	/* pc is at the brk, arg = immediate */
	A64_KICK,	/* a64_kick was called; registers are exact */
	A64_FAULT,	/* data access refused: pc at the instruction, addr = address, arg = 1 for a write */
	A64_FETCH,	/* no executable guest mapping at pc (addr). A pointer whose check failed also ends here or in FAULT. */
	A64_UNDEF,	/* unknown instruction: pc at it, arg = the word. Never skipped. */
};

struct a64_event {
	enum a64_stop why;
	uint32_t arg;
	uint64_t addr;
	int sig, code;	/* FAULT: signal and si_code the kernel gave for it; 0 when the address was refused before the access */
};

struct a64_cpu;

/* may_exec: is [addr, addr+4) in a guest mapping that XNU mapped executable? Asked before code is read. */
struct a64_config {
	bool (*may_exec)(uint64_t addr);
	uint64_t (*counter)(void);	/* CNTVCT_EL0 */
	uint32_t counter_hz;
	struct a64_pac_keys keys;
	size_t code_cache_bytes;
	void *code_at;			/* readable, writable and executable memory for all generated code; NULL: the engine allocates it */
	size_t code_size;
	void (*stuck)(unsigned seconds, uint64_t tpidrro);	/* a thread has not come out of translated code for so long; asked for once a second */
	bool count_blocks;	/* for a64_count_parts */
	bool pac_off;	/* the four address keys are off: signing and checking do nothing */
	bool (*read_code)(uint64_t addr, void *to, size_t n);	/* where arm64 code is read, after may_exec or page_ok; NULL: in guest memory */
	bool keep;	/* note what is needed to save translations (a64_saved_make) */
	void (*saved_wanted)(uint64_t pc);	/* this block is not there: called on the thread that needs it, without any lock of the engine; may call a64_saved_attach */
	void (*saved_made)(uint64_t pc, unsigned why);	/* for measuring, or NULL: this block was translated, why no file served it (save_reasons); with the engine's lock, it only counts */
	size_t saved_space;	/* address space for the code of mapped files (a64_saved_attach with a map) */
	bool (*sum_known)(uint64_t page, uint8_t sum[32], uint64_t *list);	/* SHA-256 of a page after page_ok, if it was kept and still counts */
	void (*sum_keep)(uint64_t page, const uint8_t sum[32], uint64_t list);
	bool (*page_ok)(uint64_t page);	/* like may_exec, for a whole 4 KiB page that saved code was made from; false has no other effect */
#ifdef A64_PAGES	/* only with engine/pages.patch */
	struct a64_pages *pages;	/* pages.h: where guest memory is; NULL: guest addresses are host addresses. Not together with saved translations */
#endif
};

struct a64_stats {
	uint64_t blocks, guest_insns, code_bytes, translate_ns, cleared;	/* cleared: how often the full code cache was emptied */
	uint64_t largest_block;		/* bytes */
};

/* Install the host fault handler (calling a64_host_fault) before a64_engine_init: the engine may put its own in front. */
/* 0, or the error of the one request for code memory; a64_refused then names the call. Nothing else is tried. */
extern const char *a64_refused;
int a64_engine_init(const struct a64_config *cfg);
struct a64_cpu *a64_cpu_new(void);
void a64_cpu_free(struct a64_cpu *cpu);
void a64_run(struct a64_cpu *cpu, struct a64_event *ev);
void a64_get_regs(struct a64_cpu *cpu, struct a64_regs *r);
void a64_set_regs(struct a64_cpu *cpu, const struct a64_regs *r);
uint64_t *a64_x(struct a64_cpu *cpu);		/* x0..x30, valid between two a64_run */
uint64_t *a64_pc(struct a64_cpu *cpu);
void a64_set_carry(struct a64_cpu *cpu, bool carry);
void a64_set_tpidrro(struct a64_cpu *cpu, uint64_t value);
uint64_t *a64_tpidr(struct a64_cpu *cpu);	/* TPIDR_EL0, valid between two a64_run */
void a64_clear_exclusive(struct a64_cpu *cpu);
void a64_kick(struct a64_cpu *cpu);		/* any thread, also from a signal handler */
/* Every thread is taken out of translated code, fn sees each one's pc and may change it, then all go on. Not from inside a64_run. */
void a64_visit(void (*fn)(uint64_t *pc));
void a64_code_memory(uint64_t *at, size_t *len);	/* where all generated code is */
void a64_invalidate(uint64_t addr, size_t len);	/* all threads: code in the range is translated again */
void a64_get_stats(struct a64_stats *s);
struct a64_part {	/* figures of the blocks with pc in [lo, hi); pages: 16 KiB of guest code; host: blocks that call a helper; links to the same page and elsewhere */
	uint64_t lo, hi, blocks, insns, bytes, ns, pages, host, links_in, links_out, cross;	/* cross: blocks that run into the next page */
};
void a64_count_parts(struct a64_part *p, size_t n);	/* only with a64_config.count_blocks; a block belongs to the first part that fits */
/* Saved translations. An image: guest addresses in a file are kept relative to base; [lo, hi) is its code. all_lo, all_hi: what it is a part of (the
 * whole shared cache), else the same; an address in there that is not known as one keeps a block out. key: the file's name, and in it. */
struct a64_saved_image { uint64_t base, lo, hi, all_lo, all_hi; uint8_t key[32]; };
struct a64_saved_made { uint64_t blocks, kept_out, units, too_large; bool damaged; char why[200]; };	/* too_large: no file, it would have more code than one may have. why: the reasons and how often, as text */
struct a64_saved_use { uint64_t units, blocks, bytes, dropped, ns, no_page, other_page, bad, no_room, hashed, known, freed, waiting, waiting_bytes, again, closes, close_ns, close_most, gives, give_ns, give_most, links, opens, open_ns, open_most, open_over, load_most, load_over, close_over, give_over, asked, give_own_most, give_own_over, part[4], own, faults; };	/* part: of ns, a loaded unit's record read, its arm64 pages compared, its code copied, the rest; own, faults: processor time and page faults of all, only with saved_made */
void a64_hash(const void *p, size_t n, uint8_t hash[32]);	/* SHA-256 */
/* The blocks in [lo, hi) translated here that a file may hold, by address; damaged: lo of the images there of whose files a unit was. Both for free().
 * False: another thread keeps the engine's lock. */
struct a64_saved_new { uint64_t pc; uint32_t bytes; };
struct a64_saved_list { struct a64_saved_new *block; size_t n; uint64_t *damaged; size_t n_damaged; };
bool a64_saved_here(uint64_t lo, uint64_t hi, struct a64_saved_list *l);
void a64_translate(struct a64_cpu *cpu, uint64_t pc);	/* the block at pc, without running it */
void a64_saved_config_for(bool pac_off, uint32_t hz, uint8_t hash[32]);
void a64_saved_config(uint8_t hash[32]);	/* of everything given to the engine that changes the code it makes */
/* The file, in memory until done is called, serves this image from now on. NULL, or why it does not (done was called). */
void a64_saved_keep(const struct a64_saved_image *im);	/* blocks of it are noted for saving, until a64_saved_detach */
/* map: only for a file that nobody can change or cut short any more, which the caller has checked: its code runs from the file. `map` maps
 * code_size bytes from code_from on at `code`, shared, to be read and executed, never written, and memory of our own at `table`; false: neither.
 * It is called before a64_saved_attach returns, `unmap` later; that leaves the address space reserved. NULL: the file's code is copied. */
struct a64_saved_map {
	bool (*map)(void *arg, void *code, uint64_t code_from, uint64_t code_size, void *table, uint64_t table_size);
	void *arg;
	void (*unmap)(void *at, uint64_t size);
	bool *fine;	/* set when the file itself is in order, also if it is then not used */
};
const char *a64_saved_attach(const struct a64_saved_image *im, const void *file, size_t size, void (*done)(const uint8_t *, size_t), const struct a64_saved_map *map);
void a64_saved_space(uint64_t *at, size_t *len);	/* where such code is; 0, 0: nowhere */
void a64_saved_detach(uint64_t lo, uint64_t hi);
/* a64_saved_make: a file with what was translated here and is not in the n old ones; they stay as they are. NULL: fewer than `least` bytes of new
 * code (but a first file is always made), or not possible.
 * a64_saved_join: a file with everything that is in order in the old ones, to take their place; nothing new. NULL: none is damaged and it is
 * not a `must`; or made->damaged or `must`, and it is not possible. For free(). */
struct a64_saved_file { const void *at; size_t size; };
uint8_t *a64_saved_make(const struct a64_saved_image *im, const struct a64_saved_file *old, size_t n, uint64_t least, size_t *size, struct a64_saved_made *made);
uint8_t *a64_saved_join(const struct a64_saved_image *im, const struct a64_saved_file *old, size_t n, bool must, size_t *size, struct a64_saved_made *made);
const char *a64_saved_check(const void *file, size_t size, const uint8_t key[32]);	/* the whole file, code included; NULL: it is in order */
bool a64_saved_figures(struct a64_saved_use *u);
bool a64_code_at(uint64_t host, uint64_t *pc);	/* is this host address inside a translated block, and which; slow, for measuring */
/* Around fork(): before in the parent, after in both (child = true in the child). */
void a64_fork_before(void);
void a64_fork_after(bool child);
/* Called from the host's SIGSEGV/SIGBUS handler. True: it was a guest access, *ucontext was changed so that the
 * access ends and a64_run returns A64_FAULT; just return from the handler. */
bool a64_host_fault(int sig, int code, uint64_t addr, void *ucontext);
/* Sign or check a pointer as the program's own PAC and AUT instructions do; both give it back as it is when pac_off is set.
 * A failed check returns an address that no access or branch can use. */
enum a64_key { A64_IA, A64_IB, A64_DA, A64_DB };
uint64_t a64_sign(uint64_t ptr, enum a64_key key, uint64_t modifier);
uint64_t a64_auth(uint64_t ptr, enum a64_key key, uint64_t modifier);
/* Read or write guest memory from the system call layer without risk: false = refused. */
bool a64_copy_in(void *to, uint64_t addr, size_t n);
bool a64_copy_out(uint64_t addr, const void *from, size_t n);
int a64_cas4(uint64_t addr, uint32_t expected, uint32_t desired);	/* 0 = exchanged, 1 = refused, 2 = another value was there */
/* *ev = the program's own fault for the access of these three that was refused just now. */
void a64_refused_event(struct a64_event *ev, uint64_t addr, bool write);

#ifdef __cplusplus
}
#endif
#endif
