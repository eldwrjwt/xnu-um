/* SPDX-License-Identifier: BSD-2-Clause-Patent
 * inproc: the real entry point. Linux puts a static-pie anywhere; this maps the same file again at IP_HOST and enters it
 * there. Runs before relocation and before libc: raw system calls and locals only. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE /* siginfo_t in inproc.h; the fast build force-includes ipsync.h, which sets it */
#endif
#include <elf.h>
#include <fcntl.h>
#include <stdint.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include "inproc.h"
#if defined(__x86_64__)
#include "x86_64/ipstart.h"
#else
#include "arm64/ipstart.h"
#endif
extern void _start(void) __attribute__((visibility("hidden")));
extern const char __ehdr_start[] __attribute__((visibility("hidden")));
uint64_t um_ip_place(uint64_t *sp);
__attribute__((no_stack_protector, optimize("no-tree-loop-distribute-patterns"))) uint64_t um_ip_place(uint64_t *sp)
{
	uint64_t *p = sp + 1 + sp[0] + 1;
	while (*p)
		p++;
	Elf64_auxv_t *av = (Elf64_auxv_t *)(void *)(p + 1), *phv = 0, *env = 0, *num = 0;
	for (; av->a_type != AT_NULL; av++) {
		if (av->a_type == AT_PHDR) phv = av;
		if (av->a_type == AT_PHNUM) num = av;
		if (av->a_type == AT_ENTRY) env = av;
	}
	const uint64_t old = (uint64_t)(uintptr_t)__ehdr_start, d = IP_HOST - old;
	char path[15];
	const uint64_t w[2] = { 0x65732f636f72702full /* "/proc/se" */, 0x006578652f666cull /* "lf/exe" */ };
	for (int i = 0; i < 15; i++)
		path[i] = (char)(w[i / 8] >> (8 * (i % 8)));
	const long fd = sc6(SYS_openat, AT_FDCWD, (long)path, 0, 0, 0, 0);
	const Elf64_Phdr *ph = (const Elf64_Phdr *)(uintptr_t)phv->a_un.a_val;
	for (uint64_t i = 0; fd >= 0 && i < num->a_un.a_val; i++) {
		if (ph[i].p_type != PT_LOAD)
			continue;
		const uint64_t va = IP_HOST + ph[i].p_vaddr, a = va & ~4095ull, off = ph[i].p_offset & ~4095ull;
		const uint64_t fe = va + ph[i].p_filesz, me = (va + ph[i].p_memsz + 4095) & ~4095ull, fp = (fe + 4095) & ~4095ull;
		const int pr = ((ph[i].p_flags & PF_R) ? PROT_READ : 0) | ((ph[i].p_flags & PF_W) ? PROT_WRITE : 0) |
		               ((ph[i].p_flags & PF_X) ? PROT_EXEC : 0);
		if (sc6(SYS_mmap, (long)a, (long)(fe - a), pr, MAP_PRIVATE | MAP_FIXED, fd, (long)off) != (long)a)
			goto bad;
		if (ph[i].p_flags & PF_W)
			for (volatile char *z = (volatile char *)(uintptr_t)fe; z < (volatile char *)(uintptr_t)fp; z++)
				*z = 0;
		if (me > fp && sc6(SYS_mmap, (long)fp, (long)(me - fp), pr, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) != (long)fp)
			goto bad;
	}
	if (fd < 0)
		goto bad;
	sc6(SYS_close, fd, 0, 0, 0, 0, 0);
	phv->a_un.a_val += d;
	if (env)
		env->a_un.a_val = (uint64_t)(uintptr_t)_start + d;
	return (uint64_t)(uintptr_t)_start + d;
bad:
	sc6(SYS_exit_group, 127, 0, 0, 0, 0, 0);
	__builtin_unreachable();
}
