/* SPDX-License-Identifier: BSD-2-Clause-Patent
 * Copyright (c) 2026 xnu-um contributors.
 *
 * launchd_um.c: the first program of a macOS 27 guest, /usr/appleinternal/sbin/launchd.um (boot-arg launchdsuffix=um,
 * which DEVELOPMENT kernels know). x86_64, static, raw system calls: macOS 27 has no x86_64 cache.
 * It turns core dumps off, has a64run fill the shared arm64 region once, and becomes /sbin/launchd by execve.
 * If the fill or the exec fails, it says so and ends. The kernel then panics, as always when process 1 ends.
 * exec of process 1 wants nothing left over: one child, waited for; one thread; no Mach call; the only descriptor is
 * close-on-exec.
 */
#define A64RUN  "/usr/libexec/xnu-um/a64run"
#define LAUNCHD "/sbin/launchd"

enum { SYS_exit = 1, SYS_fork = 2, SYS_write = 4, SYS_open = 5, SYS_wait4 = 7, SYS_getpid = 20, SYS_execve = 59,
	SYS_dup2 = 90, SYS_sysctlbyname = 274 };
enum { WR = 1, NOCTTY = 0x20000, CLOEXEC = 0x1000000, INTR = 4 };

static int tty = -1;
static char line[200];
static unsigned at;

/* the BSD convention: carry set means an error in rax; the second result is in rdx */
static long call6(long n, long a, long b, long c, long d, long e, long f, int *bad, long *second)
{
	register long r10 __asm__("r10") = d;
	register long r8 __asm__("r8") = e;
	register long r9 __asm__("r9") = f;
	long r;
	unsigned char cf;
	__asm__ volatile("syscall\n setc %1" : "=a"(r), "=b"(cf), "+d"(c), "+r"(r10), "+r"(r8), "+r"(r9)
	    : "0"(0x2000000 + n), "D"(a), "S"(b) : "rcx", "r11", "memory", "cc");
	*bad = cf;
	if (second)
		*second = c;
	return r;
}

static long call(long n, long a, long b, long c, long d, int *bad, long *second)
{
	return call6(n, a, b, c, d, 0, 0, bad, second);
}

static void put(const char *s)
{
	while (*s && at < sizeof line - 1)
		line[at++] = *s++;
}

static void num(long v)
{
	char d[24];
	int i = 23;
	d[i] = 0;
	do {
		d[--i] = (char)('0' + v % 10);
		v /= 10;
	} while (v > 0);
	put(d + i);
}

static void say(const char *what, const char *file, const char *name, long v)
{
	int bad;
	at = 0;
	put("launchd.um: ");
	put(what);
	put(file);
	if (name) {
		put(name);
		num(v);
	}
	line[at++] = '\n';
	if (tty >= 0)
		call(SYS_write, tty, (long)line, at, 0, &bad, 0);
}

static void __attribute__((noreturn)) end(int code)
{
	int bad;
	for (;;)
		call(SYS_exit, code, 0, 0, 0, &bad, 0);
}

static void fill(void)
{
	/* made at run time: the kernel moves this file and nobody corrects a table of pointers in it (tools/macos-root/
	 * mklayer27.py checks that there is none) */
	const char *argv[5], *envp[1];
	argv[0] = "a64run";
	argv[1] = "-R";
	argv[2] = "/bin/echo";
	argv[3] = "launchd.um: echo ran, the region is filled";
	argv[4] = 0;
	envp[0] = 0;
	int bad, st = 0;
	long child, r, pid = call(SYS_fork, 0, 0, 0, 0, &bad, &child);
	if (bad) {
		say("fork", "", ": error ", pid);
		end(3);
	}
	if (child) {
		for (int fd = 0; fd < 3; fd++) {	/* dup2 to itself keeps close-on-exec, so tty is moved up first */
			r = call(SYS_dup2, tty, fd, 0, 0, &bad, 0);
			if (bad) {
				say("dup2", "", ": error ", r);
				end(3);
			}
		}
		r = call(SYS_execve, (long)A64RUN, (long)argv, (long)envp, 0, &bad, 0);
		say("exec of ", A64RUN, ": error ", r);
		end(126);
	}
	do
		r = call(SYS_wait4, pid, (long)&st, 0, 0, &bad, 0);
	while (bad && r == INTR);
	if (bad || r != pid) {
		say("wait", "", ": error ", r);
		end(3);
	}
	if (st) {
		say("the fill failed", "", st & 0x7f ? ": signal " : ": exit ", st & 0x7f ? st & 0x7f : st >> 8 & 0xff);
		end(4);
	}
}

__asm__(".globl start\nstart: xorl %ebp, %ebp\n andq $-16, %rsp\n call _first\n");
__attribute__((noreturn, used)) void first(void) __asm__("_first");
void first(void)
{
	const char *next = LAUNCHD;
	char *argv[2] = { (char *)next, 0 }, *envp[1] = { 0 };
	int bad, off = 0;
	long r = call(SYS_open, (long)"/dev/console", WR | NOCTTY | CLOEXEC, 0, 0, &bad, 0);
	if (bad)
		end(2);
	tty = (int)r;
	if (tty < 3) {
		r = call(SYS_dup2, tty, 9, 0, 0, &bad, 0);	/* above 0, 1, 2 */
		if (bad)
			end(2);
		call(92 /* fcntl */, 9, 2 /* F_SETFD */, 1 /* FD_CLOEXEC */, 0, &bad, 0);
		if (bad)
			end(2);
		call(6 /* close */, tty, 0, 0, 0, &bad, 0);
		tty = 9;
	}
	r = call(SYS_getpid, 0, 0, 0, 0, &bad, 0);
	if (r != 1) {
		say("only as process 1", "", ": process ", r);
		end(2);
	}
	say("process 1, next is ", next, 0, 0);
	/* a core file of an arm64 program would hold the translator's memory too */
	r = call6(SYS_sysctlbyname, (long)"kern.coredump", 13, 0, 0, (long)&off, sizeof off, &bad, 0);
	if (bad)
		say("kern.coredump=0", "", ": error ", r);
	fill();
	say("filled, now ", next, 0, 0);
	r = call(SYS_execve, (long)next, (long)argv, (long)envp, 0, &bad, 0);
	say("exec of ", next, ": error ", r);
	end(5);
}
