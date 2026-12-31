/*
 * Minimal Darwin (macOS 26 x86_64) libc / Mach declarations for perfbench: there is no SDK in the build images.
 * Values are from xnu bsd/sys/{fcntl,mman,wait,signal}.h and osfmk/mach/{message,port,sync_policy}.h.
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#ifndef PERFBENCH_DARWIN_H
#define PERFBENCH_DARWIN_H
typedef long ssize_t;
typedef unsigned long size_t;
typedef unsigned long uint64_t;
typedef unsigned int uint32_t;
typedef int pid_t;
typedef long off_t;
typedef unsigned short mode_t;
#define NULL ((void *)0)

#define O_RDONLY    0x0000
#define O_WRONLY    0x0001
#define O_RDWR      0x0002
#define O_CREAT     0x0200
#define O_TRUNC     0x0400
#define O_EXCL      0x0800
#define MAP_SHARED  0x0001
#define PROT_READ   0x01
#define PROT_WRITE  0x02
#define MAP_PRIVATE 0x0002
#define MAP_ANON    0x1000
#define MAP_FAILED  ((void *)-1)
#define SIGKILL     9
#define WNOHANG     1
#define WIFEXITED(s)   (((s) & 0177) == 0)
#define WEXITSTATUS(s) (((s) >> 8) & 0xff)

int open(const char *, int, ...);
int close(int);
ssize_t read(int, void *, size_t);
ssize_t write(int, const void *, size_t);
int fsync(int);
int mkdir(const char *, mode_t);
int pipe(int[2]);
int dup2(int, int);
pid_t fork(void);
int execve(const char *, char *const[], char *const[]);
void _exit(int) __attribute__((noreturn));
pid_t getpid(void);
pid_t getppid(void);
int kill(pid_t, int);
pid_t waitpid(pid_t, int *, int);
int usleep(unsigned int);
void *mmap(void *, size_t, int, int, int, off_t);
int munmap(void *, size_t);
int ftruncate(int, off_t);
int shm_open(const char *, int, ...);
int shm_unlink(const char *);
/* 64-bit inode variants (the plain symbols are the legacy 32-bit-inode ABI on x86_64) */
int stat(const char *, void *) __asm("_stat$INODE64");
char ***_NSGetEnviron(void);
#define environ (*_NSGetEnviron())

typedef void *posix_spawn_file_actions_t;
int posix_spawn(pid_t *, const char *, const posix_spawn_file_actions_t *, const void *, char *const[], char *const[]);
int posix_spawn_file_actions_init(posix_spawn_file_actions_t *);
int posix_spawn_file_actions_addopen(posix_spawn_file_actions_t *, int, const char *, int, mode_t);
int posix_spawn_file_actions_destroy(posix_spawn_file_actions_t *);

typedef struct _opaque_pthread_t *pthread_t;
int pthread_create(pthread_t *, const void *, void *(*)(void *), void *);
int pthread_join(pthread_t, void **);

int *__error(void);
#define errno (*__error())
char *strerror(int);
int strcmp(const char *, const char *);
size_t strlen(const char *);
void *memset(void *, int, size_t);
void *memcpy(void *, const void *, size_t);
void *malloc(size_t);
void free(void *);
long strtol(const char *, char **, int);
int snprintf(char *, size_t, const char *, ...);
int dprintf(int, const char *, ...);

/* Mach */
typedef int kern_return_t;
typedef unsigned int mach_port_t;
typedef mach_port_t mach_port_name_t;
extern mach_port_t mach_task_self_;
#define mach_task_self() mach_task_self_
typedef struct {
	unsigned int msgh_bits;
	unsigned int msgh_size;
	mach_port_t msgh_remote_port;
	mach_port_t msgh_local_port;
	mach_port_name_t msgh_voucher_port;
	int msgh_id;
} mach_msg_header_t;
#define MACH_PORT_NULL            0
#define MACH_PORT_RIGHT_RECEIVE   1
#define MACH_MSG_TYPE_MOVE_SEND_ONCE 18
#define MACH_MSG_TYPE_COPY_SEND   19
#define MACH_MSG_TYPE_MAKE_SEND   20
#define MACH_MSG_TYPE_MAKE_SEND_ONCE 21
#define MACH_MSGH_BITS(r, l)      ((r) | ((l) << 8))
#define MACH_SEND_MSG             0x00000001
#define MACH_RCV_MSG              0x00000002
kern_return_t mach_msg(mach_msg_header_t *, int, unsigned int, unsigned int, mach_port_name_t, unsigned int, mach_port_name_t);
kern_return_t mach_port_allocate(mach_port_t, unsigned int, mach_port_name_t *);
kern_return_t mach_port_insert_right(mach_port_t, mach_port_name_t, mach_port_t, unsigned int);
typedef mach_port_t semaphore_t;
kern_return_t semaphore_create(mach_port_t, semaphore_t *, int, int);
kern_return_t semaphore_signal(semaphore_t);
uint64_t mach_absolute_time(void);
struct mach_timebase_info { uint32_t numer, denom; };
kern_return_t mach_timebase_info(struct mach_timebase_info *);
#endif
