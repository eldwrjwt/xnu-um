/*
 * Link-time stand-ins for the libSystem exports perfbench uses (no SDK in the build images). build.sh builds this
 * into a dylib with the real install name; nothing here runs: dyld binds perfbench to the real libSystem in the
 * shared cache. Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#define S(n) void n(void) {}
S(open) S(close) S(read) S(write) S(fsync) S(mkdir) S(pipe) S(dup2) S(fork) S(execve) S(_exit) S(getpid)
S(getppid) S(kill) S(waitpid) S(usleep) S(mmap) S(munmap) S(_NSGetEnviron) S(posix_spawn)
S(unlink) S(rename) S(rmdir) S(ftruncate) S(shm_open) S(shm_unlink) S(pread) S(pwrite) S(msync)
S(sysctlbyname) S(proc_pidinfo) S(proc_name) S(proc_listallpids) S(proc_pid_rusage) S(minherit) S(memorystatus_control)
S(setuid) S(setgid) S(gettimeofday) S(dlopen) S(dlsym)
S(posix_spawn_file_actions_init) S(posix_spawn_file_actions_addopen) S(posix_spawn_file_actions_destroy)
S(pthread_create) S(pthread_join) S(__error) S(strerror) S(strcmp) S(strlen) S(memset) S(memcpy) S(malloc) S(free)
S(strtol) S(snprintf) S(dprintf) S(mach_msg) S(mach_port_allocate) S(mach_port_insert_right) S(semaphore_create)
S(semaphore_signal) S(mach_absolute_time) S(mach_timebase_info) S(dyld_stub_binder)
S(xpc_connection_create_mach_service) S(xpc_connection_set_event_handler) S(xpc_connection_resume)
S(xpc_connection_cancel) S(xpc_dictionary_create) S(xpc_dictionary_set_uint64) S(xpc_dictionary_get_string)
S(xpc_connection_send_message_with_reply_sync) S(xpc_connection_send_message_with_reply) S(xpc_release)
S(dispatch_semaphore_create) S(dispatch_semaphore_wait) S(dispatch_semaphore_signal) S(dispatch_time)
S(getrusage) S(task_info) S(memcmp) S(strncmp) S(strtod)
S(sysctl) S(kdebug_trace) S(getxattr) S(setxattr)
S(sandbox_init) S(bootstrap_look_up) S(dispatch_queue_create) S(dispatch_workloop_create) S(dispatch_async_f) S(dispatch_get_global_queue) S(dispatch_after_f)
unsigned int bootstrap_port;
void *_NSConcreteGlobalBlock[32];
void *_NSConcreteStackBlock[32];
void stat_inode64(void) __asm("_stat$INODE64");
void stat_inode64(void) {}
unsigned int mach_task_self_;
S(mprotect) S(madvise) S(dup) S(sem_open) S(sem_post) S(sem_trywait) S(sem_unlink) S(kqueue) S(kevent) S(dispatch_apply_f)
S(mach_port_mod_refs) S(setrlimit) S(pthread_threadid_np) S(pthread_mutex_init) S(pthread_mutex_lock)
S(pthread_mutex_unlock) S(os_unfair_lock_lock) S(os_unfair_lock_unlock) S(mlock)
