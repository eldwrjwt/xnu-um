/* Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * rights_missing of src/proc.c as a plain function, with made-up values. No file is involved. */
#include "/src/proc.c"
#include <stdarg.h>
#include <stdio.h>
bool g_started;		/* run.c has it; false: started by hand */
void quit(const char *f, ...) { (void)f; exit(2); }
void say(const char *f, ...) { (void)f; }
bool a64_copy_in(void *t, uint64_t a, size_t n) { memcpy(t, (void *)a, n); return true; }
int host_call(uint64_t n, const uint64_t a[8], uint64_t r[2], const volatile uint32_t *p) { (void)n; (void)a; (void)r; (void)p; return 0; }
int host_quarantined(int fd) { (void)fd; return 0; }
bool host_own_path(char p[1024]) { p[0] = 0; return false; }
void save_exec(void) { }
int main(void)
{
	static const uint32_t plain[] = { 0, 2, 0x1000, 0x10000 }, ent[] = { 0, 5 }, der[] = { 0, 7 }, con[] = { 0, 9 };
	int bad = rights_missing(0755, true, true, plain, 4) != NULL;
	bad += rights_missing(04755, false, true, plain, 4) != NULL;	/* the owner starts it: nothing to gain */
	bad += !rights_missing(04755, true, false, plain, 4);
	bad += !rights_missing(02755, false, true, plain, 4);
	bad += !rights_missing(0755, false, false, ent, 2) + !rights_missing(0755, false, false, der, 2) + !rights_missing(0755, false, false, con, 2);
	bad += strcmp(proc_env("A64RUN_DYLD_X=1", false), "DYLD_X=1") != 0;
	bad += strcmp(proc_env("A64RUN_X=1", false), "A64RUN_X=1") != 0;
	bad += strcmp(proc_env("DYLD_X=1", false), "DYLD_X=1") != 0;
	bad += proc_env("A64RUN_DYLD_X=1", true) != NULL;
	bad += proc_env("DYLD_X=1", true) != NULL;
	bad += strcmp(proc_env("A=DYLD_X", true), "A=DYLD_X") != 0;
	bad += dyld_names_off(0, 0) + dyld_names_off(0x20002, 0) + dyld_names_off(0x200, 0);	/* ad hoc, signed by the linker, kill */
	bad += !dyld_names_off(0, 1) + !dyld_names_off(0x800, 0) + !dyld_names_off(0x2000, 0) + !dyld_names_off(0x10000, 0);
	puts(bad ? "PROCTEST FAIL" : "PROCTEST PASS");
	return bad != 0;
}
