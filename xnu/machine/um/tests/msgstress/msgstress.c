/*
 * msgstress: mach_msg regression stress for xnu-um (P1 2026-12-23: fatal kernel write fault in copyio from
 * ipc_kmsg_copyin_body into a kalloc_data kmsg buffer whose kernel pmap slot had been dropped).
 *
 * Usage (in the guest, macOS 26 userland):  msgstress [seconds=60] [procs=3] [pairs=2]
 * Forks `procs` processes. Each runs `pairs` sender/receiver thread pairs on private ports plus one memory pressure
 * thread (anonymous mmap / touch / munmap of 8 MiB, which keeps the free page queues and the kernel heap churning).
 * Messages are random mixes of
 *   - simple messages with inline bodies of 0..60 KiB (kmsg buffers from small zones up to kmem-backed kalloc_data,
 *     including 0xaf8 bytes, the size of the faulting copy),
 *   - complex messages with one OOL descriptor (1 byte .. 1 MiB, physical or virtual copy, with and without
 *     deallocate) and an inline tail,
 * and every received byte is checked against the sender's pattern. Prints "msgstress: PASS ..." and exits 0, or
 * "msgstress: FAIL ..." and exits 1. A kernel fault shows up as a dead guest instead.
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#include "darwin.h"

#define INLINE_MAX (60 * 1024)
#define OOL_MAX    (1024 * 1024)
#define ND_MAX     3            /* OOL descriptors per complex message (consecutive pieces of one source) */

static uint64_t g_end;          /* mach_absolute_time deadline */
static volatile int g_fail;

static void say(const char *s)
{
	(void)write(1, s, strlen(s));
}

static uint64_t rnd(uint64_t *s)
{
	uint64_t x = *s;
	x ^= x << 13;
	x ^= x >> 7;
	x ^= x << 17;
	return *s = x;
}

static inline unsigned char pat(uint32_t seed, uint32_t i)
{
	return (unsigned char)(seed + i * 7u + (i >> 12));
}

static void fill(unsigned char *p, uint32_t n, uint32_t seed)
{
	for (uint32_t i = 0; i < n; i++)
		p[i] = pat(seed, i);
}

/* index of the first wrong byte of p[0..n), which holds pattern bytes off..off+n, or -1 */
static long check_at(const unsigned char *p, uint32_t n, uint32_t seed, uint32_t off)
{
	for (uint32_t i = 0; i < n; i++)
		if (p[i] != pat(seed, off + i))
			return (long)i;
	return -1;
}

static long check(const unsigned char *p, uint32_t n, uint32_t seed)
{
	return check_at(p, n, seed, 0);
}

static void failf(const char *what, long a, long b, long c)
{
	char buf[200];
	g_fail = 1;
	snprintf(buf, sizeof buf, "msgstress: FAIL pid %d %s (%ld %ld %ld)\n", getpid(), what, a, b, c);
	say(buf);
}

#pragma pack(push, 4)  /* <mach/message.h> packing */
/* simple: header + seed + inline body. complex: header + body + 1 OOL descriptor + seed + inline tail */
struct smsg {
	mach_msg_header_t h;
	uint32_t seed, len;
	unsigned char data[INLINE_MAX];
};
struct cmsg {
	mach_msg_header_t h;
	mach_msg_body_t b;
	mach_msg_ool_descriptor_t d[ND_MAX];
	uint32_t seed, len, oseed, olen, nd, off[ND_MAX];
	unsigned char data[INLINE_MAX];
};
union rbuf {
	struct smsg s;
	struct cmsg c;
	char raw[sizeof(struct cmsg) + 256];    /* + trailer */
};
#pragma pack(pop)

struct pair {
	mach_port_t port;
	uint64_t seed;
	long sent, rcvd, ool_bytes, inl_bytes;
	unsigned char *reuse;   /* sender's reused OOL source (copy-on-write path) */
};

