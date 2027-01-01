/* SPDX-License-Identifier: BSD-2-Clause-Patent
 * Giving Linux mappings back when a process has reached Linux's limit (vm.max_map_count, 65530 unless changed).
 *
 * XNU's own pages are spread over guest RAM, so a program that uses many of them needs one mapping for nearly each page.
 * But such a mapping is only a copy of what XNU's page map says: without it the next access faults, and XNU asks for it
 * again. So all of them can go at any time. Memory that belongs to Linux (private memory, the files of um_fs) exists only
 * in its mapping: it is never touched, and neither is anything in [lo, hi), the kernel and this program.
 * The caller holds the lock that every change of the process's user mappings takes. No malloc, no stdio: it can run in the
 * handler of a fault. Also used by tests/test_ipdrop.c. */
#ifndef UM_IPDROP_H
#define UM_IPDROP_H
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>

struct um_drop_id { uint64_t major, minor, ino; };
struct um_drop {
	struct um_drop_id ram_id;       /* the file of guest RAM */
	struct um_drop_id stay[4];      /* files whose mappings stay: device windows (ino 0: none) */
	int      files;                 /* 1: every other shared file mapping is a copy too: no file belongs to Linux (um_fs) */
	uint64_t lo, hi, top;           /* leave [lo, hi) and everything from top on */
	int      (*keep)(void *ctx, uint64_t a, uint64_t z);    /* or NULL */
	void    *ctx;
	/* what was found: mappings of RAM, of files, of anything else in the user part, and in [lo, hi) and above top */
	uint32_t ram, file, own, kernel;
	uint32_t gone, calls;           /* mappings taken away, with so many calls */
	int      err;                   /* errno of the last failure */
};

struct um_drop_map { uint64_t a, z; struct um_drop_id id; int shared; };

static inline int um_drop_same(const struct um_drop_id *a, const struct um_drop_id *b)
{
	return a->ino && a->ino == b->ino && a->major == b->major && a->minor == b->minor;
}

/* one line of a maps file: "a-z perms offset major:minor inode ...", without its end. 1 = understood */
static inline int um_drop_line(const char *s, struct um_drop_map *m)
{
	uint64_t v[6] = { 0 };          /* a z offset major minor inode */
	static const char end[6] = { '-', ' ', ' ', ':', ' ', ' ' };
	*m = (struct um_drop_map){ 0 };
	for (int k = 0; k < 6; k++) {
		const unsigned base = k == 5 ? 10 : 16;
		int n = 0;
		for (;; s++, n++) {
			const unsigned c = (unsigned char)*s, d = c - '0' < 10 ? c - '0' : (c | 32) - 'a' < 6 ? (c | 32) - 'a' + 10 : 99;
			if (d >= base)
				break;
			v[k] = v[k] * base + d;
		}
		if (!n || (*s != end[k] && !(k == 5 && !*s)))
			return 0;
		if (k == 1) {
			for (int i = 1; i <= 5; i++)
				if (!s[i])
					return 0;
			m->shared = s[4] == 's';
			s += 5;
		}
		if (*s)
			s++;
	}
	m->a = v[0]; m->z = v[1]; m->id = (struct um_drop_id){ v[3], v[4], v[5] };
	return 1;
}

static inline void um_drop_run(struct um_drop *d, uint64_t a, uint64_t z, uint32_t n)
{
	if (!n)
		return;
	if (syscall(SYS_munmap, a, z - a) == 0) {       /* whole mappings: needs no split, so it works at the limit too */
		d->gone += n;
		d->calls++;
	} else {
		d->err = errno;
	}
}

/* how many mappings the calling process has; 0: not known */
static inline uint32_t um_drop_count(void)
{
	char b[4096];
	uint32_t n = 0;
	ssize_t r;
	const int fd = open("/proc/self/maps", O_RDONLY | O_CLOEXEC);
	while (fd >= 0 && (r = read(fd, b, sizeof(b))) > 0)
		for (ssize_t i = 0; i < r; i++)
			n += b[i] == '\n';
	if (fd >= 0)
		close(fd);
	return n;
}

/* how many mappings went away */
static inline uint32_t um_drop_copies(struct um_drop *d)
{
	char b[2048], l[80];            /* a line's start is enough: the name comes last */
	uint64_t ra = 0, rz = 0;        /* the run of neighbours that goes with the next call */
	uint32_t rn = 0;
	unsigned ln = 0;
	ssize_t r;
	const int fd = open("/proc/self/maps", O_RDONLY | O_CLOEXEC);

	if (fd < 0) {
		d->err = errno;
		return 0;
	}
	/* Linux goes on after the last address it wrote, so mappings may go meanwhile */
	while ((r = read(fd, b, sizeof(b))) > 0) {
		for (ssize_t i = 0; i < r; i++) {
			struct um_drop_map m;
			if (b[i] != '\n') {
				if (ln < sizeof(l) - 1)
					l[ln++] = b[i];
				continue;
			}
			l[ln] = 0;
			ln = 0;
			if (!um_drop_line(l, &m)) {
				d->err = EINVAL;
				continue;
			}
			if (m.z > d->top || (m.z > d->lo && m.a < d->hi)) {
				d->kernel++;
				continue;
			}
			const int ram = m.shared && um_drop_same(&m.id, &d->ram_id);
			int file = m.shared && m.id.ino && !ram;
			for (int k = 0; k < 4; k++)
				file &= !um_drop_same(&m.id, &d->stay[k]);
			d->ram += (uint32_t)ram;
			d->file += (uint32_t)file;
			d->own += !ram && !file;
			if (!(ram || (file && d->files)) || (d->keep && d->keep(d->ctx, m.a, m.z)))
				continue;
			if (rn && rz == m.a) {
				rz = m.z;
				rn++;
				continue;
			}
			um_drop_run(d, ra, rz, rn);
			ra = m.a;
			rz = m.z;
			rn = 1;
		}
	}
	if (r < 0)
		d->err = errno;
	um_drop_run(d, ra, rz, rn);
	close(fd);
	return d->gone;
}
#endif
