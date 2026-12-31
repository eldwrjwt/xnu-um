/*
 * xnu-um hostfs: pure-logic helpers (errno map, metadata record, mode composition, case folding).
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#define _GNU_SOURCE
#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "hostfs_darwin.h"
#include "hostfs_internal.h"

int
hostfs_errno_l2d(int e)
{
	/* 1..34 have identical meanings and values on Linux and Darwin, except 11
	   (Linux EAGAIN, Darwin EDEADLK). */
	if (e >= 1 && e <= 34 && e != EAGAIN) {
		return e;
	}
	switch (e) {
	case EAGAIN: return D_EAGAIN;           /* also EWOULDBLOCK */
	case EDEADLK: return D_EDEADLK;
	case ENAMETOOLONG: return D_ENAMETOOLONG;
	case ENOLCK: return D_ENOLCK;
	case ENOSYS: return D_ENOSYS;
	case ENOTEMPTY: return D_ENOTEMPTY;
	case ELOOP: return D_ELOOP;
	case ENOMSG: return D_ENOMSG;
	case EIDRM: return D_EIDRM;
	case ENOSTR: return D_ENOSTR;
	case ENODATA: return D_ENOATTR;         /* Linux xattr "no such attribute" */
	case ETIME: return D_ETIME;
	case ENOSR: return D_ENOSR;
	case EREMOTE: return D_EREMOTE;
	case ENOLINK: return D_ENOLINK;
	case EPROTO: return D_EPROTO;
	case EMULTIHOP: return D_EMULTIHOP;
	case EBADMSG: return D_EBADMSG;
	case EOVERFLOW: return D_EOVERFLOW;
	case EILSEQ: return D_EILSEQ;
	case EUSERS: return D_EUSERS;
	case ENOTSOCK: return D_ENOTSOCK;
	case EDESTADDRREQ: return D_EDESTADDRREQ;
	case EMSGSIZE: return D_EMSGSIZE;
	case EPROTOTYPE: return D_EPROTOTYPE;
	case ENOPROTOOPT: return D_ENOPROTOOPT;
	case EPROTONOSUPPORT: return D_EPROTONOSUPPORT;
	case ESOCKTNOSUPPORT: return D_ESOCKTNOSUPPORT;
	case EOPNOTSUPP: return D_ENOTSUP;      /* == ENOTSUP on Linux */
	case EPFNOSUPPORT: return D_EPFNOSUPPORT;
	case EAFNOSUPPORT: return D_EAFNOSUPPORT;
	case EADDRINUSE: return D_EADDRINUSE;
	case EADDRNOTAVAIL: return D_EADDRNOTAVAIL;
	case ENETDOWN: return D_ENETDOWN;
	case ENETUNREACH: return D_ENETUNREACH;
	case ENETRESET: return D_ENETRESET;
	case ECONNABORTED: return D_ECONNABORTED;
	case ECONNRESET: return D_ECONNRESET;
	case ENOBUFS: return D_ENOBUFS;
	case EISCONN: return D_EISCONN;
	case ENOTCONN: return D_ENOTCONN;
	case ESHUTDOWN: return D_ESHUTDOWN;
	case ETOOMANYREFS: return D_ETOOMANYREFS;
	case ETIMEDOUT: return D_ETIMEDOUT;
	case ECONNREFUSED: return D_ECONNREFUSED;
	case EHOSTDOWN: return D_EHOSTDOWN;
	case EHOSTUNREACH: return D_EHOSTUNREACH;
	case EALREADY: return D_EALREADY;
	case EINPROGRESS: return D_EINPROGRESS;
	case ESTALE: return D_ESTALE;
	case EDQUOT: return D_EDQUOT;
	case ECANCELED: return D_ECANCELED;
	case EOWNERDEAD: return D_EOWNERDEAD;
	case ENOTRECOVERABLE: return D_ENOTRECOVERABLE;
	case EUCLEAN: return D_EIO;             /* fs corruption */
	case EREMOTEIO: return D_EIO;
	case ENOMEDIUM: return D_ENXIO;
	case EMEDIUMTYPE: return D_ENXIO;
	case EKEYEXPIRED: case EKEYREJECTED: case EKEYREVOKED: case ENOKEY: return D_EACCES;
	default: return D_EIO;
	}
}

