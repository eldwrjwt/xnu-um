/* static exec target that exits 0 (fork+exec cost). SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "lib/sys.h"
int um_main(int argc, char **argv, char **envp) { (void)argv; (void)envp; return argc == 1 ? 0 : 10 + argc; }
