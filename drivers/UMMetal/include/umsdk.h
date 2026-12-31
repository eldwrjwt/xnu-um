/*
 * Minimal hand-written declarations for building UMMetal without an Apple SDK (P-G4).
 * Only the public C ABI of libobjc, CoreFoundation, IOKit and libSystem that UMMetal calls is declared here,
 * written from the documented public interfaces. The link stubs (.tbd) are generated locally from the user's own
 * dyld cache (scratch/metal/tools/exports.py) and are never part of this tree.
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#ifndef UMSDK_H
#define UMSDK_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include <stdarg.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ---- libSystem */
typedef struct __sFILE FILE;
extern FILE *__stderrp;
extern FILE *__stdoutp;
#define stdout __stdoutp
#define stderr __stderrp
int fprintf(FILE *, const char *, ...) __attribute__((format(printf, 2, 3)));
int snprintf(char *, size_t, const char *, ...) __attribute__((format(printf, 3, 4)));
int printf(const char *, ...) __attribute__((format(printf, 1, 2)));
int vsnprintf(char *, size_t, const char *, va_list) __attribute__((format(printf, 3, 0)));
int fflush(FILE *);
char *getenv(const char *);
size_t strlen(const char *);
int strcmp(const char *, const char *);
int strncmp(const char *, const char *, size_t);
char *strstr(const char *, const char *);
char *strrchr(const char *, int);
size_t strlcat(char *, const char *, size_t);
void *calloc(size_t, size_t);
void free(void *);
void *memset(void *, int, size_t);
void *memcpy(void *, const void *, size_t);
int getpid(void);
int access(const char *, int);
int setenv(const char *, const char *, int);
const char *getprogname(void);
void *dlopen(const char *, int);
void *dlsym(void *, const char *);
char *dlerror(void);
#define RTLD_LAZY 0x1
#define RTLD_NOW  0x2
#define RTLD_NOLOAD 0x10
typedef struct { const char *dli_fname; void *dli_fbase; const char *dli_sname; void *dli_saddr; } Dl_info;
int dladdr(const void *, Dl_info *);
/* signals (Darwin x86_64 layout), for the test tool's crash reporter */
typedef struct { int si_signo, si_errno, si_code, si_pid; unsigned si_uid; int si_status; void *si_addr;
	long si_value; long si_band; unsigned long __pad[7]; } siginfo_t;
struct sigaction { void (*sa_sigaction_)(int, siginfo_t *, void *); unsigned sa_mask; int sa_flags; };
int sigaction(int, const struct sigaction *, struct sigaction *);
void _exit(int) __attribute__((noreturn));
#define SIGILL 4
#define SIGTRAP 5
#define SIGABRT 6
#define SIGBUS 10
#define SIGSEGV 11
#define SA_SIGINFO 0x0040
#define SA_ONSTACK 0x0001
#define UM_UC_MCONTEXT_OFF 48      /* ucontext_t.uc_mcontext (struct __darwin_mcontext64 *) */
#define UM_MC_RIP_OFF (16 + 16 * 8) /* __darwin_x86_exception_state64, then rax..r15, rip */
#define UM_MC_RBP_OFF (16 + 6 * 8)
void syslog(int, const char *, ...) __attribute__((format(printf, 2, 3)));
#define LOG_ERR    3
#define LOG_NOTICE 5