int
hostfs_meta_encode(const struct hostfs_meta *m, char *buf, size_t len)
{
	size_t n = 0;
	int r;
#define APPEND(...) do { \
	        r = snprintf(buf + n, len > n ? len - n : 0, __VA_ARGS__); \
	        if (r < 0 || (size_t)r >= (len > n ? len - n : 0)) return -1; \
	        n += (size_t)r; \
	} while (0)
	APPEND("v1");
	if (m->have & HM_MODE) {
		APPEND(" mode=0%" PRIo32, m->mode);
	}
	if (m->have & HM_UID) {
		APPEND(" uid=%" PRIu32, m->uid);
	}
	if (m->have & HM_GID) {
		APPEND(" gid=%" PRIu32, m->gid);
	}
	if (m->have & HM_FLAGS) {
		APPEND(" flags=0x%" PRIx32, m->flags);
	}
	if (m->have & HM_RDEV) {
		APPEND(" rdev=0x%" PRIx32, m->rdev);
	}
	if (m->have & HM_BTIME) {
		APPEND(" btime=%" PRId64, m->btime_ns);
	}
#undef APPEND
	return (int)n;
}

static int
parse_u32(const char *s, size_t n, uint32_t *out)
{
	char tmp[32];
	char *end;
	unsigned long long v;
	if (n == 0 || n >= sizeof(tmp)) {
		return -1;
	}
	memcpy(tmp, s, n);
	tmp[n] = 0;
	errno = 0;
	v = strtoull(tmp, &end, 0);   /* base 0: 0x.. hex, 0.. octal, decimal */
	if (errno || *end || v > UINT32_MAX || tmp[0] == '-') {
		return -1;
	}
	*out = (uint32_t)v;
	return 0;
}

static int
parse_i64(const char *s, size_t n, int64_t *out)
{
	char tmp[32];
	char *end;
	long long v;
	if (n == 0 || n >= sizeof(tmp)) {
		return -1;
	}
	memcpy(tmp, s, n);
	tmp[n] = 0;
	errno = 0;
	v = strtoll(tmp, &end, 10);
	if (errno || *end) {
		return -1;
	}
	*out = v;
	return 0;
}

int
hostfs_meta_decode(const char *buf, size_t len, struct hostfs_meta *m)
{
	size_t i = 0;
	memset(m, 0, sizeof(*m));
	/* strip trailing NUL / newline the importer or a human may have left */
	while (len > 0 && (buf[len - 1] == 0 || buf[len - 1] == '\n')) {
		len--;
	}
	if (len < 2 || buf[0] != 'v' || buf[1] != '1' || (len > 2 && buf[2] != ' ')) {
		return -1;
	}
	i = 2;
	while (i < len) {
		size_t ks, ke, vs, ve;
		while (i < len && buf[i] == ' ') {
			i++;
		}
		if (i >= len) {
			break;
		}
		ks = i;
		while (i < len && buf[i] != '=' && buf[i] != ' ') {
			i++;
		}
		ke = i;
		if (i >= len || buf[i] != '=') {
			return -1;
		}
		vs = ++i;
		while (i < len && buf[i] != ' ') {
			i++;
		}
		ve = i;
#define KEY(s) (ke - ks == sizeof(s) - 1 && memcmp(buf + ks, s, sizeof(s) - 1) == 0)
		if (KEY("mode")) {
			if (parse_u32(buf + vs, ve - vs, &m->mode) || (m->mode & ~(uint32_t)(D_S_IFMT | D_ALLPERMS))) {
				return -1;
			}
			m->have |= HM_MODE;
		} else if (KEY("uid")) {
			if (parse_u32(buf + vs, ve - vs, &m->uid)) {
				return -1;
			}
			m->have |= HM_UID;
		} else if (KEY("gid")) {
			if (parse_u32(buf + vs, ve - vs, &m->gid)) {
				return -1;
			}
			m->have |= HM_GID;
		} else if (KEY("flags")) {
			if (parse_u32(buf + vs, ve - vs, &m->flags)) {
				return -1;
			}
			m->have |= HM_FLAGS;
		} else if (KEY("rdev")) {
			if (parse_u32(buf + vs, ve - vs, &m->rdev)) {
				return -1;
			}
			m->have |= HM_RDEV;
		} else if (KEY("btime")) {
			if (parse_i64(buf + vs, ve - vs, &m->btime_ns)) {
				return -1;
			}
			m->have |= HM_BTIME;
		}
		/* unknown keys: ignored */
#undef KEY
	}
	return 0;
}

