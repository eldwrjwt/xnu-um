/*
 * xnu-um host: memory accounting of loader allocations (kernel image, KC entry bytes, islands, bundles, run copies).
 *
 * Every range the loader places is registered with a category. um_memacct_report() reads /proc/self/pagemap and
 * mincore() for each range and prints per category: virtual size, pages present in this process (split into
 * private anonymous and file/shared pages), and pages resident in the backing object (mincore: for the guest-RAM
 * memfd that is "allocated in shmem" even where this mapping has no PTE). Totals come from /proc/self/status and
 * /proc/self/smaps_rollup (Pss: pages shared with other processes, e.g. other VMs' page cache, count proportionally).
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#define _GNU_SOURCE
#include "loader.h"
#include <fcntl.h>
#include <malloc.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

struct acct { const char *cat; char name[64]; uint64_t va, len; };
static struct acct *g_acct;
static unsigned g_nacct, g_capacct;
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;

void um_memacct_add(const char *cat, const char *name, const void *p, uint64_t len)
{
	if (!p || !len)
		return;
	pthread_mutex_lock(&g_lock);
	if (g_nacct == g_capacct) {
		unsigned nc = g_capacct ? g_capacct * 2 : 64;
		struct acct *a = realloc(g_acct, nc * sizeof(*a));
		if (!a) { pthread_mutex_unlock(&g_lock); return; }
		g_acct = a;
		g_capacct = nc;
	}
	struct acct *a = &g_acct[g_nacct++];
	a->cat = cat;
	snprintf(a->name, sizeof(a->name), "%s", name ? name : "");
	a->va = (uint64_t)(uintptr_t)p;
	a->len = len;
	pthread_mutex_unlock(&g_lock);
}

struct cnt { uint64_t virt, present, anon, shared, incore; };

static void count(int pm, const struct acct *a, struct cnt *c)
{
	const uint64_t pg = 4096;
	uint64_t lo = a->va & ~(pg - 1), hi = (a->va + a->len + pg - 1) & ~(pg - 1), n = (hi - lo) / pg;
	c->virt += hi - lo;
	uint64_t buf[512];
	unsigned char mc[512];
	for (uint64_t i = 0; i < n; i += 512) {
		uint64_t k = n - i < 512 ? n - i : 512;
		if (pm >= 0 && pread(pm, buf, k * 8, (off_t)((lo / pg + i) * 8)) == (ssize_t)(k * 8))
			for (uint64_t j = 0; j < k; j++) {
				if (!(buf[j] >> 63))
					continue;
				c->present += pg;
				if ((buf[j] >> 61) & 1) c->shared += pg; else c->anon += pg;
			}
		if (!mincore((void *)(uintptr_t)(lo + i * pg), k * pg, mc))
			for (uint64_t j = 0; j < k; j++)
				c->incore += (mc[j] & 1) ? pg : 0;
	}
}

static void status_line(FILE *f)
{
	FILE *s = fopen("/proc/self/status", "r");
	char l[256];
	if (!s)
		return;
	fprintf(f, "memacct: status");
	while (fgets(l, sizeof(l), s))
		if (!strncmp(l, "VmRSS", 5) || !strncmp(l, "RssAnon", 7) || !strncmp(l, "RssFile", 7) || !strncmp(l, "RssShmem", 8)) {
			char k[32];
			unsigned long v;
			if (sscanf(l, "%31[^:]: %lu", k, &v) == 2)
				fprintf(f, " %s=%lu", k, v);
		}
	fprintf(f, " (KiB)\n");
	fclose(s);
	/* proportional set size: a page shared by N processes (page cache, one KC or kernel file) counts 1/N here */
	if (!(s = fopen("/proc/self/smaps_rollup", "r")))
		return;
	fprintf(f, "memacct: smaps_rollup");
	while (fgets(l, sizeof(l), s))
		if (!strncmp(l, "Pss", 3) || !strncmp(l, "Shared_", 7) || !strncmp(l, "Private_", 8)) {
			char k[32];
			unsigned long v;
			if (sscanf(l, "%31[^:]: %lu", k, &v) == 2 && strcmp(k, "Pss_Dirty"))
				fprintf(f, " %s=%lu", k, v);
		}
	fprintf(f, " (KiB)\n");
	fclose(s);
}

