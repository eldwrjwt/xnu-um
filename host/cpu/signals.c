/* Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * vCPU threads on a system with signals: the numbers of theirs, the return from an interrupt on arm64, and what /proc
 * says of a thread. */
#define _GNU_SOURCE
#include "cpu_int.h"
#include "runtime_int.h"
#include <os.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

static int g_sig_irq, g_sig_iret;

int um_sig_irq(void) { return g_sig_irq; }
int um_sig_iret(void) { return g_sig_iret; }

static void iret_signal(int sig, siginfo_t *si, void *uc)
{
	(void)sig; (void)si;
	if (um_arch_iret(uc) != 0) {
		static const char m[] = "xnu-um: bad IRQ return frame\n";
		write(2, m, sizeof(m) - 1);
		_exit(134);
	}
}

int um_signals_init(void)
{
	g_sig_irq = OS_KICK_SIGNAL;
	g_sig_iret = SIGRTMIN + 3;
	struct sigaction sa;
	memset(&sa, 0, sizeof(sa));
	sa.sa_sigaction = iret_signal;
	sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
	return sigaction(g_sig_iret, &sa, NULL);
}

void um_thread_state(uint32_t cpu, int tid)
{
	char b[512];
	char p[64];
	snprintf(p, sizeof(p), "/proc/self/task/%d/status", tid);
	int fd = open(p, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return;
	char s[4096];
	ssize_t k = read(fd, s, sizeof(s) - 1);
	close(fd);
	if (k <= 0)
		return;
	s[k] = 0;
	for (char *l = s; l && *l;) {
		char *e = strchr(l, '\n');
		if (e)
			*e = 0;
		if (!strncmp(l, "State:", 6) || !strncmp(l, "SigPnd:", 7) || !strncmp(l, "ShdPnd:", 7) ||
		    !strncmp(l, "SigBlk:", 7) || !strncmp(l, "SigQ:", 5)) {
			const int n = snprintf(b, sizeof(b), "irqstate vCPU %u   %s\n", cpu, l);
			if (n > 0)
				write(2, b, (size_t)n < sizeof(b) ? (size_t)n : sizeof(b) - 1);
		}
		l = e ? e + 1 : NULL;
	}
}
