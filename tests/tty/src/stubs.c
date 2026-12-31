/*
 * Link-time stand-ins for the libSystem exports the tty tests use (no SDK in the build images). build.sh builds this
 * into a dylib with the real install name; nothing here runs: dyld binds the tests to the real libSystem in the
 * shared cache (openpty and forkpty too: they are libSystem's on macOS 26, not libutil's).
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#define S(n) void n(void) {}
S(open) S(close) S(read) S(write) S(dup2) S(ioctl) S(poll) S(fork) S(_exit) S(setsid) S(getpid) S(getpgrp)
S(tcgetpgrp) S(tcsetpgrp) S(setpgid) S(tcgetsid) S(kill) S(waitpid) S(pause) S(usleep) S(signal) S(posix_openpt) S(grantpt) S(unlockpt)
S(ptsname) S(ttyname) S(__error) S(strerror) S(strstr) S(strncmp) S(strlen) S(snprintf) S(dprintf)
S(openpty) S(forkpty) S(dyld_stub_binder)
