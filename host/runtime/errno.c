/*
 * Linux -> Darwin errno translation (Darwin values from bsd/sys/errno.h, a format fact).
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#include "runtime.h"
#include <errno.h>

int um_errno_linux_to_darwin(int e)
{
	/* 1..34 (EPERM..ERANGE) are identical except 11: Linux EAGAIN(=EWOULDBLOCK) 11 is Darwin EAGAIN 35;
	   Linux EDEADLK 35 is Darwin EDEADLK 11. */
	if (e > 0 && e <= 34 && e != EAGAIN)
		return e;
	switch (e) {
	case EDEADLK: return 11;
	case ENAMETOOLONG: return 63;
	case ENOLCK: return 77;
	case ENOSYS: return 78;
	case ENOTEMPTY: return 66;
	case ELOOP: return 62;
	case ENOMSG: return 91;
	case EIDRM: return 90;
	case ENOSTR: return 99;
	case ENODATA: return 96;   /* Darwin ENODATA; xattr backends map ENODATA to ENOATTR (93) themselves */
	case ETIME: return 101;
	case ENOSR: return 98;
	case EREMOTE: return 71;
	case ENOLINK: return 97;
	case EPROTO: return 100;
	case EMULTIHOP: return 95;
	case EBADMSG: return 94;
	case EOVERFLOW: return 84;
	case EILSEQ: return 92;
	case EUSERS: return 68;
	case ENOTSOCK: return 38;
	case EDESTADDRREQ: return 39;
	case EMSGSIZE: return 40;
	case EPROTOTYPE: return 41;
	case ENOPROTOOPT: return 42;
	case EPROTONOSUPPORT: return 43;
	case ESOCKTNOSUPPORT: return 44;
	case EOPNOTSUPP: return 45;  /* Linux ENOTSUP == EOPNOTSUPP; Darwin ENOTSUP */
	case EPFNOSUPPORT: return 46;
	case EAFNOSUPPORT: return 47;
	case EADDRINUSE: return 48;
	case EADDRNOTAVAIL: return 49;
	case ENETDOWN: return 50;
	case ENETUNREACH: return 51;
	case ENETRESET: return 52;
	case ECONNABORTED: return 53;
	case ECONNRESET: return 54;
	case ENOBUFS: return 55;
	case EISCONN: return 56;
	case ENOTCONN: return 57;
	case ESHUTDOWN: return 58;
	case ETOOMANYREFS: return 59;
	case ETIMEDOUT: return 60;
	case ECONNREFUSED: return 61;
	case EHOSTDOWN: return 64;
	case EHOSTUNREACH: return 65;
	case EALREADY: return 37;
	case EINPROGRESS: return 36;
	case ESTALE: return 70;
	case EDQUOT: return 69;
	case ECANCELED: return 89;
	case EOWNERDEAD: return 105;
	case ENOTRECOVERABLE: return 104;
	case EAGAIN: return 35;
	case ENOMEDIUM: return 6;  /* ENXIO */
	case EMEDIUMTYPE: return 79; /* EFTYPE */
	case ENOKEY: case EKEYEXPIRED: case EKEYREVOKED: case EKEYREJECTED: return 80; /* EAUTH */
	case ERFKILL: return 82;   /* EPWROFF */
	case EHWPOISON: return 83; /* EDEVERR */
	case ENOEXEC: return 8;
	default: return 5;         /* EIO */
	}
}