/* M2: allocation, time, threads, locks, blocks, files */
void *malloc(size_t);
void *realloc(void *, size_t);
int memcmp(const void *, const void *, size_t);
void *memmove(void *, const void *, size_t);
int usleep(unsigned int);
int sched_yield(void);
uint64_t mach_absolute_time(void);
typedef struct { uint32_t numer, denom; } mach_timebase_info_data_t;
int mach_timebase_info(mach_timebase_info_data_t *);
/* <time.h> clock_gettime_nsec_np; clockid_t values _CLOCK_PROCESS_CPUTIME_ID 12, _CLOCK_THREAD_CPUTIME_ID 16 */
uint64_t clock_gettime_nsec_np(int);
#define UM_CLOCK_PROCESS_CPUTIME_ID 12
#define UM_CLOCK_THREAD_CPUTIME_ID 16
typedef struct { uint32_t _os_unfair_lock_opaque; } os_unfair_lock;
#define OS_UNFAIR_LOCK_INIT ((os_unfair_lock){ 0 })
void os_unfair_lock_lock(os_unfair_lock *);
void os_unfair_lock_unlock(os_unfair_lock *);
typedef struct _opaque_pthread_t *pthread_t;
int pthread_create(pthread_t *, const void *attr, void *(*)(void *), void *);
int pthread_detach(pthread_t);
typedef struct dispatch_semaphore_s *dispatch_semaphore_t;
dispatch_semaphore_t dispatch_semaphore_create(long);
long dispatch_semaphore_wait(dispatch_semaphore_t, uint64_t timeout);
long dispatch_semaphore_signal(dispatch_semaphore_t);
#define DISPATCH_TIME_FOREVER (~0ull)
void *_Block_copy(const void *);
void _Block_release(const void *);
FILE *fopen(const char *, const char *);
size_t fwrite(const void *, size_t, size_t, FILE *);
int fclose(FILE *);
char *fgets(char *, int, FILE *);

/* M3: files, dispatch data */
typedef long ssize_t;
typedef int64_t off_t;
int open(const char *, int, ...);
ssize_t pread(int, void *, size_t, off_t);
off_t lseek(int, off_t, int);
int close(int);
#define O_RDONLY  0x0000
#define O_WRONLY  0x0001
#define O_CREAT   0x0200
#define O_TRUNC   0x0400
ssize_t write(int, const void *, size_t);
#define O_CLOEXEC 0x01000000
#define SEEK_END  2
typedef struct dispatch_data_s *dispatch_data_t;   /* an object pointer either way (OS_OBJECT_USE_OBJC or not) */
dispatch_data_t dispatch_data_create_map(dispatch_data_t, const void **buffer, size_t *size);   /* +1 */
size_t dispatch_data_get_size(dispatch_data_t);
dispatch_data_t dispatch_data_create(const void *, size_t, void *queue, void *destructor);   /* NULL destructor: copies */
void dispatch_release(void *);

typedef unsigned int mach_port_t;
typedef int kern_return_t;
extern mach_port_t mach_task_self_;
#define mach_task_self() mach_task_self_
typedef uint64_t mach_vm_address_t;
typedef uint64_t mach_vm_size_t;
/* vm_protect (mach/vm_map.h; public): used to retarget one import slot (surface steering, um_surfwin.c) */
typedef int vm_prot_t;
#define VM_PROT_READ  0x1
#define VM_PROT_WRITE 0x2
#define VM_PROT_COPY  0x10
kern_return_t vm_protect(mach_port_t, uintptr_t address, uintptr_t size, int set_maximum, vm_prot_t);
/* mach_vm_region (mach/mach_vm.h; public), flavor VM_REGION_BASIC_INFO_64: info[0] is the current protection */
#define UM_VM_REGION_BASIC_INFO_64 9
#define UM_VM_REGION_BASIC_INFO_COUNT_64 9u
kern_return_t mach_vm_region(mach_port_t, mach_vm_address_t *, mach_vm_size_t *, int flavor, int *info, uint32_t *count,
    mach_port_t *object_name);
/* dyld image callbacks (mach-o/dyld.h; public) */
struct mach_header;
void _dyld_register_func_for_add_image(void (*)(const struct mach_header *, intptr_t));