static const uint32_t inline_sizes[] = { 0, 4, 0xaf8, 0xb00, 4096 - 64, 4096, 8192 + 12, 16384, 32760, INLINE_MAX };

static uint32_t pick_inline(uint64_t *s)
{
	uint64_t r = rnd(s);
	if (r & 1)
		return inline_sizes[(r >> 1) % (sizeof inline_sizes / sizeof inline_sizes[0])];
	return (uint32_t)((r >> 8) % (INLINE_MAX + 1)) & ~3u;
}

static void *sender(void *a)
{
	struct pair *p = a;
	struct cmsg *m = malloc(sizeof *m);   /* large: not on the thread stack */
	uint64_t s = p->seed;

	if (m == NULL) {
		failf("malloc", 0, 0, 0);
		return NULL;
	}

	while (!g_fail && mach_absolute_time() < g_end) {
		uint64_t r = rnd(&s);
		uint32_t len = pick_inline(&s), seed = (uint32_t)rnd(&s);
		kern_return_t kr;

		if (r % 3 != 0) {
			struct smsg *sm = (struct smsg *)m;
			sm->h.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_MAKE_SEND, 0);
			sm->h.msgh_size = (unsigned int)(sizeof(mach_msg_header_t) + 8 + len);
			sm->h.msgh_remote_port = p->port;
			sm->h.msgh_local_port = MACH_PORT_NULL;
			sm->h.msgh_voucher_port = MACH_PORT_NULL;
			sm->h.msgh_id = 1;
			sm->seed = seed;
			sm->len = len;
			fill(sm->data, len, seed);
			kr = mach_msg(&sm->h, MACH_SEND_MSG, sm->h.msgh_size, 0, MACH_PORT_NULL, 0, MACH_PORT_NULL);
			p->inl_bytes += len;
		} else {
			uint32_t olen = 1 + (uint32_t)(rnd(&s) % OOL_MAX), oseed = (uint32_t)rnd(&s);
			int mode = (int)(rnd(&s) % 3);  /* 0: reused buffer, virtual copy; 1: physical copy; 2: fresh + dealloc */
			vm_address_t src = 0;
			if (mode == 1 && olen > 64 * 1024)
				olen = 1 + olen % (64 * 1024);
			if (mode == 2) {
				if (vm_allocate(mach_task_self(), &src, olen, VM_FLAGS_ANYWHERE) != 0) {
					failf("vm_allocate", olen, 0, 0);
					break;
				}
			} else {
				src = (vm_address_t)p->reuse;
			}
			fill((unsigned char *)src, olen, oseed);
			/* several physical-copy pieces share one ipc_kernel_copy_map buffer in ipc_kmsg_copyin_body */
			uint32_t nd = mode == 2 || olen < ND_MAX ? 1 : 1 + (uint32_t)(rnd(&s) % ND_MAX);
			len &= 0x3ffc;          /* inline tail up to 16 KiB */
			m->h.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_MAKE_SEND, 0) | MACH_MSGH_BITS_COMPLEX;
			m->h.msgh_size = (unsigned int)(__builtin_offsetof(struct cmsg, data) + len);
			m->h.msgh_remote_port = p->port;
			m->h.msgh_local_port = MACH_PORT_NULL;
			m->h.msgh_voucher_port = MACH_PORT_NULL;
			m->h.msgh_id = 2;
			m->b.msgh_descriptor_count = ND_MAX;   /* fixed layout; unused ones are empty */
			for (uint32_t i = 0, o = 0; i < ND_MAX; i++) {
				uint32_t piece = i + 1 < nd ? (uint32_t)(rnd(&s) % (olen - o - (nd - 1 - i))) + 1 :
				    i + 1 == nd ? olen - o : 0;
				m->off[i] = o;
				m->d[i].address = piece ? (void *)(src + o) : NULL;
				m->d[i].size = piece;
				m->d[i].deallocate = mode == 2;
				m->d[i].copy = mode == 1 ? MACH_MSG_PHYSICAL_COPY : MACH_MSG_VIRTUAL_COPY;
				m->d[i].pad1 = 0;
				m->d[i].type = MACH_MSG_OOL_DESCRIPTOR;
				o += piece;
			}
			m->nd = nd;
			m->seed = seed;
			m->len = len;
			m->oseed = oseed;
			m->olen = olen;
			fill(m->data, len, seed);
			kr = mach_msg(&m->h, MACH_SEND_MSG, m->h.msgh_size, 0, MACH_PORT_NULL, 0, MACH_PORT_NULL);
			p->ool_bytes += olen;
			p->inl_bytes += len;
		}
		if (kr != 0) {
			failf("send", kr, (long)len, (long)p->sent);
			break;
		}
		p->sent++;
	}
	/* end marker: an empty message with id 3 */
	struct smsg *sm = (struct smsg *)m;
	sm->h.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_MAKE_SEND, 0);
	sm->h.msgh_size = sizeof(mach_msg_header_t);
	sm->h.msgh_remote_port = p->port;
	sm->h.msgh_local_port = MACH_PORT_NULL;
	sm->h.msgh_voucher_port = MACH_PORT_NULL;
	sm->h.msgh_id = 3;
	(void)mach_msg(&sm->h, MACH_SEND_MSG, sm->h.msgh_size, 0, MACH_PORT_NULL, 0, MACH_PORT_NULL);
	free(m);
	return NULL;
}

