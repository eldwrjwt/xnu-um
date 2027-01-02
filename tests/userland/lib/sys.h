/*
 * xnu-um tests/userland shim: Darwin x86_64 user ABI constants and structures, written from the
 * XNU sources (bsd/kern/syscalls.master, osfmk/kern/syscall_sw.c, bsd/sys/ headers, osfmk/mach/ headers,
 * osfmk/i386/cpu_capabilities.h) for raw-syscall static test binaries. No Apple headers or libraries.
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#ifndef UM_USERLAND_SYS_H
#define UM_USERLAND_SYS_H

typedef unsigned char u8;
typedef unsigned short u16;
typedef unsigned int u32;
typedef unsigned long u64;
typedef signed char s8;
typedef short s16;
typedef int s32;
typedef long s64;
typedef unsigned long size_t;
#define NULL ((void *)0)

/* ---- BSD syscalls (bsd/kern/syscalls.master) ---- */
enum {
	SYS_exit = 1, SYS_fork = 2, SYS_read = 3, SYS_write = 4, SYS_open = 5, SYS_close = 6, SYS_wait4 = 7,
	SYS_unlink = 10, SYS_getpid = 20, SYS_getuid = 24, SYS_access = 33, SYS_kill = 37, SYS_getppid = 39,
	SYS_pipe = 42, SYS_sigaction = 46, SYS_sigprocmask = 48, SYS_reboot = 55, SYS_execve = 59,
	SYS_msync = 65, SYS_munmap = 73, SYS_mprotect = 74, SYS_dup2 = 90, SYS_fcntl = 92, SYS_select = 93, SYS_fsync = 95,
	SYS_gettimeofday = 116, SYS_mkdir = 136, SYS_rmdir = 137, SYS_sigreturn = 184, SYS_mmap = 197,
	SYS_lseek = 199, SYS_ftruncate = 201, SYS_sysctl = 202, SYS_posix_spawn = 244, SYS_stat64 = 338,
	SYS_fstat64 = 339, SYS_lstat64 = 340, SYS_getdirentries64 = 344, SYS_bsdthread_create = 360,
	SYS_bsdthread_terminate = 361, SYS_kqueue = 362, SYS_kevent = 363, SYS_bsdthread_register = 366,
	SYS_thread_selfid = 372, SYS_getattrlistbulk = 461, SYS_shared_region_check_np = 294,
	SYS_shared_region_map_and_slide_2_np = 536,
};

/* ---- Mach traps (osfmk/kern/syscall_sw.c) ---- */
enum {
	MACH_port_allocate_trap = 16, MACH_port_deallocate_trap = 18, MACH_port_insert_right_trap = 21,
	MACH_reply_port = 26, MACH_thread_self_trap = 27, MACH_task_self_trap = 28, MACH_host_self_trap = 29,
	MACH_semaphore_signal_trap = 33, MACH_semaphore_wait_trap = 36, MACH_semaphore_timedwait_trap = 38,
	MACH_macx_triggers = 51,
};

/* errno (bsd/sys/errno.h) */
enum { EPERM = 1, ENOENT = 2, ENOMEM = 12, EACCES = 13, EINTR = 4, EBADF = 9, ECHILD = 10, EAGAIN = 35, EFAULT = 14, EEXIST = 17,
       EINVAL = 22, ENOSYS = 78, ENOTSUP = 45 };

/* open (bsd/sys/fcntl.h) */
#define O_RDONLY 0x0000
#define O_WRONLY 0x0001
#define O_RDWR 0x0002
#define O_CREAT 0x0200
#define O_TRUNC 0x0400
#define O_NOCTTY 0x20000
#define O_DIRECTORY 0x100000

/* mmap (bsd/sys/mman.h) */
#define PROT_NONE 0
#define PROT_READ 1
#define PROT_WRITE 2
#define PROT_EXEC 4
#define MAP_SHARED 0x0001
#define MAP_PRIVATE 0x0002
#define MAP_FIXED 0x0010
#define MAP_ANON 0x1000
#define MAP_FAILED ((void *)-1)
#define F_ADDFILESIGS_RETURN 97 /* bsd/sys/fcntl.h */
#define MS_SYNC 0x0010

