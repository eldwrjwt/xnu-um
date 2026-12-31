/* SPDX-License-Identifier: BSD-2-Clause-Patent
 * Force-included in every host object of the inproc build: glibc's mutexes, condition variables and stdio locks wait on
 * private futexes, which never wake a thread of another process. These replacements use shared futexes only. */
#ifndef UM_IPSYNC_H
#define UM_IPSYNC_H
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#ifndef __ASSEMBLER__
#include <pthread.h>
#include <stdio.h>
int um_sh_lock(pthread_mutex_t *m);
int um_sh_trylock(pthread_mutex_t *m);
int um_sh_unlock(pthread_mutex_t *m);
int um_sh_minit(pthread_mutex_t *m, const pthread_mutexattr_t *a);
int um_sh_mdestroy(pthread_mutex_t *m);
int um_sh_cwait(pthread_cond_t *c, pthread_mutex_t *m);
int um_sh_ctimedwait(pthread_cond_t *c, pthread_mutex_t *m, const struct timespec *ts);
int um_sh_cclockwait(pthread_cond_t *c, pthread_mutex_t *m, clockid_t k, const struct timespec *ts);
int um_sh_csignal(pthread_cond_t *c);
int um_sh_cbroadcast(pthread_cond_t *c);
int um_sh_cinit(pthread_cond_t *c, const pthread_condattr_t *a);
int um_sh_cdestroy(pthread_cond_t *c);
int um_sh_once(pthread_once_t *o, void (*fn)(void));
int um_sh_fprintf(FILE *f, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
#define pthread_mutex_lock um_sh_lock
#define pthread_mutex_trylock um_sh_trylock
#define pthread_mutex_unlock um_sh_unlock
#define pthread_mutex_init um_sh_minit
#define pthread_mutex_destroy um_sh_mdestroy
#define pthread_cond_wait um_sh_cwait
#define pthread_cond_timedwait um_sh_ctimedwait
#define pthread_cond_clockwait um_sh_cclockwait
#define pthread_cond_signal um_sh_csignal
#define pthread_cond_broadcast um_sh_cbroadcast
#define pthread_cond_init um_sh_cinit
#define pthread_cond_destroy um_sh_cdestroy
#define pthread_once um_sh_once
#define fputs(s, f) um_sh_fprintf(f, "%s", s)
#undef fprintf
#define fprintf um_sh_fprintf
#endif
#endif
