/*
 * P-MTLT1 check (scratch only): the helper's "control message read late" line. The helper is stopped (SIGSTOP),
 * a MEM_IMPORT and a STATS are sent, and it is continued 1500 ms later; the helper must then print one late line per
 * message with the arrival stamp. Usage: late xnu-um-metald
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>
#include "../umtl_launch.h"
#include "../../../../drivers/UMMetal/wire/umtl.h"

#define RAM_SIZE   (64ull << 20)
#define WIN_OFF    (1ull << 20)
#define CMD_OFF    16384u                            /* test_metald's geometry */
#define CMD_SIZE   (512u * 1024)
#define RESP_OFF   (CMD_OFF + 16384u + CMD_SIZE)
#define RESP_SIZE  (64u * 1024)
#define WIN_LEN    (RESP_OFF + 16384u + RESP_SIZE)
#define SEG        (8ull << 20)

void um_log(const char *fmt, ...);   /* runtime/helper.c logs through this */
void um_log(const char *fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	fprintf(stderr, "xnu-um: ");
	vfprintf(stderr, fmt, ap);
	fputc('\n', stderr);
	va_end(ap);
}

static uint64_t now_ns(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static pid_t find_helper(void)
{
	DIR *d = opendir("/proc");
	struct dirent *e;
	pid_t p = 0;
	while (d && (e = readdir(d))) {
		if (e->d_name[0] < '1' || e->d_name[0] > '9')
			continue;
		char path[300], c[64] = "";
		snprintf(path, sizeof(path), "/proc/%s/comm", e->d_name);
		FILE *f = fopen(path, "r");
		if (!f)
			continue;
		if (fgets(c, sizeof(c), f) && !strncmp(c, "xnu-um-metald", 13))
			p = (pid_t)atoi(e->d_name);
		fclose(f);
	}
	if (d)
		closedir(d);
	return p;
}

static pid_t g_pid;
static void *cont_later(void *a)
{
	(void)a;
	usleep(1500 * 1000);
	kill(g_pid, SIGCONT);
	return NULL;
}

static int stopped_call(struct mtld_launcher *L, int which, double *ms)
{
	if (kill(g_pid, SIGSTOP))
		return -1;
	usleep(50 * 1000);
	pthread_t th;
	pthread_create(&th, NULL, cont_later, NULL);
	uint64_t t0 = now_ns();
	int rc;
	if (which == 0) {
		struct mtld_seg seg = { SEG, 1u << 20 };
		rc = mtld_mem_import(L, 0, 0x80000001u, MTLD_MEMF_COHERENT, &seg, 1);
	} else {
		struct mtld_stats_reply r;
		rc = mtld_stats(L, &r);
	}
	*ms = (now_ns() - t0) / 1e6;
	pthread_join(th, NULL);
	return rc;
}

int main(int argc, char **argv)
{
	if (argc < 2)
		return 2;
	int ramfd = memfd_create("xnu-um-gpu", MFD_CLOEXEC);
	if (ramfd < 0 || ftruncate(ramfd, (off_t)RAM_SIZE))
		return 2;
	uint8_t *ram = mmap(NULL, RAM_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, ramfd, 0);
	if (ram == MAP_FAILED)
		return 2;
	uint8_t *win = ram + WIN_OFF;
	struct umgpu_slot_status *st = (void *)win;
	struct umgpu_ring_hdr *cmd = (void *)(win + CMD_OFF), *resp = (void *)(win + RESP_OFF);
	cmd->size = CMD_SIZE; cmd->data_offset = 256;
	resp->size = RESP_SIZE; resp->data_offset = 256;
	st->open = 1;
	struct mtld_launch_cfg lc;
	memset(&lc, 0, sizeof(lc));
	lc.helper_path = argv[1];
	lc.mem_fd = ramfd;
	lc.cfg.mem_size = RAM_SIZE;
	lc.cfg.nslots = 4;
	lc.cfg.threads = 2;
	lc.cfg.mem_budget = 128ull << 20;
	lc.cfg.slot_budget = 128ull << 20;
	lc.cfg.flags = MTLD_CFG_ROBUST;
	lc.trap_unknown = 1;
	struct mtld_launcher *L = NULL;
	struct mtld_ready rdy;
	const char *why = NULL;
	int rc = mtld_spawn(&lc, &L, &rdy, &why);
	if (rc) {
		printf("late: spawn %d (%s)\nlate: FAIL\n", rc, why ? why : "");
		return 1;
	}
	struct mtld_slot_open so = { .slot = 0, .pid = 4242, .off = WIN_OFF, .len = WIN_LEN, .cmd_off = CMD_OFF,
	                             .resp_off = RESP_OFF, .cmd_size = CMD_SIZE, .resp_size = RESP_SIZE };
	rc = mtld_slot_open(L, &so);
	g_pid = find_helper();
	printf("late: slot open %d, helper pid %d\n", rc, (int)g_pid);
	int fail = rc != 0 || g_pid <= 0;
	double ms = 0;
	if (!fail) {
		rc = stopped_call(L, 0, &ms);
		printf("late: MEM_IMPORT while stopped: rc %d, acked after %.0f ms\n", rc, ms);
		fail |= rc != 0 || ms < 1400;
		rc = stopped_call(L, 1, &ms);
		printf("late: STATS while stopped: rc %d, acked after %.0f ms\n", rc, ms);
		fail |= rc != 0 || ms < 1400;
		uint64_t t0 = now_ns();
		rc = mtld_stats(L, &(struct mtld_stats_reply){ 0 });
		printf("late: STATS, not stopped: rc %d, %.1f ms (no late line expected)\n", rc, (now_ns() - t0) / 1e6);
		fail |= rc != 0;
		fail |= mtld_mem_release(L, 0, 0x80000001u) != 0;
		fail |= mtld_slot_close(L, 0) != 0;
	}
	int ws = mtld_shutdown(L);
	printf("late: helper exit status %d\nlate: %s\n", ws, fail ? "FAIL" : "ran (check the helper's late lines)");
	return fail;
}
