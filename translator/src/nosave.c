/* Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * In place of save.c and help.c in a build without saved translations (Makefile, SAVED=0): every program translates its code itself. No folder is
 * looked at, no hint is written, there is no helper, and the options for them end a64run with a message. */
#include "run.h"

static _Noreturn void not_here(const char *option) { quit("-%s: this a64run is built without saved translations", option); }

bool save_option(char which, const char *value)
{
	(void)value;
	not_here((const char[2]){ which, 0 });
}
void hint_folder(const char *dir)
{
	(void)dir;
	not_here("H");
}
void keeper(void) { not_here("F"); }

bool save_wanted(void) { return false; }
bool hint_wanted(void) { return false; }
size_t save_space(void) { return 0; }
int save_kind(int kind, uint32_t flags) { return (void)kind, (void)flags, SAVE_NOTHING; }
int save_by_exec(void) { return SAVE_NOTHING; }
void save_start(bool signs, int kind) { (void)signs, (void)kind; }
int save_open(int d, const char *name, int flags, bool hint) { return (void)d, (void)name, (void)flags, (void)hint, -1; }
void save_code(int fd, uint64_t at, uint64_t len, uint64_t off, uint64_t slice, const struct code_id *id) { (void)fd, (void)at, (void)len, (void)off, (void)slice, (void)id; }
void save_region(uint64_t start, uint64_t lo, uint64_t hi, const char *program, uint64_t slice) { (void)start, (void)lo, (void)hi, (void)program, (void)slice; }
void save_stretch(uint64_t pc) { (void)pc; }
void save_fork_before(void) {}
void save_fork_after(bool child) { (void)child; }
void save_leaving(uint64_t lo, uint64_t hi) { (void)lo, (void)hi; }
void save_left(void) {}
void save_gone(uint64_t lo, uint64_t hi) { (void)lo, (void)hi; }
void save_more_threads(void) {}
void save_exec(void) {}
void save_end(bool figures) { (void)figures; }

bool worker(void) { return false; }
bool worker_signs(void) { return false; }
bool worker_read(uint64_t addr, void *to, size_t n) { return (void)addr, (void)to, (void)n, false; }
void worker_map(void) {}
_Noreturn void worker_run(void) { quit("no helper in this build"); }