/* struct stat64 (bsd/sys/stat.h, __DARWIN_STRUCT_STAT64) */
struct timespec { s64 tv_sec; s64 tv_nsec; };
struct stat64 {
	s32 st_dev; u16 st_mode; u16 st_nlink; u64 st_ino; u32 st_uid; u32 st_gid; s32 st_rdev;
	struct timespec st_atimespec, st_mtimespec, st_ctimespec, st_birthtimespec;
	s64 st_size; s64 st_blocks; s32 st_blksize; u32 st_flags; u32 st_gen; s32 st_lspare; s64 st_qspare[2];
};
#define S_IFMT 0170000
#define S_IFDIR 0040000
#define S_IFREG 0100000

/* getdirentries64 (bsd/sys/dirent.h, __DARWIN_64_BIT_INO_T struct dirent) */
struct dirent64 { u64 d_ino; u64 d_seekoff; u16 d_reclen; u16 d_namlen; u8 d_type; char d_name[1024]; };

/* getattrlistbulk (bsd/sys/attr.h) */
struct attrlist { u16 bitmapcount; u16 reserved; u32 commonattr, volattr, dirattr, fileattr, forkattr; };
#define ATTR_BIT_MAP_COUNT 5
#define ATTR_CMN_NAME 0x00000001
#define ATTR_CMN_OBJTYPE 0x00000008
#define ATTR_CMN_RETURNED_ATTRS 0x80000000
struct attrreference { s32 attr_dataoffset; u32 attr_length; };
enum { VREG = 1, VDIR = 2 };

/* signals (bsd/sys/signal.h) */
enum { SIGTRAP = 5, SIGBUS = 10, SIGSEGV = 11, SIGUSR1 = 30, SIGUSR2 = 31, SIGCHLD = 20 };
#define SA_SIGINFO 0x0040
struct __sigaction { void *handler; void *tramp; u32 mask; s32 flags; };   /* kernel ABI */
struct sigaction_old { void *handler; u32 mask; s32 flags; };
/* struct user_ucontext64 (bsd/sys/ucontext.h) and __darwin_mcontext64 (osfmk/mach/i386/_structs.h) */
struct ucontext64 { s32 uc_onstack; u32 uc_sigmask; u64 ss_sp, ss_size; s32 ss_flags; s32 pad; u64 uc_link;
                    u64 uc_mcsize; u64 uc_mcontext64; };
struct mcontext64_head {
	u16 trapno; u16 cpu; u32 err; u64 faultvaddr;                                 /* exception state */
	u64 rax, rbx, rcx, rdx, rdi, rsi, rbp, rsp, r8, r9, r10, r11, r12, r13, r14, r15, rip, rflags, cs, fs, gs;
};
struct siginfo { s32 si_signo, si_errno, si_code; s32 si_pid; u32 si_uid; s32 si_status; void *si_addr; };

/* wait4 */
#define WEXITSTATUS(s) (((s) >> 8) & 0xff)
#define WIFEXITED(s) (((s) & 0x7f) == 0)

/* kqueue (bsd/sys/event.h) */
struct kevent { u64 ident; s16 filter; u16 flags; u32 fflags; s64 data; void *udata; };
#define EVFILT_READ (-1)
#define EVFILT_TIMER (-7)
#define EV_ADD 0x0001
#define EV_ENABLE 0x0004
#define EV_ONESHOT 0x0010

/* select: Darwin fd_set is 1024 bits of int32 words; struct timeval64 is { long; int } */
struct fd_set { s32 bits[32]; };
struct timeval { s64 tv_sec; s32 tv_usec; s32 pad; };

/* reboot (bsd/sys/reboot.h) */
#define RB_HALT 0x08

/* bsdthread (libpthread kern ABI) */
#define PTHREAD_START_CUSTOM 0x01000000

