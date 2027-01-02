/*
 * test_iphfa.c - page tables of the heap file filled ahead (user/fast/iphfa.h), on a memfd as the host has it.
 * 1. The counting: no chunk is common before UM_HFA_MIN samples; one in all samples and one in 15 of 16 become common,
 *    one in half of them never does, one with no page in use counts 0; a common chunk stays so at 13 in 16 and goes at
 *    half; halving at UM_HFA_MAX keeps that.
 * 2. Mapping ahead in a child (no page table of the parent), with the hole guard as the host has it: exactly the pages
 *    in use of the common chunks are mapped (its /proc/self/pagemap), and the file does not grow. A hole asked for
 *    gives EFAULT and no page with the guard (without it, it would make one).
 * 3. One thread makes and frees pages all the time while another maps ahead again and again, with no lock: when all
 *    are free, the file holds nothing, so no page was made by mapping ahead.
 * 4. The same while a child maps ahead and is killed in the middle of it: nothing waits for it afterwards.
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <errno.h>
#include <fcntl.h>
#include <linux/userfaultfd.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>
#include "um_falloc.h"
#include "iphfa.h"

#ifndef MADV_POPULATE_READ
#define MADV_POPULATE_READ 22
#endif
#define NCH 8u
static int fd, bad;
static struct um_hfc_chunk *ch;                      /* shared with the children, as the host's shared data */
static _Atomic uint32_t *word, samples;
static _Atomic uint64_t *kid;                        /* the killed child's rounds, shared */
static struct um_hfc_st st;
static unsigned char *view;

#define CHECK(c, ...) do { if (!(c)) { bad++; printf("test_iphfa: wrong: " __VA_ARGS__); printf("\n"); } } while (0)

static int make(void *ctx, uint64_t off, uint64_t size)
{
	(void)ctx;
	return um_fallocate(fd, FALLOC_FL_KEEP_SIZE, off, size, NULL);
}
static int punch(void *ctx, uint64_t off, uint64_t size)
{
	(void)ctx;
	return um_fpunch(fd, off, size);
}
static const struct um_hfc_ops ops = { make, punch, NULL, NCH * UM_HFC_NPG };
static int populate(void *ctx, uint64_t off, uint64_t size)
{
	return madvise((unsigned char *)ctx + off, size, MADV_POPULATE_READ) ? errno : 0;
}
/* the hole guard of the heap file, as inproc.c's hf_guard sets it: 0 or an errno */
static int guard(void)
{
	const int u = (int)syscall(SYS_userfaultfd, O_CLOEXEC | O_NONBLOCK | UFFD_USER_MODE_ONLY);
	if (u < 0)
		return errno;
	struct uffdio_api api = { .api = UFFD_API, .features = UFFD_FEATURE_SIGBUS | UFFD_FEATURE_MISSING_SHMEM };
	struct uffdio_register r = { .range = { (uintptr_t)view, NCH * UM_HFC_SIZE }, .mode = UFFDIO_REGISTER_MODE_MISSING };
	return ioctl(u, UFFDIO_API, &api) || ioctl(u, UFFDIO_REGISTER, &r) ? errno : 0;
}
static uint64_t blocks(void)
{
	struct stat sb;
	return fstat(fd, &sb) ? ~0ull : (uint64_t)sb.st_blocks;
}

