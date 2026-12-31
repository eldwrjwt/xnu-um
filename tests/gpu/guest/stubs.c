/*
 * Link-time stand-ins for the handful of libSystem / IOKit / IOSurface / CoreFoundation exports the guest tests use (no SDK here). build.sh compiles
 * this twice into dylibs with the real install names; nothing from them runs: dyld binds umfbtest to the real
 * libraries in the shared cache. Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#ifdef STUB_LIBSYSTEM
unsigned int mach_task_self_;
void printf(void) {}
void setvbuf(void) {}
void *__stdoutp;
void sleep(void) {}
void strtol(void) {}
void posix_spawn(void) {}
void kill(void) {}
void waitpid(void) {}
void usleep(void) {}
void pthread_create(void) {}
void _exit(void) {}
void dyld_stub_binder(void) {}
#elif defined(STUB_IOSURFACE)
void IOSurfaceCreate(void) {}
void IOSurfaceGetID(void) {}
void IOSurfaceLock(void) {}
void IOSurfaceUnlock(void) {}
void IOSurfaceGetBaseAddress(void) {}
void IOSurfaceGetAllocSize(void) {}
const void *kIOSurfaceWidth, *kIOSurfaceHeight, *kIOSurfaceBytesPerElement, *kIOSurfacePixelFormat;
#elif defined(STUB_COREFOUNDATION)
void CFDictionaryCreateMutable(void) {}
void CFDictionarySetValue(void) {}
void CFNumberCreate(void) {}
void CFRelease(void) {}
void CFStringCreateWithCString(void) {}
char kCFTypeDictionaryKeyCallBacks[48], kCFTypeDictionaryValueCallBacks[48];
#else
void IOServiceMatching(void) {}
void IOServiceGetMatchingService(void) {}
void IOServiceOpen(void) {}
void IOServiceClose(void) {}
void IOObjectRelease(void) {}
void IOConnectCallMethod(void) {}
void IOConnectMapMemory64(void) {}
void IOConnectUnmapMemory64(void) {}
#endif