static void *receiver(void *a)
{
	struct pair *p = a;
	union rbuf *b = malloc(sizeof *b);

	if (b == NULL) {
		failf("malloc", 1, 0, 0);
		return NULL;
	}

	for (;;) {
		kern_return_t kr = mach_msg(&b->s.h, MACH_RCV_MSG, 0, sizeof *b, p->port, 0, MACH_PORT_NULL);
		long bad;
		if (kr != 0) {
			failf("receive", kr, p->rcvd, 0);
			return NULL;
		}
		if (b->s.h.msgh_id == 3)
			break;
		if (b->s.h.msgh_id == 1) {
			if (b->s.h.msgh_size != sizeof(mach_msg_header_t) + 8 + b->s.len)
				failf("inline size", b->s.h.msgh_size, b->s.len, p->rcvd);
			else if ((bad = check(b->s.data, b->s.len, b->s.seed)) >= 0)
				failf("inline data", bad, b->s.len, p->rcvd);
		} else if (b->s.h.msgh_id == 2) {
			struct cmsg *c = &b->c;
			uint32_t tot = 0;
			if (!(c->h.msgh_bits & MACH_MSGH_BITS_COMPLEX) || c->b.msgh_descriptor_count != ND_MAX) {
				failf("ool shape", c->b.msgh_descriptor_count, c->nd, c->olen);
			} else {
				for (uint32_t i = 0; i < ND_MAX; i++) {
					mach_msg_ool_descriptor_t *d = &c->d[i];
					if (d->type != MACH_MSG_OOL_DESCRIPTOR || d->size > c->olen - tot) {
						failf("ool descriptor", i, d->size, c->olen);
						break;
					}
					if (d->size == 0)
						continue;
					if ((bad = check_at((const unsigned char *)d->address, d->size, c->oseed, c->off[i])) >= 0)
						failf("ool data", bad, d->size, p->rcvd);
					if (vm_deallocate(mach_task_self(), (vm_address_t)d->address, d->size) != 0)
						failf("vm_deallocate", (long)d->size, 0, 0);
					tot += d->size;
				}
				if (tot != c->olen)
					failf("ool total", tot, c->olen, p->rcvd);
				if ((bad = check(c->data, c->len, c->seed)) >= 0)
					failf("ool inline tail", bad, c->len, p->rcvd);
			}
		} else {
			failf("msgh_id", b->s.h.msgh_id, 0, p->rcvd);
		}
		p->rcvd++;
	}
	free(b);
	return NULL;
}