/* /proc/self/smaps summed per backing object (file path, memfd, [heap], anonymous), largest Rss first */
static void by_backing(FILE *f)
{
	FILE *s = fopen("/proc/self/smaps", "r");
	if (!s)
		return;
	struct bk { char name[96]; unsigned long rss, pss, anon, n; } *v = NULL;
	unsigned nv = 0, cur = 0;
	char l[512];
	while (fgets(l, sizeof(l), s)) {
		unsigned long a, b, val;
		char k[32];
		int pos = 0;
		if (sscanf(l, "%lx-%lx %*s %*s %*s %*s %n", &a, &b, &pos) == 2 && pos > 0) {
			char *nm = l + pos;
			nm[strcspn(nm, "\n")] = 0;
			if (!*nm) nm = "[anonymous]";
			for (cur = 0; cur < nv && strcmp(v[cur].name, nm); cur++) {}
			if (cur == nv) {
				struct bk *w = realloc(v, (nv + 1) * sizeof(*v));
				if (!w) break;
				v = w;
				memset(&v[nv], 0, sizeof(*v));
				snprintf(v[nv].name, sizeof(v[nv].name), "%s", nm);
				nv++;
			}
			v[cur].n++;
		} else if (nv && sscanf(l, "%31[^:]: %lu", k, &val) == 2) {
			if (!strcmp(k, "Rss")) v[cur].rss += val;
			else if (!strcmp(k, "Pss")) v[cur].pss += val;
			else if (!strcmp(k, "Anonymous")) v[cur].anon += val;
		}
	}
	fclose(s);
	for (unsigned shown = 0; shown < 12; shown++) {
		unsigned best = nv;
		for (unsigned i = 0; i < nv; i++)
			if (v[i].rss && (best == nv || v[i].rss > v[best].rss)) best = i;
		if (best == nv)
			break;
		fprintf(f, "memacct: mapping %-56s %4lu vmas Rss %8lu Pss %8lu Anonymous %8lu KiB\n", v[best].name, v[best].n,
		        v[best].rss, v[best].pss, v[best].anon);
		v[best].rss = 0;
	}
	free(v);
}

void um_memacct_report(FILE *f, int per_range, int memfd, const char *when)
{
	int pm = open("/proc/self/pagemap", O_RDONLY);
	pthread_mutex_lock(&g_lock);
	fprintf(f, "memacct: report (%s), KiB: virt present = anon + file/shared, incore (backing object resident)\n", when);
	const char *cats[64];
	unsigned nc = 0;
	for (unsigned i = 0; i < g_nacct; i++) {
		unsigned k;
		for (k = 0; k < nc && strcmp(cats[k], g_acct[i].cat); k++) {}
		if (k == nc && nc < 64) cats[nc++] = g_acct[i].cat;
	}
	struct cnt tot = { 0 };
	for (unsigned k = 0; k < nc; k++) {
		struct cnt c = { 0 };
		unsigned nr = 0;
		for (unsigned i = 0; i < g_nacct; i++) {
			if (strcmp(cats[k], g_acct[i].cat))
				continue;
			struct cnt r = { 0 };
			count(pm, &g_acct[i], &r);
			nr++;
			c.virt += r.virt; c.present += r.present; c.anon += r.anon; c.shared += r.shared; c.incore += r.incore;
			if (per_range)
				fprintf(f, "memacct:   %-12s %-48s %#14llx virt %8llu present %8llu = anon %8llu + shared %8llu, incore %8llu\n",
				        g_acct[i].cat, g_acct[i].name, (unsigned long long)g_acct[i].va, (unsigned long long)r.virt >> 10,
				        (unsigned long long)r.present >> 10, (unsigned long long)r.anon >> 10,
				        (unsigned long long)r.shared >> 10, (unsigned long long)r.incore >> 10);
		}
		fprintf(f, "memacct: %-12s %4u ranges virt %8llu present %8llu = anon %8llu + shared %8llu, incore %8llu\n", cats[k], nr,
		        (unsigned long long)c.virt >> 10, (unsigned long long)c.present >> 10, (unsigned long long)c.anon >> 10,
		        (unsigned long long)c.shared >> 10, (unsigned long long)c.incore >> 10);
		if (strcmp(cats[k], "kc-file") && strcmp(cats[k], "run-copy")) {   /* overlap other categories */
			tot.virt += c.virt; tot.present += c.present; tot.anon += c.anon; tot.shared += c.shared; tot.incore += c.incore;
		}
	}
	pthread_mutex_unlock(&g_lock);
	if (pm >= 0)
		close(pm);
	fprintf(f, "memacct: host sources (all but kc-file, run-copy): virt %llu present %llu anon %llu shared %llu incore %llu\n",
	        (unsigned long long)tot.virt >> 10, (unsigned long long)tot.present >> 10, (unsigned long long)tot.anon >> 10,
	        (unsigned long long)tot.shared >> 10, (unsigned long long)tot.incore >> 10);
	struct mallinfo2 mi = mallinfo2();
	fprintf(f, "memacct: malloc heap in use %zu KiB (arena %zu, mmap %zu)\n", (mi.uordblks + mi.hblkhd) >> 10, mi.arena >> 10,
	        mi.hblkhd >> 10);
	struct stat st;
	if (memfd >= 0 && !fstat(memfd, &st))   /* guest RAM actually allocated (shmem pages of the memfd) */
		fprintf(f, "memacct: guest RAM memfd %lld KiB allocated of %lld KiB\n", (long long)st.st_blocks / 2,
		        (long long)st.st_size >> 10);
	status_line(f);
	by_backing(f);
	fflush(f);
}
