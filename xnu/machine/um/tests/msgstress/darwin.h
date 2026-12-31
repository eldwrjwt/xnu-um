/*
 * Minimal Darwin (macOS 26 x86_64) declarations for msgstress: there is no SDK in the build images. Values are from
 * xnu bsd/sys/{mman,wait}.h, osfmk/mach/{message,port,vm_statistics}.h (LP64 user layouts).
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#ifndef MSGSTRESS_DARWIN_H
#define MSGSTRESS_DARWIN_H
typedef long ssize_t;
typedef unsigned long size_t;
typedef unsigned long uint64_t;
typedef unsigned int uint32_t;
typedef int pid_t;
typedef long off_t;
#define NULL ((void *)0)

#define PROT_READ   0x01
#define PROT_WRITE  0x02
#define MAP_PRIVATE 0x0002
#define MAP_ANON    0x1000
#define MAP_FAILED  ((void *)-1)
#define WIFEXITED(s)   (((s) & 0177) == 0)
#define WEXITSTATUS(s) (((s) >> 8) & 0xff)

ssize_t write(int, const void *, size_t);
pid_t fork(void);
void _exit(int) __attribute__((noreturn));
pid_t getpid(void);
pid_t waitpid(pid_t, int *, int);
int usleep(unsigned int);
void *mmap(void *, size_t, int, int, int, off_t);
int munmap(void *, size_t);
typedef struct _opaque_pthread_t *pthread_t;
int pthread_create(pthread_t *, const void *, void *(*)(void *), void *);
int pthread_join(pthread_t, void **);
int *__error(void);
#define errno (*__error())
size_t strlen(const char *);
void *memset(void *, int, size_t);
void *malloc(size_t);
void free(void *);
long strtol(const char *, char **, int);
int snprintf(char *, size_t, const char *, ...);

/* Mach */
typedef int kern_return_t;
typedef unsigned int mach_port_t;
typedef mach_port_t mach_port_name_t;
typedef unsigned long vm_address_t;
typedef unsigned long vm_size_t;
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
typedef struct {
	unsigned int msgh_descriptor_count;
} mach_msg_body_t;
#pragma pack(push, 4)
typedef struct {
	void *address;
	unsigned int deallocate: 8, copy: 8, pad1: 8, type: 8;
	unsigned int size;
} mach_msg_ool_descriptor_t;
#pragma pack(pop)
#define MACH_PORT_NULL            0
#define MACH_PORT_RIGHT_RECEIVE   1
#define MACH_MSG_TYPE_MAKE_SEND   20
#define MACH_MSGH_BITS(r, l)      ((r) | ((l) << 8))
#define MACH_MSGH_BITS_COMPLEX    0x80000000U
#define MACH_MSG_OOL_DESCRIPTOR   1
#define MACH_MSG_PHYSICAL_COPY    0
#define MACH_MSG_VIRTUAL_COPY     1
#define MACH_SEND_MSG             0x00000001
#define MACH_RCV_MSG              0x00000002
#define VM_FLAGS_ANYWHERE         0x0001
kern_return_t mach_msg(mach_msg_header_t *, int, unsigned int, unsigned int, mach_port_name_t, unsigned int, mach_port_name_t);
kern_return_t mach_port_allocate(mach_port_t, unsigned int, mach_port_name_t *);
kern_return_t vm_allocate(mach_port_t, vm_address_t *, vm_size_t, int);
kern_return_t vm_deallocate(mach_port_t, vm_address_t, vm_size_t);
uint64_t mach_absolute_time(void);
struct mach_timebase_info { uint32_t numer, denom; };
kern_return_t mach_timebase_info(struct mach_timebase_info *);
_Static_assert(sizeof(mach_msg_ool_descriptor_t) == 16, "LP64 OOL descriptor");
#endif