/* ---- Mach messages (osfmk/mach/message.h) ---- */
typedef u32 mach_port_t;
typedef s32 kern_return_t;
struct mach_msg_header { u32 bits; u32 size; u32 remote_port; u32 local_port; u32 voucher_port; s32 id; };
struct mach_port_descriptor { u32 name; u32 pad1; u16 pad2; u8 disposition; u8 type; };
#define MACH_MSG_TYPE_MOVE_RECEIVE 16
#define MACH_MSG_TYPE_MOVE_SEND 17
#define MACH_MSG_TYPE_MOVE_SEND_ONCE 18
#define MACH_MSG_TYPE_COPY_SEND 19
#define MACH_MSG_TYPE_MAKE_SEND 20
#define MACH_MSG_TYPE_MAKE_SEND_ONCE 21
#define MACH_MSGH_BITS(remote, local) ((remote) | ((local) << 8))
#define MACH_MSGH_BITS_COMPLEX 0x80000000u
#define MACH_SEND_MSG 0x00000001
#define MACH_RCV_MSG 0x00000002
#define MACH_SEND_TIMEOUT 0x00000010
#define MACH_RCV_TIMEOUT 0x00000100
#define MACH_PORT_RIGHT_RECEIVE 1
#define KERN_SUCCESS 0
#define KERN_OPERATION_TIMED_OUT 49
#define MACH_RCV_TIMED_OUT 0x10004003

/* ---- commpage (osfmk/i386/cpu_capabilities.h, 64-bit) ---- */
#define COMM_PAGE_BASE 0x00007fffffe00000ul
#define COMM_PAGE_SIGNATURE (COMM_PAGE_BASE + 0x000)
#define COMM_PAGE_CPU_CAPABILITIES64 (COMM_PAGE_BASE + 0x010)
#define COMM_PAGE_VERSION (COMM_PAGE_BASE + 0x01E)
#define COMM_PAGE_NCPUS (COMM_PAGE_BASE + 0x022)
#define COMM_PAGE_NT_TSC_BASE (COMM_PAGE_BASE + 0x050)
#define COMM_PAGE_NT_SCALE (COMM_PAGE_BASE + 0x058)
#define COMM_PAGE_NT_SHIFT (COMM_PAGE_BASE + 0x05c)
#define COMM_PAGE_NT_NS_BASE (COMM_PAGE_BASE + 0x060)
#define COMM_PAGE_NT_GENERATION (COMM_PAGE_BASE + 0x068)
#define kHasSSE2 0x00000004
#define k64Bit 0x00000200

/* ---- stubs (start.S) ---- */
long um_syscall(long n, long a, long b, long c, long d, long e, long f);
long um_mach_trap(long n, long a, long b, long c, long d, long e);
kern_return_t um_mach_msg_trap(void *msg, u32 option, u32 send_size, u32 rcv_size, u32 rcv_name, u32 timeout,
                               u32 notify);
void um_sigtramp(void);
void um_thread_start(void);
void um_wqthread_start(void);
u64 um_rdtsc(void);
int um_int3_rbx(void);
extern long um_last_rdx;

#define sys0(n) um_syscall((n), 0, 0, 0, 0, 0, 0)
#define sys1(n, a) um_syscall((n), (long)(a), 0, 0, 0, 0, 0)
#define sys2(n, a, b) um_syscall((n), (long)(a), (long)(b), 0, 0, 0, 0)
#define sys3(n, a, b, c) um_syscall((n), (long)(a), (long)(b), (long)(c), 0, 0, 0)
#define sys4(n, a, b, c, d) um_syscall((n), (long)(a), (long)(b), (long)(c), (long)(d), 0, 0)
#define sys5(n, a, b, c, d, e) um_syscall((n), (long)(a), (long)(b), (long)(c), (long)(d), (long)(e), 0)
#define sys6(n, a, b, c, d, e, f) um_syscall((n), (long)(a), (long)(b), (long)(c), (long)(d), (long)(e), (long)(f))

/* ---- libc-like helpers (sys.c) ---- */
void *memset(void *d, int c, size_t n);
void *memcpy(void *d, const void *s, size_t n);
void *memmove(void *d, const void *s, size_t n);
int memcmp(const void *a, const void *b, size_t n);
size_t strlen(const char *s);
int strcmp(const char *a, const char *b);
int um_write_all(int fd, const void *buf, size_t n);
void um_printf(const char *fmt, ...);        /* to um_out_fd; %d %u %x %p %s %c, l, flags 0 and -, width */
extern int um_out_fd;
__attribute__((noreturn)) void um_exit(int status);
long um_fork(void);                           /* 0 in the child, pid in the parent, -errno */
int um_pipe(int fds[2]);
void um_sleep_ms(long ms);                    /* select() timeout */
void *um_mmap(void *addr, size_t len, int prot, int flags, int fd, s64 off);

int um_main(int argc, char **argv, char **envp); /* provided by each program */
#endif
