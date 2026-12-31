/*
 * xnu-um x86_64 wrapper TU: unmodified xnu-12377.121.6 osfmk/kern/thread.c whose limit check for new threads
 * (thread_create_internal, "too many threads") also asks um_kb_ip_refuse. A thread of an in-process program runs only on a
 * host thread of its own. When no more of those may be made, its creation fails here, by the stock path with the stock
 * error; one that succeeds has its place. With the mode off the check is stock and one compare. Replaces thread.o.
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * UM-COMPONENT: osfmk
 */
#include <mach/mach_types.h>
#include <kern/kern_types.h>
#include <kern/mach_param.h>
#include <kern/thread.h>
#include <kern/task.h>
#include "um_kb.h"

/* thread.c defines task_threadmax (after thread_max, both from CONFIG_THREAD_MAX) and reads it once, in the check. Each
   use of CONFIG_THREAD_MAX pops one definition: the first brings back the plain name, the second (inside the definition of
   task_threadmax) the checking one. */
_Static_assert(CONFIG_THREAD_MAX > 0, "CONFIG_THREAD_MAX");
enum { UM_CONFIG_THREAD_MAX = CONFIG_THREAD_MAX };
#define task_threadmax (__improbable(um_kb_ip_create != NULL) && um_kb_ip_refuse(new_thread, parent_task) ? 0 : (task_threadmax))
#pragma push_macro("task_threadmax")
#undef task_threadmax
#pragma push_macro("task_threadmax")
#undef CONFIG_THREAD_MAX
#define CONFIG_THREAD_MAX UM_CONFIG_THREAD_MAX _Pragma("pop_macro(\"task_threadmax\")")
#include "src/osfmk/kern/thread.c"