uint32_t
hostfs_compose_mode(uint32_t host_mode, const struct hostfs_meta *m)
{
	uint32_t hfmt = host_mode & S_IFMT;
	uint32_t fmt = hfmt;
	uint32_t perms = host_mode & 07777;

	if (m && (m->have & HM_MODE)) {
		perms = m->mode & D_ALLPERMS;
		/* a regular host file may be a placeholder for a device node / fifo / socket */
		if (hfmt == S_IFREG) {
			uint32_t mf = m->mode & D_S_IFMT;
			if (mf == D_S_IFCHR || mf == D_S_IFBLK || mf == D_S_IFIFO || mf == D_S_IFSOCK) {
				fmt = mf;
			}
		}
	}
	return fmt | perms;
}

uint8_t
hostfs_mode_to_dtype(uint32_t mode)
{
	switch (mode & D_S_IFMT) {
	case D_S_IFIFO: return D_DT_FIFO;
	case D_S_IFCHR: return D_DT_CHR;
	case D_S_IFDIR: return D_DT_DIR;
	case D_S_IFBLK: return D_DT_BLK;
	case D_S_IFREG: return D_DT_REG;
	case D_S_IFLNK: return D_DT_LNK;
	case D_S_IFSOCK: return D_DT_SOCK;
	case D_S_IFWHT: return D_DT_WHT;
	default: return D_DT_UNKNOWN;
	}
}

uint32_t
hostfs_vtype_to_ifmt(uint32_t vtype)
{
	switch (vtype) {
	case D_VREG: return D_S_IFREG;
	case D_VDIR: return D_S_IFDIR;
	case D_VBLK: return D_S_IFBLK;
	case D_VCHR: return D_S_IFCHR;
	case D_VLNK: return D_S_IFLNK;
	case D_VSOCK: return D_S_IFSOCK;
	case D_VFIFO: return D_S_IFIFO;
	default: return 0;
	}
}

uint32_t
hostfs_host_perms(uint32_t darwin_mode, int is_dir)
{
	return (darwin_mode & 0777) | (is_dir ? 0700u : 0600u);
}

int
hostfs_name_ok(const char *name)
{
	size_t n;
	if (!name || !name[0]) {
		return 0;
	}
	n = strnlen(name, 256);
	if (n > 255) {
		return 0;
	}
	return memchr(name, '/', n) == NULL;
}

/* ---------------- case folding ---------------- */

static uint32_t
fold_cp(uint32_t c)
{
	if (c < 0x80) {
		return (c >= 'A' && c <= 'Z') ? c + 32 : c;
	}
	if (c == 0xB5) {
		return 0x3BC;                           /* micro sign -> greek mu */
	}
	if (c >= 0xC0 && c <= 0xDE && c != 0xD7) {
		return c + 32;
	}
	if (c >= 0x100 && c <= 0x17F) {
		if (c == 0x130) {
			return 'i';                      /* I WITH DOT ABOVE: simple-fold approximation */
		}
		if (c == 0x131) {
			return c;                        /* dotless i has no simple fold */
		}
		if (c == 0x178) {
			return 0xFF;
		}
		if (c == 0x17F) {
			return 's';
		}
		if ((c >= 0x100 && c <= 0x137) || (c >= 0x14A && c <= 0x177)) {
			return (c & 1) ? c : c + 1;
		}
		if ((c >= 0x139 && c <= 0x148) || (c >= 0x179 && c <= 0x17E)) {
			return (c & 1) ? c + 1 : c;
		}
		return c;
	}
	if (c >= 0x370 && c <= 0x3FF) {
		if (c >= 0x391 && c <= 0x3AB && c != 0x3A2) {
			return c + 32;
		}
		if (c == 0x386) {
			return 0x3AC;
		}
		if (c >= 0x388 && c <= 0x38A) {
			return c + 37;
		}
		if (c == 0x38C) {
			return 0x3CC;
		}
		if (c == 0x38E || c == 0x38F) {
			return c + 63;
		}
		if (c == 0x3C2) {
			return 0x3C3;                    /* final sigma */
		}
		return c;
	}
	if (c >= 0x400 && c <= 0x4FF) {
		if (c <= 0x40F) {
			return c + 80;
		}
		if (c >= 0x410 && c <= 0x42F) {
			return c + 32;
		}
		if ((c >= 0x460 && c <= 0x481) || (c >= 0x48A && c <= 0x4BF) || (c >= 0x4D0 && c <= 0x4FF)) {
			return (c & 1) ? c : c + 1;
		}
		if (c == 0x4C0) {
			return 0x4CF;
		}
		if (c >= 0x4C1 && c <= 0x4CE) {
			return (c & 1) ? c + 1 : c;
		}
		return c;
	}
	if (c >= 0x531 && c <= 0x556) {
		return c + 48;
	}
	if ((c >= 0x1E00 && c <= 0x1E95) || (c >= 0x1EA0 && c <= 0x1EFF)) {
		return (c & 1) ? c : c + 1;
	}
	if (c >= 0xFF21 && c <= 0xFF3A) {
		return c + 32;
	}
	return c;
}