static void *pressure(void *a)
{
	long *rounds = a;
	while (!g_fail && mach_absolute_time() < g_end) {
		size_t n = 8u << 20;
		unsigned char *q = mmap(NULL, n, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
		if (q == MAP_FAILED) {
			usleep(10000);
			continue;
		}
		for (size_t i = 0; i < n; i += 4096)
			q[i] = (unsigned char)i;
		munmap(q, n);
		(*rounds)++;
	}
	return NULL;
}

static int child(int idx, int pairs)
{
	struct pair pr[8];
	pthread_t ts[8], tr[8], tp;
	long rounds = 0, sent = 0, rcvd = 0, ool = 0, inl = 0;
	char buf[200];

	for (int i = 0; i < pairs; i++) {
		memset(&pr[i], 0, sizeof pr[i]);
		pr[i].seed = 0x9e3779b97f4a7c15ULL * (uint64_t)(idx * 16 + i + 1);
		pr[i].reuse = mmap(NULL, OOL_MAX, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
		if (pr[i].reuse == MAP_FAILED ||
		    mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &pr[i].port) != 0) {
			failf("setup", i, 0, 0);
			return 1;
		}
	}
	for (int i = 0; i < pairs; i++)
		if (pthread_create(&tr[i], NULL, receiver, &pr[i]) != 0 || pthread_create(&ts[i], NULL, sender, &pr[i]) != 0) {
			failf("pthread_create", i, 0, 0);
			return 1;
		}
	if (pthread_create(&tp, NULL, pressure, &rounds) != 0) {
		failf("pthread_create pressure", 0, 0, 0);
		return 1;
	}
	for (int i = 0; i < pairs; i++) {
		pthread_join(ts[i], NULL);
		pthread_join(tr[i], NULL);
		sent += pr[i].sent;
		rcvd += pr[i].rcvd;
		ool += pr[i].ool_bytes;
		inl += pr[i].inl_bytes;
	}
	pthread_join(tp, NULL);
	if (!g_fail && sent != rcvd)
		failf("count", sent, rcvd, 0);
	snprintf(buf, sizeof buf, "msgstress: proc %d sent %ld rcvd %ld inline %ld KiB ool %ld KiB pressure %ld x 8 MiB %s\n",
	    idx, sent, rcvd, inl >> 10, ool >> 10, rounds, g_fail ? "FAIL" : "ok");
	say(buf);
	return g_fail ? 1 : 0;
}

int main(int argc, char **argv)
{
	long secs = argc > 1 ? strtol(argv[1], NULL, 10) : 60;
	int procs = argc > 2 ? (int)strtol(argv[2], NULL, 10) : 3;
	int pairs = argc > 3 ? (int)strtol(argv[3], NULL, 10) : 2;
	struct mach_timebase_info tb;
	pid_t pids[16];
	int bad = 0;
	char buf[160];

	if (procs < 1 || procs > 16 || pairs < 1 || pairs > 8 || secs < 1) {
		say("usage: msgstress [seconds] [procs 1..16] [pairs 1..8]\n");
		return 2;
	}
	mach_timebase_info(&tb);
	g_end = mach_absolute_time() + (uint64_t)secs * 1000000000ULL * tb.denom / tb.numer;
	for (int i = 0; i < procs; i++) {
		pids[i] = fork();
		if (pids[i] == 0)
			_exit(child(i, pairs));
		if (pids[i] < 0) {
			failf("fork", errno, i, 0);
			return 1;
		}
	}
	for (int i = 0; i < procs; i++) {
		int st = 0;
		if (waitpid(pids[i], &st, 0) != pids[i] || !WIFEXITED(st) || WEXITSTATUS(st) != 0)
			bad++;
	}
	snprintf(buf, sizeof buf, "msgstress: %s %d procs x %d pairs, %ld s\n", bad ? "FAIL" : "PASS", procs, pairs, secs);
	say(buf);
	return bad ? 1 : 0;
}