/* 1. the counting, with no file: which chunks sample k had */
static unsigned turn;
static int pattern(void *ctx, uint64_t i)
{
	const unsigned phase = *(const unsigned *)ctx;
	switch (i) {
	case 0: return 1;
	case 1: return turn % 16 != 0;
	case 2: return turn % 2;
	case 4: return phase == 0 ? 1 : phase == 1 ? turn % 16 >= 3 : turn % 2;
	default: return 0;
	}
}
static void counting(void)
{
	for (unsigned i = 0; i < NCH; i++)
		if (i != 3)
			um_hfc_note(ch, &st, i * UM_HFC_SIZE, UM_HFC_PG);     /* every chunk but 3 has a page in use */
	unsigned phase = 0;
	for (turn = 1; turn < UM_HFA_MIN; turn++)
		CHECK(um_hfa_sample(word, &samples, ch, NCH, pattern, &phase) == 0, "common after %u samples", turn);
	um_hfa_sample(word, &samples, ch, NCH, pattern, &phase);
	for (turn = UM_HFA_MIN + 1; turn < 200; turn++) {
		phase = turn < 80 ? 0 : turn < 140 ? 1 : 2;
		um_hfa_sample(word, &samples, ch, NCH, pattern, &phase);
		const uint32_t w0 = atomic_load(&word[0]), w1 = atomic_load(&word[1]), w2 = atomic_load(&word[2]),
		               w3 = atomic_load(&word[3]), w4 = atomic_load(&word[4]);
		CHECK(w0 & UM_HFA_COMMON, "chunk in every sample not common at %u", turn);
		CHECK(w1 & UM_HFA_COMMON, "chunk in 15 of 16 not common at %u", turn);
		CHECK(!(w2 & UM_HFA_COMMON), "chunk in half common at %u", turn);
		CHECK(w3 == 0, "chunk with no page in use counts %#x at %u", w3, turn);
		CHECK(atomic_load(&samples) < UM_HFA_MAX, "samples %u", atomic_load(&samples));
		if (turn >= 60 && turn < 80)
			CHECK(w4 & UM_HFA_COMMON, "chunk 4 not common at %u", turn);
		if (turn >= 90 && turn < 140)
			CHECK(w4 & UM_HFA_COMMON, "chunk 4 at 13 in 16 went at %u", turn);
		if (turn >= 190)
			CHECK(!(w4 & UM_HFA_COMMON), "chunk 4 at half still common at %u", turn);
	}
	memset(ch, 0, NCH * sizeof(*ch));
	memset(&st, 0, sizeof(st));
	for (unsigned i = 0; i < NCH; i++)
		atomic_store(&word[i], 0);
	atomic_store(&samples, 0);
}