/* decode one UTF-8 sequence; returns bytes consumed or 0 if invalid at s[0] */
static size_t
utf8_dec(const unsigned char *s, size_t n, uint32_t *cp)
{
	if (s[0] < 0x80) {
		*cp = s[0];
		return 1;
	}
	if ((s[0] & 0xE0) == 0xC0 && n >= 2 && (s[1] & 0xC0) == 0x80) {
		*cp = ((uint32_t)(s[0] & 0x1F) << 6) | (s[1] & 0x3F);
		return *cp >= 0x80 ? 2 : 0;
	}
	if ((s[0] & 0xF0) == 0xE0 && n >= 3 && (s[1] & 0xC0) == 0x80 && (s[2] & 0xC0) == 0x80) {
		*cp = ((uint32_t)(s[0] & 0x0F) << 12) | ((uint32_t)(s[1] & 0x3F) << 6) | (s[2] & 0x3F);
		return (*cp >= 0x800 && (*cp < 0xD800 || *cp > 0xDFFF)) ? 3 : 0;
	}
	if ((s[0] & 0xF8) == 0xF0 && n >= 4 && (s[1] & 0xC0) == 0x80 && (s[2] & 0xC0) == 0x80 && (s[3] & 0xC0) == 0x80) {
		*cp = ((uint32_t)(s[0] & 0x07) << 18) | ((uint32_t)(s[1] & 0x3F) << 12) |
		    ((uint32_t)(s[2] & 0x3F) << 6) | (s[3] & 0x3F);
		return (*cp >= 0x10000 && *cp <= 0x10FFFF) ? 4 : 0;
	}
	return 0;
}

static size_t
utf8_enc(uint32_t cp, unsigned char *o)
{
	if (cp < 0x80) {
		o[0] = (unsigned char)cp;
		return 1;
	}
	if (cp < 0x800) {
		o[0] = (unsigned char)(0xC0 | (cp >> 6));
		o[1] = (unsigned char)(0x80 | (cp & 0x3F));
		return 2;
	}
	if (cp < 0x10000) {
		o[0] = (unsigned char)(0xE0 | (cp >> 12));
		o[1] = (unsigned char)(0x80 | ((cp >> 6) & 0x3F));
		o[2] = (unsigned char)(0x80 | (cp & 0x3F));
		return 3;
	}
	o[0] = (unsigned char)(0xF0 | (cp >> 18));
	o[1] = (unsigned char)(0x80 | ((cp >> 12) & 0x3F));
	o[2] = (unsigned char)(0x80 | ((cp >> 6) & 0x3F));
	o[3] = (unsigned char)(0x80 | (cp & 0x3F));
	return 4;
}

size_t
hostfs_fold(const char *in, size_t inlen, char *out, size_t outcap)
{
	const unsigned char *s = (const unsigned char *)in;
	unsigned char *o = (unsigned char *)out;
	size_t i = 0, n = 0;

	while (i < inlen) {
		uint32_t cp;
		unsigned char tmp[4];
		size_t k = utf8_dec(s + i, inlen - i, &cp), m;
		if (k == 0) {
			/* invalid byte: pass through verbatim, escaped so it can't alias valid UTF-8 */
			if (n + 2 > outcap) {
				return (size_t)-1;
			}
			o[n++] = 0xFF;                   /* 0xFF never occurs in UTF-8 */
			o[n++] = s[i++];
			continue;
		}
		m = utf8_enc(fold_cp(cp), tmp);
		if (n + m > outcap) {
			return (size_t)-1;
		}
		memcpy(o + n, tmp, m);
		n += m;
		i += k;
	}
	return n;
}
