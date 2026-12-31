/*
 * Minimal Darwin (macOS 26 x86_64) libc declarations for the tty tests: there is no SDK in the build images.
 * Values are from xnu bsd/sys/{fcntl,ttycom,signal,wait,errno,poll}.h. Copyright (c) 2026 xnu-um contributors.
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#ifndef TTY_DARWIN_H
#define TTY_DARWIN_H
typedef long ssize_t;
typedef unsigned long size_t;
typedef int pid_t;
#define NULL ((void *)0)
#define O_RDWR      0x0002
#define O_NOCTTY    0x20000
#define EIO         5
#define SIGHUP      1
#define SIGINT      2
#define SIGKILL     9
#define SIGTSTP     18
#define SIG_DFL     ((void (*)(int))0)
#define SIG_IGN     ((void (*)(int))1)
#define WNOHANG     1
#define WUNTRACED   2
#define WIFEXITED(s)   (((s) & 0177) == 0)
#define WEXITSTATUS(s) (((s) >> 8) & 0xff)
#define WIFSTOPPED(s)  (((s) & 0177) == 0177)
#define WSTOPSIG(s)    ((s) >> 8)
#define WIFSIGNALED(s) (((s) & 0177) != 0177 && ((s) & 0177) != 0)
#define WTERMSIG(s)    ((s) & 0177)
#define POLLIN      0x0001
struct winsize { unsigned short ws_row, ws_col, ws_xpixel, ws_ypixel; };
struct pollfd { int fd; short events, revents; };
#define TIOCSWINSZ  0x80087467UL        /* _IOW('t', 103, struct winsize) */
#define TIOCGWINSZ  0x40087468UL        /* _IOR('t', 104, struct winsize) */
int open(const char *, int, ...);
int close(int);
ssize_t read(int, void *, size_t);
ssize_t write(int, const void *, size_t);
int dup2(int, int);
int ioctl(int, unsigned long, ...);
int poll(struct pollfd *, unsigned int, int);
pid_t fork(void);
void _exit(int) __attribute__((noreturn));
pid_t setsid(void);
pid_t getpid(void);
pid_t getpgrp(void);
pid_t tcgetpgrp(int);
int tcsetpgrp(int, pid_t);
int setpgid(pid_t, pid_t);
pid_t tcgetsid(int);
int kill(pid_t, int);
pid_t waitpid(pid_t, int *, int);
int pause(void);
int usleep(unsigned int);
void (*signal(int, void (*)(int)))(int);
int posix_openpt(int);
int grantpt(int);
int unlockpt(int);
char *ptsname(int);
char *ttyname(int);
int openpty(int *, int *, char *, void *, struct winsize *);
pid_t forkpty(int *, char *, void *, struct winsize *);
int *__error(void);
#define errno (*__error())
char *strerror(int);
char *strstr(const char *, const char *);
int strncmp(const char *, const char *, size_t);
size_t strlen(const char *);
int snprintf(char *, size_t, const char *, ...);
int dprintf(int, const char *, ...);
#endif
