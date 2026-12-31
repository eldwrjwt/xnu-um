/* xnu-um machine-layer test dylinker: finds LC_MAIN in the main executable the kernel mapped, reports what
 * the kernel handed over (mach_header slide, argc/argv/envp/apple, its own load address), calls main and exits
 * with main's return value. PIC only (the kernel slides MH_DYLINKER images), no rebases needed.
 * SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "lib/sys.h"
struct mh64 { u32 magic, cputype, cpusubtype, filetype, ncmds, sizeofcmds, flags, reserved; };
struct lc { u32 cmd, cmdsize; };
struct seg64 { u32 cmd, cmdsize; char segname[16]; u64 vmaddr, vmsize, fileoff, filesize; u32 maxprot, initprot, nsects, flags; };
struct entry_point { u32 cmd, cmdsize; u64 entryoff, stacksize; };
extern char _dyld_start[] __asm__("__dyld_start");
__attribute__((noreturn)) void mt_dyld_c(long *sp)
{
	const struct mh64 *mh = (const struct mh64 *)sp[0];
	int argc = (int)sp[1];
	char **argv = (char **)(sp + 2);
	char **envp = argv + argc + 1;
	char **apple = envp;
	while (*apple) apple++;
	apple++;
	um_out_fd = 1;
	int quiet = argc == 1;
	if (!quiet) um_printf("mt-dyld: entered at %p, main mh %p magic 0x%x filetype %u ncmds %u argc %d\n",
	          (void *)_dyld_start, (void *)mh, mh->magic,
	          mh->filetype, mh->ncmds, argc);
	u64 text_vm = 0, entryoff = 0;
	int have_main = 0;
	const struct lc *c = (const struct lc *)(mh + 1);
	for (u32 i = 0; i < mh->ncmds; i++, c = (const struct lc *)((const char *)c + c->cmdsize)) {
		if (c->cmd == 0x19) {
			const struct seg64 *s = (const struct seg64 *)c;
			if (!strcmp(s->segname, "__TEXT")) text_vm = s->vmaddr;
		} else if (c->cmd == 0x80000028) {
			entryoff = ((const struct entry_point *)c)->entryoff;
			have_main = 1;
		}
	}
	for (char **a = apple; *a && !quiet; a++) um_printf("mt-dyld: apple[%d] = %s\n", (int)(a - apple), *a);
	if (!have_main) { um_printf("mt-dyld: no LC_MAIN\n"); um_exit(120); }
	u64 slide = (u64)mh - text_vm;
	int (*mainf)(int, char **, char **, char **) = (int (*)(int, char **, char **, char **))((const char *)mh + entryoff);
	if (!quiet) um_printf("mt-dyld: main __TEXT vmaddr 0x%lx slide 0x%lx entry %p\n", text_vm, slide, (void *)mainf);
	um_exit(mainf(argc, argv, envp, apple));
}
int um_main(int argc, char **argv, char **envp) { (void)argc; (void)argv; (void)envp; return 0; }
