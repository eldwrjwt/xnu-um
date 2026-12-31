/*
 * xnu-um hostfs: Darwin ABI constants needed by the Linux host side.
 * Values copied from xnu-12377.121.6 bsd/sys/{errno,stat,xattr,stdio,dirent}.h.
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#ifndef HOSTFS_DARWIN_H
#define HOSTFS_DARWIN_H

/* errno (bsd/sys/errno.h) */
#define D_EPERM 1
#define D_ENOENT 2
#define D_ESRCH 3
#define D_EINTR 4
#define D_EIO 5
#define D_ENXIO 6
#define D_E2BIG 7
#define D_ENOEXEC 8
#define D_EBADF 9
#define D_ECHILD 10
#define D_EDEADLK 11
#define D_ENOMEM 12
#define D_EACCES 13
#define D_EFAULT 14
#define D_ENOTBLK 15
#define D_EBUSY 16
#define D_EEXIST 17
#define D_EXDEV 18
#define D_ENODEV 19
#define D_ENOTDIR 20
#define D_EISDIR 21
#define D_EINVAL 22
#define D_ENFILE 23
#define D_EMFILE 24
#define D_ENOTTY 25
#define D_ETXTBSY 26
#define D_EFBIG 27
#define D_ENOSPC 28
#define D_ESPIPE 29
#define D_EROFS 30
#define D_EMLINK 31
#define D_EPIPE 32
#define D_EDOM 33
#define D_ERANGE 34
#define D_EAGAIN 35
#define D_EINPROGRESS 36
#define D_EALREADY 37
#define D_ENOTSOCK 38
#define D_EDESTADDRREQ 39
#define D_EMSGSIZE 40
#define D_EPROTOTYPE 41
#define D_ENOPROTOOPT 42
#define D_EPROTONOSUPPORT 43
#define D_ESOCKTNOSUPPORT 44
#define D_ENOTSUP 45
#define D_EPFNOSUPPORT 46
#define D_EAFNOSUPPORT 47
#define D_EADDRINUSE 48
#define D_EADDRNOTAVAIL 49
#define D_ENETDOWN 50
#define D_ENETUNREACH 51
#define D_ENETRESET 52
#define D_ECONNABORTED 53
#define D_ECONNRESET 54
#define D_ENOBUFS 55
#define D_EISCONN 56
#define D_ENOTCONN 57
#define D_ESHUTDOWN 58
#define D_ETOOMANYREFS 59
#define D_ETIMEDOUT 60
#define D_ECONNREFUSED 61
#define D_ELOOP 62
#define D_ENAMETOOLONG 63
#define D_EHOSTDOWN 64
#define D_EHOSTUNREACH 65
#define D_ENOTEMPTY 66
#define D_EUSERS 68
#define D_EDQUOT 69
#define D_ESTALE 70
#define D_EREMOTE 71
#define D_ENOLCK 77
#define D_ENOSYS 78
#define D_EOVERFLOW 84
#define D_ECANCELED 89
#define D_EIDRM 90
#define D_ENOMSG 91
#define D_EILSEQ 92
#define D_ENOATTR 93
#define D_EBADMSG 94
#define D_EMULTIHOP 95
#define D_ENODATA 96
#define D_ENOLINK 97
#define D_ENOSR 98
#define D_ENOSTR 99
#define D_EPROTO 100
#define D_ETIME 101
#define D_EOPNOTSUPP 102
#define D_ENOTRECOVERABLE 104
#define D_EOWNERDEAD 105

/* file type bits: identical numeric values on Darwin and Linux */
#define D_S_IFMT   0170000
#define D_S_IFIFO  0010000
#define D_S_IFCHR  0020000
#define D_S_IFDIR  0040000
#define D_S_IFBLK  0060000
#define D_S_IFREG  0100000
#define D_S_IFLNK  0120000
#define D_S_IFSOCK 0140000
#define D_S_IFWHT  0160000
#define D_ALLPERMS 07777

/* DT_* (bsd/sys/dirent.h), same values as Linux */
#define D_DT_UNKNOWN 0
#define D_DT_FIFO 1
#define D_DT_CHR 2
#define D_DT_DIR 4
#define D_DT_BLK 6
#define D_DT_REG 8
#define D_DT_LNK 10
#define D_DT_SOCK 12
#define D_DT_WHT 14

/* enum vtype (bsd/sys/vnode.h) -- accepted as hfs_create 'type' */
#define D_VNON 0
#define D_VREG 1
#define D_VDIR 2
#define D_VBLK 3
#define D_VCHR 4
#define D_VLNK 5
#define D_VSOCK 6
#define D_VFIFO 7

/* st_flags (bsd/sys/stat.h) */
#define D_UF_NODUMP     0x00000001
#define D_UF_IMMUTABLE  0x00000002
#define D_UF_APPEND     0x00000004
#define D_UF_OPAQUE     0x00000008
#define D_UF_COMPRESSED 0x00000020
#define D_UF_TRACKED    0x00000040
#define D_UF_DATAVAULT  0x00000080
#define D_UF_HIDDEN     0x00008000
#define D_SF_ARCHIVED   0x00010000
#define D_SF_IMMUTABLE  0x00020000
#define D_SF_APPEND     0x00040000
#define D_SF_RESTRICTED 0x00080000
#define D_SF_NOUNLINK   0x00100000
#define D_SF_FIRMLINK   0x00800000
#define D_SF_DATALESS   0x40000000

/* xattr option flags (bsd/sys/xattr.h) */
#define D_XATTR_NOFOLLOW 0x0001
#define D_XATTR_CREATE   0x0002
#define D_XATTR_REPLACE  0x0004
#define D_XATTR_MAXNAMELEN 127

/* renamex_np flags (bsd/sys/stdio.h) */
#define D_RENAME_SECLUDE 0x00000001
#define D_RENAME_SWAP    0x00000002
#define D_RENAME_EXCL    0x00000004

#endif /* HOSTFS_DARWIN_H */