/* 2. the pages mapped ahead in a child are exactly those in use of the common chunks */
static void ahead(void)
{
	/* chunk 0 made whole, pages 0-99 and 300 in use; chunk 1 page by page, 10-19 and 500-511; chunk 2 the same, not
	   common; chunk 5 whole, nothing in use */
	CHECK(um_hfc_fill(ch, &ops, &st, 0, 100 * UM_HFC_PG, 1) == 0, "fill");
	CHECK(um_hfc_fill(ch, &ops, &st, 300 * UM_HFC_PG, UM_HFC_PG, 1) == 0, "fill");
	CHECK(um_hfc_fill(ch, &ops, &st, UM_HFC_SIZE + 10 * UM_HFC_PG, 10 * UM_HFC_PG, 0) == 0, "fill");
	CHECK(um_hfc_fill(ch, &ops, &st, UM_HFC_SIZE + 500 * UM_HFC_PG, 12 * UM_HFC_PG, 0) == 0, "fill");
	CHECK(um_hfc_fill(ch, &ops, &st, 2 * UM_HFC_SIZE + 10 * UM_HFC_PG, 10 * UM_HFC_PG, 0) == 0, "fill");
	atomic_store(&word[0], UM_HFA_COMMON);
	atomic_store(&word[1], UM_HFA_COMMON);
	atomic_store(&word[5], UM_HFA_COMMON);
	const uint64_t b0 = blocks();
	int pfd[2];
	if (pipe(pfd))
		return;
	const pid_t c = fork();
	if (c == 0) {
		uint64_t pages = 0, holes = 0, pm[UM_HFC_NPG], on[NCH] = { 0 };
		const int e = guard() ? 99 : um_hfa_fill(word, ch, NCH, populate, view, &pages, &holes);
		const int pmfd = open("/proc/self/pagemap", O_RDONLY);
		for (unsigned i = 0; i < NCH && pmfd >= 0; i++) {
			if (pread(pmfd, pm, sizeof(pm), (off_t)(((uintptr_t)view + i * UM_HFC_SIZE) / UM_HFC_PG * 8)) != sizeof(pm))
				_exit(3);
			for (unsigned k = 0; k < UM_HFC_NPG; k++)
				on[i] += pm[k] >> 63;
		}
		const uint64_t r[3] = { (uint64_t)e, pages, on[0] | on[1] << 10 | on[2] << 20 | on[5] << 30 };
		_exit(write(pfd[1], r, sizeof(r)) == sizeof(r) ? 0 : 2);
	}
	uint64_t r[3] = { 0 };
	int s = -1;
	CHECK(read(pfd[0], r, sizeof(r)) == sizeof(r) && waitpid(c, &s, 0) == c && s == 0, "child");
	const uint64_t want = 101 + 22;
	CHECK(r[0] == 0, "mapping ahead: errno %llu", (unsigned long long)r[0]);
	CHECK(r[1] == want, "pages given %llu, want %llu", (unsigned long long)r[1], (unsigned long long)want);
	CHECK(r[2] == (101ull | 22ull << 10), "pages mapped in the child: chunk 0 %llu, 1 %llu, 2 %llu, 5 %llu",
	      (unsigned long long)(r[2] & 1023), (unsigned long long)(r[2] >> 10 & 1023),
	      (unsigned long long)(r[2] >> 20 & 1023), (unsigned long long)(r[2] >> 30));
	CHECK(blocks() == b0, "file grew from %llu to %llu blocks", (unsigned long long)b0, (unsigned long long)blocks());
	printf("test_iphfa: ahead: %llu pages given, %llu in the child's page map, file %llu KiB before and after\n",
	       (unsigned long long)r[1], (unsigned long long)((r[2] & 1023) + (r[2] >> 10 & 1023) + (r[2] >> 20 & 1023)),
	       (unsigned long long)b0 / 2);
	close(pfd[0]);
	close(pfd[1]);
	/* a hole: chunk 2 page 100 is none. With the guard EFAULT and no page; without it a page */
	const pid_t h = fork();
	if (h == 0) {
		const int g = guard();
		const int e = madvise(view + 2 * UM_HFC_SIZE + 100 * UM_HFC_PG, UM_HFC_PG, MADV_POPULATE_READ) ? errno : 0;
		_exit(g ? 90 : e == EFAULT ? 0 : 91);
	}
	CHECK(waitpid(h, &s, 0) == h && WIFEXITED(s) && WEXITSTATUS(s) == 0, "a hole with the guard: exit %d", WEXITSTATUS(s));
	CHECK(blocks() == b0, "a hole with the guard made a page: %llu blocks, was %llu", (unsigned long long)blocks(),
	      (unsigned long long)b0);
	CHECK(populate(view, 2 * UM_HFC_SIZE + 100 * UM_HFC_PG, UM_HFC_PG) == 0 && blocks() > b0, "a hole without the guard");
	(void)madvise(view + 2 * UM_HFC_SIZE + 100 * UM_HFC_PG, UM_HFC_PG, MADV_DONTNEED);
	(void)um_fpunch(fd, 2 * UM_HFC_SIZE + 100 * UM_HFC_PG, UM_HFC_PG);
	for (unsigned i = 0; i < NCH; i++)
		for (unsigned k = 0; k < UM_HFC_NPG; k += 64) {
			uint64_t m = atomic_load(&ch[i].map[k / 64]);
			for (unsigned j = 0; m; j++, m >>= 1)
				if (m & 1)
					CHECK(um_hfc_punch(ch, &ops, &st, (i * UM_HFC_NPG + k + j) * UM_HFC_PG, UM_HFC_PG) == 0, "punch");
		}
	CHECK(blocks() == 0, "file holds %llu blocks with no page in use", (unsigned long long)blocks());
}

