/*
 * sysloop: back-to-back guest syscalls for host-side profiling of the SKAS syscall path (runtime agent).
 *   sysloop OP SECS [DIR]
 *     getppid      getppid()
 *     stat         stat(DIR/.sysloop-f) (created first if missing)
 *     open_close   open(DIR/.sysloop-f, O_RDONLY) + close
 *     create       open(DIR/c<pid>-<i>, O_CREAT|O_EXCL|O_WRONLY, 0644) + close: one new empty file per call, left in
 *                  place (nothing is deleted; the caller moves DIR to the trash afterwards)
 *     write1       write(fd, 1 byte) to DIR/.sysloop-w opened once
 *     read1        read(fd, 1 byte) at offset 0 (pread-free: open + read + close of a 1-byte file is open_close + 1)
 *   Prints "@@SL begin OP", then after SECS "@@SL end OP <us per call> n=<calls> secs=<elapsed>".
 * Macos 26 x86_64 only (stub libSystem, see build.sh). Copyright (c) 2026 xnu-um contributors.
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
typedef unsigned long uint64_t;
typedef unsigned int uint32_t;
typedef long ssize_t;
typedef unsigned long size_t;
typedef unsigned short mode_t;
#define O_RDONLY 0x0000
#define O_WRONLY 0x0001
#define O_RDWR   0x0002
#define O_CREAT  0x0200
#define O_EXCL   0x0800
struct mach_timebase_info { uint32_t numer, denom; };
int open(const char *, int, ...);
int close(int);
ssize_t write(int, const void *, size_t);
ssize_t read(int, void *, size_t);
int getppid(void);
int getpid(void);
int mkdir(const char *, mode_t);
int stat(const char *, void *) __asm("_stat$INODE64");
uint64_t mach_absolute_time(void);
int mach_timebase_info(struct mach_timebase_info *);
int dprintf(int, const char *, ...);
int snprintf(char *, size_t, const char *, ...);
int strcmp(const char *, const char *);
double strtod(const char *, char **);
int *__error(void);

static struct mach_timebase_info tb;
static uint64_t now_ns(void) { return mach_absolute_time() * tb.numer / tb.denom; }

int main(int argc, char **argv)
{
	if (argc < 3) {
		dprintf(2, "usage: sysloop getppid|stat|open_close|create|write1|read1 SECS [DIR]\n");
		return 2;
	}
	mach_timebase_info(&tb);
	const char *op = argv[1], *dir = argc > 3 ? argv[3] : "/private/var/tmp";
	double secs = strtod(argv[2], 0);
	char f[512], w[512], p[600];
	unsigned char st[256], b = 'x';
	snprintf(f, sizeof f, "%s/.sysloop-f", dir);
	snprintf(w, sizeof w, "%s/.sysloop-w", dir);
	int fd = open(f, O_RDWR | O_CREAT, 0644);
	if (fd < 0) {
		dprintf(1, "@@SL error open %s errno %d\n", f, *__error());
		return 1;
	}
	if (write(fd, &b, 1) != 1) {
		dprintf(1, "@@SL error write %s errno %d\n", f, *__error());
		return 1;
	}
	close(fd);
	int wfd = -1;
	if (!strcmp(op, "write1") && (wfd = open(w, O_WRONLY | O_CREAT, 0644)) < 0)
		return 1;
	int pid = getpid();
	dprintf(1, "@@SL begin %s\n", op);
	uint64_t t0 = now_ns(), n = 0, end = t0 + (uint64_t)(secs * 1e9);
	int err = 0;
	while (!err && now_ns() < end) {
		for (int k = 0; k < 100; k++, n++) {
			if (!strcmp(op, "getppid")) {
				getppid();
			} else if (!strcmp(op, "stat")) {
				err = stat(f, st) != 0;
			} else if (!strcmp(op, "open_close")) {
				int x = open(f, O_RDONLY);
				err = x < 0 || close(x) != 0;
			} else if (!strcmp(op, "create")) {
				snprintf(p, sizeof p, "%s/c%d-%lu", dir, pid, (unsigned long)n);
				int x = open(p, O_CREAT | O_EXCL | O_WRONLY, 0644);
				err = x < 0 || close(x) != 0;
			} else if (!strcmp(op, "write1")) {
				err = write(wfd, &b, 1) != 1;
			} else if (!strcmp(op, "read1")) {
				int x = open(f, O_RDONLY);
				err = x < 0 || read(x, st, 1) != 1 || close(x) != 0;
			} else {
				dprintf(1, "@@SL error unknown op %s\n", op);
				return 2;
			}
			if (err)
				break;
		}
	}
	uint64_t el = now_ns() - t0;
	if (err)
		dprintf(1, "@@SL error %s after %lu calls errno %d\n", op, (unsigned long)n, *__error());
	dprintf(1, "@@SL end %s %.3f us n=%lu secs=%.2f\n", op, (double)el / 1e3 / (double)(n ? n : 1), (unsigned long)n, el / 1e9);
	return err;
}
