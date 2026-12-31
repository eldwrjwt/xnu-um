/*
 * ptytest: pseudo-terminal conformance checks for xnu-um (tty agent). macOS 26 x86_64, links libSystem.
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 *
 * Checks, each printed as "PASS name" / "FAIL name: why":
 *   openpt     posix_openpt + grantpt + unlockpt + ptsname gives /dev/ttysNNN
 *   ctty       a child that calls setsid() and opens the slave gets it as controlling tty
 *              (tcgetsid == its pid, tcgetpgrp == its pgrp, /dev/tty opens)
 *   winsize    TIOCSWINSZ on the master is seen by the slave (TIOCGWINSZ)
 *   echo       canonical mode: a line written to the master is echoed and read by the slave
 *   isig       ^C written to the master sends SIGINT to the slave's foreground process group
 *   susp       ^Z stops the foreground job of a session on the slave (its leader sees WIFSTOPPED, SIGTSTP)
 *   openpty    openpty() and forkpty()
 *   pause-kill (sanity) a child in pause() dies from SIGKILL
 *   hup        closing the master gives the slave EOF / SIGHUP
 * usage: ptytest [all|susp|hup|forkpty]   (one part alone, on a fresh pty; default all, in sequence)
 * Exit status: number of failures.
 */
#include "darwin.h"

static int nfail;

static void
result(int ok, const char *name, const char *why)
{
	if (ok) {
		dprintf(1, "PASS %s\n", name);
	} else {
		dprintf(1, "FAIL %s: %s (errno %d %s)\n", name, why, errno, strerror(errno));
		nfail++;
	}
}

/* read from fd until `want` appears or tmo_ms passes; returns 1 if found */
static int
readfor(int fd, const char *want, char *buf, size_t cap, int tmo_ms)
{
	size_t n = 0;
	buf[0] = 0;
	while (tmo_ms > 0) {
		struct pollfd pf = { fd, POLLIN, 0 };
		int s = poll(&pf, 1, 50);
		tmo_ms -= 50;
		if (s <= 0) {
			continue;
		}
		ssize_t k = read(fd, buf + n, cap - 1 - n);
		if (k <= 0) {
			break;
		}
		n += (size_t)k;
		buf[n] = 0;
		if (strstr(buf, want)) {
			return 1;
		}
		if (n >= cap - 1) {
			break;
		}
	}
	return want[0] == 0;
}

static int drain_fd = -1;      /* the master: drained while waiting, or a dying child blocks in ttywait() */

static void
drain(void)
{
	char b[512];
	struct pollfd pf = { drain_fd, POLLIN, 0 };
	while (drain_fd >= 0 && poll(&pf, 1, 0) > 0 && (pf.revents & POLLIN) && read(drain_fd, b, sizeof(b)) > 0) {
	}
}

/* waitpid with a bound: returns the waitpid result (0 = still running after ms) */
static int
reap(pid_t pid, int *st, int flags, int ms)
{
	int w = 0;
	for (int i = 0; i < ms / 20 && (w = waitpid(pid, st, flags | WNOHANG)) == 0; i++) {
		drain();
		usleep(20000);
	}
	return w;
}

static void
killreap(pid_t pid, const char *what)
{
	int st = 0;
	kill(pid, SIGKILL);
	int w = reap(pid, &st, 0, 3000);
	if (w != pid) {
		dprintf(1, "     WARNING: %s child %d not reaped 3 s after SIGKILL (waitpid %d, errno %d)\n", what, (int)pid, w,
		    w < 0 ? errno : 0);
	}
}

static int
open_master(char *slave, size_t cap)
{
	int m = posix_openpt(O_RDWR | O_NOCTTY);
	if (m < 0) {
		return -1;
	}
	if (grantpt(m) < 0 || unlockpt(m) < 0) {
		close(m);
		return -1;
	}
	const char *p = ptsname(m);
	if (p == NULL) {
		close(m);
		return -1;
	}
	snprintf(slave, cap, "%s", p);
	return m;
}

