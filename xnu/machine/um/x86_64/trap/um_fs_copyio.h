/*
 * um_fs_copyio.h - kernel copies to and from file mappings that belong to Linux (um_fs.h). Included by um_copyio.c only.
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 *
 * The copy uses the program's own address: it does what a load or store of the program would do at that moment, on whatever is mapped there then, with
 * the rights Linux enforces, and when the host's unmap has returned no byte of it can still arrive. So nobody has to wait for a copy, and none can
 * reach a page that was given to somebody else meanwhile.
 *
 * A fault on the user address anywhere between um_uc_lo and um_uc_hi goes on at um_uc_fix, which returns 1: not done, or only a part. No stack is used in
 * there. 0: done.
 */
int um_uc_bytes(void *to, const void *from, uint64_t n);
int um_uc_load4(uint32_t *to, const void *from);
int um_uc_load8(uint64_t *to, const void *from);
int um_uc_store4(void *to, uint32_t v);
int um_uc_store8(void *to, uint64_t v);
int um_uc_str(char *to, const void *from, uint64_t n, uint64_t *done);      /* *done: bytes, the NUL with them; 2: no NUL in n bytes */
__asm__(
	".text\n.p2align 4\n"
	".globl _um_uc_lo, _um_uc_hi, _um_uc_fix, _um_uc_bytes, _um_uc_load4, _um_uc_load8, _um_uc_store4, _um_uc_store8, _um_uc_str\n"
	"_um_uc_lo:\n"
	"_um_uc_bytes:\n movq %rdx, %rcx\n cld\n rep movsb\n xorl %eax, %eax\n retq\n"
	"_um_uc_load4:\n movl (%rsi), %eax\n movl %eax, (%rdi)\n xorl %eax, %eax\n retq\n"
	"_um_uc_load8:\n movq (%rsi), %rax\n movq %rax, (%rdi)\n xorl %eax, %eax\n retq\n"
	"_um_uc_store4:\n movl %esi, (%rdi)\n xorl %eax, %eax\n retq\n"
	"_um_uc_store8:\n movq %rsi, (%rdi)\n xorl %eax, %eax\n retq\n"
	"_um_uc_str:\n xorl %r8d, %r8d\n"
	"1: cmpq %rdx, %r8\n jae 2f\n movb (%rsi,%r8), %al\n movb %al, (%rdi,%r8)\n incq %r8\n testb %al, %al\n jne 1b\n"
	" movq %r8, (%rcx)\n xorl %eax, %eax\n retq\n"
	"2: movq %r8, (%rcx)\n movl $2, %eax\n retq\n"
	"_um_uc_hi:\n"
	"_um_uc_fix:\n movl $1, %eax\n retq\n");

/* copies on the user address, those ended by a fault; copies in small steps, those given up */
uint64_t um_fs_copies[4];
enum { UM_FS_CIO_NO, UM_FS_CIO_DONE, UM_FS_CIO_EFAULT, UM_FS_CIO_AGAIN };

static bool
um_fs_direct(pmap_t pmap, user_addr_t va, uint32_t access, struct um_cio *c, bool phys, bool in)
{
	void *const u = (void *)(uintptr_t)va;
	uint32_t w4;
	uint64_t w8, n = 0;
	int r = 1;

	disable_preemption();           /* so on this host thread, in this process, to the end */
	if (!um_pmap_fs_copy_begin(pmap, va, c->len, access, phys ? NULL : c->kaddr, c->len, in)) {
		enable_preemption();
		return false;
	}
	switch (c->type) {
	case COPYIN: case COPYINPHYS:
		r = um_uc_bytes(c->kaddr, u, c->len);
		break;
	case COPYOUT: case COPYOUTPHYS:
		r = um_uc_bytes(u, c->kaddr, c->len);
		break;
	case COPYINATOMIC32:
		if ((r = um_uc_load4(&w4, u)) == 0) {
			*(uint32_t *)(void *)c->kaddr = w4;
		}
		break;
	case COPYINATOMIC64:
		if ((r = um_uc_load8(&w8, u)) == 0) {
			*(uint64_t *)(void *)c->kaddr = w8;
		}
		break;
	case COPYOUTATOMIC32:
		r = um_uc_store4(u, *(uint32_t *)(void *)c->kaddr);
		break;
	case COPYOUTATOMIC64:
		r = um_uc_store8(u, *(uint64_t *)(void *)c->kaddr);
		break;
	case COPYINSTR:
		r = um_uc_str(c->kaddr, u, c->len, &n);
		if (r != 1) {
			c->done = n;
			c->nul = r == 0;
			r = 0;
		}
		break;
	}
	um_pmap_fs_copy_end(pmap);      /* a fault in the copy comes here too, with r 1 */
	enable_preemption();
	os_atomic_inc(&um_fs_copies[r != 0], relaxed);
	return r == 0;
}

/*
 * The direct copy just said no. Is va on a file range that allows the access? Then either the kernel side was not ready for a copy that must not fault
 * there: copy in small steps through the stack, where both sides may fault. Or no page of the file is at va. A part that was copied stays, as in stock
 * copyio, where the pages before the bad one stay too.
 */
static int
um_fs_copyio(vm_map_t map, pmap_t pmap, user_addr_t va, uint32_t access, struct um_cio *c, bool phys, bool in, int *tries)
{
	char b[256];
	uint64_t n = 0;
	bool priv, ok = !phys && !um_cio_is_atomic(c->type);

	if (!um_cio_can_fault() || (access & ~um_pmap_fs_at(pmap, trunc_page_64(va), &priv)) != 0 || !um_pmap_fs_inside(pmap)) {
		return UM_FS_CIO_NO;
	}
	while (ok && n < c->len) {
		struct um_cio d = { .type = c->type, .kaddr = b, .len = MIN(c->len - n, sizeof(b)) };
		if (!in) {
			memcpy(b, c->kaddr + n, d.len);
		}
		ok = um_fs_direct(pmap, va + n, access, &d, false, in);
		if (!ok) {
			break;
		}
		const uint64_t got = c->type == COPYINSTR ? d.done : d.len;
		if (in) {
			memcpy(c->kaddr + n, b, got);   /* no byte behind the NUL */
		}
		n += got;
		if (d.nul) {
			c->nul = true;
			break;
		}
	}
	os_atomic_inc(&um_fs_copies[ok ? 2 : 3], relaxed);
	if (ok) {
		c->done = n;
		return UM_FS_CIO_DONE;
	}
	const int w = um_fs_copy_failed(map, va);
	if (w == 1) {
		return UM_FS_CIO_EFAULT;        /* no page of the file there: what vm_fault would say */
	}
	if (w == 2 && *tries < 8) {
		mutex_pause((uint32_t)(*tries)++);      /* a truncate or an off ran just now */
		return UM_FS_CIO_AGAIN;
	}
	return UM_FS_CIO_NO;
}
