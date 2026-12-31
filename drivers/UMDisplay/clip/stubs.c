/*
 * Link-time stand-ins for the libSystem / IOKit / CoreFoundation / libobjc exports umclipd and umresize use (no SDK
 * here). build.sh compiles this once per library into a dylib with the real install name; nothing here runs: dyld
 * binds the agents to the real libraries in the shared cache. Copyright (c) 2026 xnu-um contributors.
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#ifdef STUB_LIBSYSTEM
unsigned int mach_task_self_;
void dlopen(void) {}
void dlsym(void) {}
void usleep(void) {}
void write(void) {}
void snprintf(void) {}
void strcmp(void) {}
void getuid(void) {}
void exit(void) {}
void posix_spawn(void) {}
void waitpid(void) {}
void _NSGetEnviron(void) {}
void mach_absolute_time(void) {}
void mach_timebase_info(void) {}
void mach_msg(void) {}
void posix_spawn_file_actions_init(void) {}
void posix_spawn_file_actions_adddup2(void) {}
void posix_spawn_file_actions_addclose(void) {}
void posix_spawn_file_actions_destroy(void) {}
void pipe(void) {}
void close(void) {}
void read(void) {}
void fcntl(void) {}
void signal(void) {}
void dyld_stub_binder(void) {}
#elif defined(STUB_COREFOUNDATION)
void CFStringCreateWithBytes(void) {}
void CFStringGetLength(void) {}
void CFStringGetBytes(void) {}
void CFNumberGetValue(void) {}
void CFBooleanGetValue(void) {}
void CFGetTypeID(void) {}
void CFBooleanGetTypeID(void) {}
void CFNumberGetTypeID(void) {}
void CFRelease(void) {}
#elif defined(STUB_OBJC)
void objc_getClass(void) {}
void sel_registerName(void) {}
void objc_msgSend(void) {}
void objc_autoreleasePoolPush(void) {}
void objc_autoreleasePoolPop(void) {}
#else
void IOServiceMatching(void) {}
void IOServiceGetMatchingService(void) {}
void IOServiceOpen(void) {}
void IOServiceClose(void) {}
void IOObjectRelease(void) {}
void IOConnectCallMethod(void) {}
void IORegistryEntryCreateCFProperty(void) {}
void IONotificationPortCreate(void) {}
void IONotificationPortGetMachPort(void) {}
void IOServiceAddInterestNotification(void) {}
void IODispatchCalloutFromMessage(void) {}
#endif
