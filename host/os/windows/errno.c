/* Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * core/errno.c for Windows, whose <errno.h> has other numbers and fewer names. Darwin values from bsd/sys/errno.h. */
#include "runtime.h"
#include <errno.h>

int um_errno_linux_to_darwin(int e)
{
	if (e > 0 && e <= 34 && e != EAGAIN)   /* the same on both */
		return e;
	switch (e) {
	case EAGAIN: case EWOULDBLOCK: return 35;
	case EDEADLK: return 11;
	case ENAMETOOLONG: return 63;
	case ENOLCK: return 77;
	case ENOSYS: return 78;
	case ENOTEMPTY: return 66;
	case EILSEQ: return 92;
	case ELOOP: return 62;
	case ENOTSUP: case EOPNOTSUPP: return 45;
	case EOVERFLOW: return 84;
	case ETIMEDOUT: return 60;
	case ECANCELED: return 89;
	case EALREADY: return 37;
	case EINPROGRESS: return 36;
	case ENODATA: return 96;
	default: return 5;                     /* EIO */
	}
}
