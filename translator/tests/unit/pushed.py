# Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
# pushed.py ST_C SHOST_C OUT_C: takes the functions that call a64r_call out of the static form's files, byte for byte, and puts a small Linux program around them.
# Its a64r_call says "pushed out" (2, r untouched) as often as the test wants and then answers. The program prints what each function gave and how often a call was made.
import sys
st, sh = open(sys.argv[1]).read(), open(sys.argv[2]).read()


def take(text, head):
    assert text.count('\n' + head) == 1, head
    at = text.index('\n' + head) + 1
    return text[at:text.index('\n}\n', at) + 3]


HEAD = r'''
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
static int push, interrupted, made;
static const volatile uint32_t g_none;
int a64r_call(uint64_t nr, const uint64_t a[8], uint64_t r[2], const volatile uint32_t *pending)
{
	if (*pending)
		abort();
	if (push) {
		push--;
		return 2;
	}
	made++;
	r[0] = r[1] = 0;
	if (nr == 0x1000000 + 47) {	/* the answer lies where the question was: its number at 20, its size at 4, the result at 32 */
		if (interrupted) {
			interrupted--;
			r[0] = 0x10000007;
			return 0;
		}
		uint32_t *m = (uint32_t *)a[0];
		m[5] += 100, m[1] = 36, m[8] = 5;
	} else if (nr == 0x1000000 + 15) {
		*(uint64_t *)a[1] = 0x5000;
	} else if (nr == 0x2000000 + 9) {
		r[0] = 9;
		return 1;
	} else {
		r[0] = 77;
	}
	return 0;
}
uint32_t st_task(void) { return 0x103; }
uint32_t st_reply_port(void) { return 0x203; }
void st_die(const char *what, long n) { printf("st_die %s %ld\n", what, n); exit(98); }
typedef struct { uint32_t msgh_bits, msgh_size, msgh_remote_port, msgh_local_port, msgh_voucher_port; int32_t msgh_id; } mach_msg_header_t;
typedef struct { uint8_t a[4], int_rep, b[3]; } NDR_record_t;
enum { TRAP_MAP = 15, MACH_MSG_TYPE_COPY_SEND = 19, MACH_MSG_TYPE_MAKE_SEND_ONCE = 21 };
#define MACH_MSGH_BITS(r, l) ((r) | (l) << 8)
#define MACH_MSGH_BITS_COMPLEX 0x80000000u
'''
MAIN = r'''
int main(int argc, char **argv)
{
	const int k = atoi(argv[1]), i = atoi(argv[2]);
	uint64_t r[2] = { 1, 1 }, at = 1;
	struct msg m;
	(void)argc;
#define T(name, x) made = 0, push = k, interrupted = i, v = (long long)(x), printf("%s value %lld made %d\n", name, v, made)
	long long v;
	int e;
	T("st_sys", (e = st_sys(20, 0, 0, 0, 0, 0, 0, r), e * 1000 + (int)r[0]));
	T("st_sys-error", st_sys(9, 0, 0, 0, 0, 0, 0, NULL));
	T("st_trap", st_trap(28, 0, 0, 0, 0));
	T("resume", st_thread_resume(0x303));
	T("as_vm_map", as_vm_map(&at, 4096, 0, 1, 3));
	printf("address %#llx\n", (unsigned long long)at);
	memset(&m, 0, sizeof m);
	T("rpc", rpc(&m, 4815, 16));
	return 0;
}
'''
msg = [l for l in sh.splitlines(True) if l.startswith('struct msg {')]
assert len(msg) == 1
body = [take(st, 'static bool raw('), take(st, 'int st_sys('), take(st, 'uint64_t st_trap('), take(st, 'int st_thread_resume('), take(sh, 'int as_vm_map('), msg[0],
        take(sh, 'static int rpc(')]
assert sum(b.count('a64r_call(') for b in body) == 4
assert st.count('a64r_call(') == 3 and sh.count('a64r_call(') == 5	# with the declarations, and shost.c's host_call and host_trap, which pass the 2 on
open(sys.argv[3], 'w').write(HEAD + '\n'.join(body) + MAIN)
