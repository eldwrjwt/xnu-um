/* xnu-um machine-layer test: dynamic main executable (MH_EXECUTE | MH_DYLDLINK | MH_PIE, LC_LOAD_DYLINKER
 * /usr/lib/dyld, LC_MAIN), started by mt-dyld. SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "lib/sys.h"
static int data_word = 0x1234;
int main(int argc, char **argv, char **envp, char **apple)
{
	(void)envp; (void)apple;
	um_out_fd = 1;
	if (argc != 1) um_printf("mt-dyn: main argc=%d argv[0]=%s data=0x%x pid=%ld\n", argc, argc ? argv[0] : "-", data_word,
	          um_syscall(SYS_getpid, 0, 0, 0, 0, 0, 0));
	return argc == 2 && !strcmp(argv[1], "arg1") ? 42 : 40 + argc;
}
int um_main(int argc, char **argv, char **envp) { (void)argc; (void)argv; (void)envp; return 0; }