/* ---- CoreFoundation */
typedef const void *CFTypeRef;
typedef const struct __CFString *CFStringRef;
typedef const struct __CFAllocator *CFAllocatorRef;
typedef const struct __CFArray *CFArrayRef;
typedef const struct __CFNumber *CFNumberRef;
typedef const struct __CFData *CFDataRef;
typedef long CFIndex;
typedef unsigned long CFTypeID;
typedef uint32_t CFStringEncoding;
typedef unsigned long CFOptionFlags;
#define kCFStringEncodingUTF8 0x08000100u
enum { kCFNumberSInt64Type = 4 };
extern const CFAllocatorRef kCFAllocatorDefault;
CFStringRef CFStringCreateWithCString(CFAllocatorRef, const char *, CFStringEncoding);
bool CFStringGetCString(CFStringRef, char *, CFIndex, CFStringEncoding);
CFTypeID CFGetTypeID(CFTypeRef);
CFTypeID CFArrayGetTypeID(void);
CFTypeID CFStringGetTypeID(void);
CFTypeID CFNumberGetTypeID(void);
CFTypeID CFDataGetTypeID(void);
bool CFNumberGetValue(CFNumberRef, int, void *);
const uint8_t *CFDataGetBytePtr(CFDataRef);
CFIndex CFDataGetLength(CFDataRef);
CFIndex CFArrayGetCount(CFArrayRef);
CFArrayRef CFArrayCreateCopy(CFAllocatorRef, CFArrayRef);
const void *CFArrayGetValueAtIndex(CFArrayRef, CFIndex);
CFTypeRef CFRetain(CFTypeRef);
void CFRelease(CFTypeRef);
/* M3: errors, dictionaries, arrays, URLs (callbacks are opaque here: only their addresses are passed) */
typedef struct __CFError *CFErrorRef;
typedef const struct __CFURL *CFURLRef;
typedef const struct __CFDictionary *CFDictionaryRef;
struct um_cf_callbacks;
extern const struct um_cf_callbacks kCFTypeDictionaryKeyCallBacks, kCFTypeDictionaryValueCallBacks;
extern const struct um_cf_callbacks kCFTypeArrayCallBacks;
extern const CFStringRef kCFErrorLocalizedDescriptionKey;
CFDictionaryRef CFDictionaryCreate(CFAllocatorRef, const void **keys, const void **values, CFIndex,
    const struct um_cf_callbacks *, const struct um_cf_callbacks *);
CFArrayRef CFArrayCreate(CFAllocatorRef, const void **values, CFIndex, const struct um_cf_callbacks *);
CFErrorRef CFErrorCreate(CFAllocatorRef, CFStringRef domain, CFIndex code, CFDictionaryRef userInfo);
CFTypeRef CFAutorelease(CFTypeRef);
typedef const struct __CFNumber *CFNumberRef;
enum { kCFNumberSInt32Type = 3 };
CFNumberRef CFNumberCreate(CFAllocatorRef, CFIndex theType, const void *valuePtr);
bool CFURLGetFileSystemRepresentation(CFURLRef, bool resolveAgainstBase, uint8_t *buffer, CFIndex maxBufLen);
CFIndex CFStringGetLength(CFStringRef);
CFIndex CFStringGetMaximumSizeForEncoding(CFIndex, CFStringEncoding);
typedef struct __CFDictionary *CFMutableDictionaryRef;
CFTypeID CFDictionaryGetTypeID(void);
const void *CFDictionaryGetValue(CFDictionaryRef, const void *key);
CFMutableDictionaryRef CFDictionaryCreateMutableCopy(CFAllocatorRef, CFIndex capacity, CFDictionaryRef);
CFMutableDictionaryRef CFDictionaryCreateMutable(CFAllocatorRef, CFIndex capacity, const struct um_cf_callbacks *,
    const struct um_cf_callbacks *);
void CFDictionarySetValue(CFMutableDictionaryRef, const void *key, const void *value);
bool CFEqual(CFTypeRef, CFTypeRef);

