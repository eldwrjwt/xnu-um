/* Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * Between the files of this folder only. */
#ifndef UM_WIN_H
#define UM_WIN_H
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include "os.h"

int win_error(void);                       /* GetLastError as a number of <errno.h>, never 0 */
HANDLE win_file(os_file_t f);              /* NULL: no open file */
#endif