int
main(int argc, char **argv)
{
	/* ptytest [all|susp|hup|forkpty]: one part alone on a fresh pty, or everything in sequence */
	const char *only = argc > 1 ? argv[1] : "all";
	char slave[128], buf[4096];
	int m;
	pid_t pid;
	int st;

	m = open_master(slave, sizeof(slave));
	result(m >= 0 && strncmp(slave, "/dev/ttys", 9) == 0, "openpt", m < 0 ? "posix_openpt/grantpt/unlockpt" : slave);
	if (m < 0) {
		return 1;
	}
	dprintf(1, "     master fd %d, slave %s\n", m, slave);

	struct winsize ws = { .ws_row = 33, .ws_col = 77 };
	/* as on macOS, the primary accepts tty ioctls only once the replica has been opened (fix_7070978) */
	errno = 0;
	result(ioctl(m, TIOCSWINSZ, &ws) != 0 && errno == 25, "winsize-before-open", "TIOCSWINSZ on an unopened primary is not ENOTTY");
	int ps = open(slave, O_RDWR | O_NOCTTY);
	result(ps >= 0, "slave-open", "open of the replica (O_NOCTTY) failed");
	result(ioctl(m, TIOCSWINSZ, &ws) == 0, "winsize-set", "TIOCSWINSZ on the master");
	drain_fd = m;
	if (strncmp(only, "susp", 5) == 0) {
		goto susp;
	}
	if (strncmp(only, "hup", 4) == 0) {
		goto hup;
	}
	if (strncmp(only, "forkpty", 8) == 0) {
		goto forkpty;
	}

	/* sanity, no tty involved: a child in pause() dies from SIGKILL */
	pid = fork();
	if (pid == 0) {
		pause();
		_exit(93);
	}
	usleep(200000);
	kill(pid, SIGKILL);
	int w = reap(pid, &st, 0, 3000);
	result(w == pid && WIFSIGNALED(st) && WTERMSIG(st) == SIGKILL, "pause-kill", "a child in pause() survived SIGKILL");

	/* child: session leader on the slave; reports, echoes a line, then waits for ^C */
	pid = fork();
	if (pid == 0) {
		close(m);
		close(ps);
		signal(SIGINT, SIG_DFL);        /* a shell's background job inherits SIGINT ignored */
		setsid();
		int s = open(slave, O_RDWR);
		if (s < 0) {
			_exit(90);
		}
		dup2(s, 0); dup2(s, 1); dup2(s, 2);
		struct winsize w;
		ioctl(0, TIOCGWINSZ, &w);
		int t = open("/dev/tty", O_RDWR);
		dprintf(1, "CHILD sid=%d pid=%d tpgrp=%d pgrp=%d devtty=%d ws=%dx%d END\n", (int)tcgetsid(0), (int)getpid(),
		    (int)tcgetpgrp(0), (int)getpgrp(), t >= 0, w.ws_row, w.ws_col);
		char line[256];
		ssize_t n = read(0, line, sizeof(line) - 1);
		if (n <= 0) {
			_exit(91);
		}
		while (n > 0 && (line[n - 1] == '\n' || line[n - 1] == '\r')) {
			n--;
		}
		line[n] = 0;
		dprintf(1, "CHILD-GOT[%s]\n", line);
		/* wait for ^C */
		for (;;) {
			usleep(100000);
		}
	}
	int ok = readfor(m, "END", buf, sizeof(buf), 5000);
	char exp[160];
	snprintf(exp, sizeof(exp), "sid=%d pid=%d tpgrp=%d pgrp=%d devtty=1", (int)pid, (int)pid, (int)pid, (int)pid);
	dprintf(1, "     slave says: %s", strstr(buf, "CHILD") ? strstr(buf, "CHILD") : buf);
	result(ok && strstr(buf, exp) != NULL, "ctty", "child is not the session leader with the slave as ctty");
	result(strstr(buf, "ws=33x77") != NULL, "winsize", "the slave does not see 33x77");
	write(m, "hello pty\n", 10);
	ok = readfor(m, "CHILD-GOT[hello pty]", buf, sizeof(buf), 5000);
	result(ok && strstr(buf, "hello pty\r\n") != NULL, "echo", "no echo (with ONLCR) and line read by the slave");
	write(m, "\003", 1);
	st = 0;
	w = reap(pid, &st, 0, 5000);
	if (w != pid) {
		dprintf(1, "     isig: waitpid %d st 0x%x\n", w, st);
	}
	result(w == pid && WIFSIGNALED(st) && WTERMSIG(st) == SIGINT, "isig", "^C did not kill the child with SIGINT");
	if (w != pid) {
		killreap(pid, "isig");
	}

susp:
	/*
	 * ^Z stops a job, as under a shell: the session leader on the slave starts a job in its own process group,
	 * makes it the foreground group and waits for it with WUNTRACED. (A session leader alone is not stopped by
	 * ^Z: its process group is orphaned, and POSIX discards tty stop signals to orphaned groups.)
	 * Each part after the first runs on a new pty, as programs normally do.
	 */
	if (strncmp(only, "all", 4) == 0) {
		close(ps);
		m = open_master(slave, sizeof(slave));
		ps = m >= 0 ? open(slave, O_RDWR | O_NOCTTY) : -1;
		drain_fd = m;
		dprintf(1, "     susp on %s\n", slave);
	}
	pid = fork();
	if (pid == 0) {
		close(m);
		close(ps);
		setsid();
		int s = open(slave, O_RDWR);
		dup2(s, 0); dup2(s, 1); dup2(s, 2);
		pid_t j = fork();
		if (j == 0) {
			signal(SIGTSTP, SIG_DFL);
			setpgid(0, 0);
			for (;;) {
				usleep(100000);
			}
		}
		setpgid(j, j);
		tcsetpgrp(0, j);
		dprintf(1, "READY2 job=%d tpgrp=%d\n", (int)j, (int)tcgetpgrp(0));
		int js = 0;
		pid_t r = waitpid(j, &js, WUNTRACED);
		tcsetpgrp(0, getpgrp());
		dprintf(1, "JOB r=%d stopped=%d sig=%d END2\n", (int)r, r == j && WIFSTOPPED(js), r == j ? WSTOPSIG(js) : -1);
		kill(j, SIGKILL);
		waitpid(j, &js, 0);
		_exit(0);
	}
	ok = readfor(m, "READY2", buf, sizeof(buf), 5000);
	dprintf(1, "     %s", ok ? strstr(buf, "READY2") : "no READY2\n");
	usleep(200000);
	write(m, "\032", 1);
	ok = readfor(m, "END2", buf, sizeof(buf), 5000);
	dprintf(1, "     %s", ok ? strstr(buf, "JOB") : "no END2\n");
	result(ok && strstr(buf, "stopped=1 sig=18") != NULL, "susp", "^Z did not stop the foreground job with SIGTSTP");
	st = 0;
	if (reap(pid, &st, 0, 3000) != pid) {
		killreap(pid, "susp");
	}
	if (strncmp(only, "susp", 5) == 0) {
		goto done;
	}
hup:
	close(ps);
	if (strncmp(only, "all", 4) == 0) {
		m = open_master(slave, sizeof(slave));
		drain_fd = m;
		dprintf(1, "     hup on %s\n", slave);
	}

	/* hangup: the master closes, the slave sees EOF */
	pid = fork();
	if (pid == 0) {
		close(m);
		setsid();
		signal(SIGHUP, SIG_IGN);
		int s = open(slave, O_RDWR);
		write(s, "READY3\n", 7);
		char c;
		ssize_t r = read(s, &c, 1);
		_exit(r == 0 ? 0 : (r < 0 ? 10 + errno % 50 : 3));
	}
	readfor(m, "READY3", buf, sizeof(buf), 5000);
	drain_fd = -1;
	close(m);
	w = reap(pid, &st, 0, 5000);
	result(w == pid && WIFEXITED(st) && (WEXITSTATUS(st) == 0 || WEXITSTATUS(st) == 10 + EIO), "hup",
	    "the slave's read did not end with EOF/EIO after the master closed");
	if (w != pid) {
		killreap(pid, "hup");
	}
	if (strncmp(only, "hup", 4) == 0) {
		goto done;
	}
forkpty:;

	/* openpty / forkpty (libSystem on macOS) */
	int am, as;
	char an[128];
	ok = openpty(&am, &as, an, NULL, &ws) == 0;
	result(ok, "openpty", "openpty failed");
	if (ok) {
		dprintf(1, "     openpty: %s\n", an);
		close(am);
		close(as);
	}
	int fm;
	pid = forkpty(&fm, an, NULL, &ws);
	if (pid == 0) {
		struct winsize w2;
		ioctl(0, TIOCGWINSZ, &w2);
		dprintf(1, "FORKPTY tty=%s sid-ok=%d ws=%dx%d\n", ttyname(0), tcgetsid(0) == getpid(), w2.ws_row, w2.ws_col);
		_exit(0);
	}
	ok = pid > 0 && readfor(fm, "ws=33x77", buf, sizeof(buf), 5000) && strstr(buf, "sid-ok=1");
	result(ok, "forkpty", pid < 0 ? "forkpty failed" : buf);
	if (pid > 0 && reap(pid, &st, 0, 3000) != pid) {
		killreap(pid, "forkpty");
	}
done:
	dprintf(1, "ptytest: %d failure(s)\n", nfail);
	return nfail;
}