/* ---- IOKit */
typedef mach_port_t io_object_t;
typedef io_object_t io_service_t;
typedef io_object_t io_connect_t;
typedef io_object_t io_registry_entry_t;
typedef kern_return_t IOReturn;
typedef uint32_t IOOptionBits;
#define kIOReturnSuccess 0
#define kIOMapAnywhere   0x00000001u
#define kIOReturnTimeout ((IOReturn)0xe00002d6)
kern_return_t IOConnectCallMethod(io_connect_t, uint32_t, const uint64_t *, uint32_t, const void *, size_t, uint64_t *,
    uint32_t *, void *, size_t *);
kern_return_t IOConnectUnmapMemory64(io_connect_t, uint32_t, mach_port_t, mach_vm_address_t);
kern_return_t IOObjectRetain(io_object_t);
kern_return_t IOObjectRelease(io_object_t);
CFTypeRef IORegistryEntryCreateCFProperty(io_registry_entry_t, CFStringRef, CFAllocatorRef, IOOptionBits);
kern_return_t IORegistryEntryGetRegistryEntryID(io_registry_entry_t, uint64_t *);
kern_return_t IOServiceOpen(io_service_t, mach_port_t, uint32_t, io_connect_t *);
kern_return_t IOServiceClose(io_connect_t);
CFDictionaryRef IOServiceMatching(const char *);   /* returns a +1 dictionary */
io_service_t IOServiceGetMatchingService(mach_port_t, CFDictionaryRef);   /* consumes the dictionary */
kern_return_t IOObjectGetClass(io_object_t, char name[128]);
kern_return_t IOConnectCallScalarMethod(io_connect_t, uint32_t, const uint64_t *, uint32_t, uint64_t *, uint32_t *);
kern_return_t IOConnectMapMemory64(io_connect_t, uint32_t, mach_port_t, mach_vm_address_t *, mach_vm_size_t *,
    IOOptionBits);

/* ---- libobjc (public runtime C API). In Objective-C, id/Class/SEL are compiler builtins. */
#ifndef __OBJC__
typedef struct objc_class *Class;
typedef struct objc_object *id;
typedef struct objc_selector *SEL;
#endif
typedef struct objc_method *Method;
typedef void (*IMP)(void);   /* strict dispatch prototypes: cast to the exact type */
typedef signed char BOOL;
struct objc_super { id receiver; Class super_class; };
#ifdef __OBJC__
@class Protocol;
#else
typedef struct objc_object Protocol;
#endif
Class objc_getClass(const char *);
Protocol *objc_getProtocol(const char *);
bool class_addProtocol(Class, Protocol *);
bool class_conformsToProtocol(Class, Protocol *);
struct objc_method_description { SEL name; char *types; };
struct objc_method_description protocol_getMethodDescription(Protocol *, SEL, bool isRequired, bool isInstance);
Class object_getClass(id);
const char *object_getClassName(id);
const char *class_getName(Class);
Class class_getSuperclass(Class);
Method *class_copyMethodList(Class, unsigned int *);
Method class_getInstanceMethod(Class, SEL);
bool class_addMethod(Class, SEL, IMP, const char *);
bool class_respondsToSelector(Class, SEL);
struct objc_method_description *protocol_copyMethodDescriptionList(Protocol *, bool isRequired, bool isInstance,
    unsigned int *count);
Protocol **protocol_copyProtocolList(Protocol *, unsigned int *count);
const char *protocol_getName(Protocol *);
SEL method_getName(Method);
const char *method_getTypeEncoding(Method);
IMP method_getImplementation(Method);
IMP method_setImplementation(Method, IMP);
const char *sel_getName(SEL);
SEL sel_registerName(const char *);
void *objc_autoreleasePoolPush(void);
void objc_autoreleasePoolPop(void *);
void objc_msgSend(void);       /* strict dispatch prototypes: cast to the exact function type at each call */
void objc_msgSendSuper(void);  /* likewise */
typedef void (*objc_uncaught_exception_handler)(id);
objc_uncaught_exception_handler objc_setUncaughtExceptionHandler(objc_uncaught_exception_handler);
#ifndef nil
#define nil ((id)0)
#endif

#ifdef __cplusplus
}
#endif
#endif