/* 3. making and freeing while another maps ahead */
static _Atomic int stop;
static uint64_t xs(uint64_t *s)
{
	*s ^= *s << 13, *s ^= *s >> 7, *s ^= *s << 17;
	return *s;
}
static void *churn(void *a)
{
	uint64_t s = 88172645463325252ull;
	static unsigned char in[NCH * UM_HFC_NPG];
	(void)a;
	for (unsigned n = 0; n < 200000; n++) {
		const uint64_t p = xs(&s) % (NCH * UM_HFC_NPG);
		if (in[p])
			CHECK(um_hfc_punch(ch, &ops, &st, p * UM_HFC_PG, UM_HFC_PG) == 0, "punch");
		else
			CHECK(um_hfc_fill(ch, &ops, &st, p * UM_HFC_PG, UM_HFC_PG, xs(&s) % 3 == 0) == 0, "fill");
		in[p] ^= 1;
	}
	for (uint64_t p = 0; p < NCH * UM_HFC_NPG; p++)
		if (in[p])
			CHECK(um_hfc_punch(ch, &ops, &st, p * UM_HFC_PG, UM_HFC_PG) == 0, "punch");
	atomic_store(&stop, 1);
	return NULL;
}
static _Atomic uint64_t holes_met;
static void *reader(void *a)
{
	uint64_t pages = 0, rounds = 0, holes = 0;
	while (!atomic_load(&stop)) {
		CHECK(um_hfa_fill(word, ch, NCH, populate, view, &pages, &holes) == 0, "mapping ahead");
		rounds++;
	}
	atomic_fetch_add(&holes_met, holes);
	*(uint64_t *)a = rounds << 32 | (pages & 0xffffffffu);
	return NULL;
}
/* kill: a child maps ahead, with its own guard, over and over, and is killed in the middle */
static void together(int kill_one)
{
	for (unsigned i = 0; i < NCH; i++)
		atomic_store(&word[i], i % 2 ? 0 : UM_HFA_COMMON);
	atomic_store(&stop, 0);
	pthread_t t1, t2;
	uint64_t r = 0;
	pid_t c = -1;
	if (kill_one && (c = fork()) == 0) {
		uint64_t pages = 0, holes = 0;
		if (guard())
			_exit(90);
		for (;; atomic_fetch_add(kid, 1))
			if (um_hfa_fill(word, ch, NCH, populate, view, &pages, &holes))
				_exit(91);
	}
	if (!kill_one)
		pthread_create(&t2, NULL, reader, &r);
	pthread_create(&t1, NULL, churn, NULL);
	if (kill_one) {
		while (atomic_load(kid) < 50)
			usleep(1000);
		int s = -1;
		CHECK(kill(c, SIGKILL) == 0 && waitpid(c, &s, 0) == c && WIFSIGNALED(s), "the child did not die by the kill");
	}
	alarm(60);                              /* a lock left taken would hang here */
	pthread_join(t1, NULL);
	alarm(0);
	if (!kill_one)
		pthread_join(t2, NULL);
	CHECK(blocks() == 0, "file holds %llu blocks after all pages were freed", (unsigned long long)blocks());
	printf("test_iphfa: %s: %llu rounds ahead, %llu pages given, holes met %llu; chunks made %llu, pieces alone %llu, "
	       "file %llu blocks\n", kill_one ? "killed in the middle" : "together",
	       (unsigned long long)(kill_one ? atomic_load(kid) : r >> 32),
	       (unsigned long long)(r & 0xffffffffu), (unsigned long long)atomic_load(&holes_met),
	       (unsigned long long)atomic_load(&st.chunk_made), (unsigned long long)atomic_load(&st.page_made),
	       (unsigned long long)blocks());
}

int main(void)
{
	ch = mmap(NULL, NCH * sizeof(*ch) + NCH * sizeof(*word) + 8, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1,
	          0);
	if (ch == MAP_FAILED)
		return perror("mmap"), 2;
	word = (_Atomic uint32_t *)(ch + NCH);
	kid = (_Atomic uint64_t *)(word + NCH);
	counting();
	fd = memfd_create("test-iphfa", MFD_CLOEXEC);
	if (fd < 0 || ftruncate(fd, (off_t)(NCH * UM_HFC_SIZE)))
		return perror("memfd"), 2;
	view = mmap(NULL, NCH * UM_HFC_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_NORESERVE, fd, 0);
	if (view == MAP_FAILED)
		return perror("mmap"), 2;
	if (madvise(view, UM_HFC_PG, MADV_POPULATE_READ) && errno == EINVAL) {
		printf("test_iphfa: SKIP parts 2 and 3: no MADV_POPULATE_READ here\n");
		return bad != 0;
	}
	(void)madvise(view, UM_HFC_PG, MADV_DONTNEED);
	(void)um_fpunch(fd, 0, UM_HFC_PG);
	const pid_t c = fork();
	if (c == 0)
		_exit(guard());
	int g = -1;
	if (waitpid(c, &g, 0) != c || !WIFEXITED(g) || WEXITSTATUS(g)) {
		printf("test_iphfa: SKIP parts 2 to 4: no userfaultfd here (errno %d)\n", WEXITSTATUS(g));
		return bad != 0;
	}
	ahead();
	CHECK(guard() == 0, "guard");                   /* from here the reader, a thread of this process, has it too */
	together(0);
	together(1);
	printf("test_iphfa: %d wrong, %s\n", bad, bad ? "FAIL" : "right");
	return bad != 0;
}
