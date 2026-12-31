/*
 * Scripted input for headless runs and tests: replays a text file into input0 (include/um/dev_input.h), so the guest
 * HID path (UMHID.kext -> IOHIDFamily) can be driven without a window. A file, not a socket: nothing listens.
 *
 *   --display ...,input=FILE          (host/backends/display/display_module.c starts it when the guest opens input0)
 *
 * One command per line, '#' starts a comment; every command is followed by a UMIN_EV_SYNC (one HID report):
 *   wait MS                 sleep (the first command usually waits for the guest to finish booting)
 *   key USAGE 0|1           keyboard-page usage (decimal or 0x..), or PAGE:USAGE, up/down
 *   tap USAGE               down + up
 *   type TEXT               the rest of the line as US-layout key taps (a-z A-Z 0-9 space and - = , . / ; ' [ ] \ `)
 *   abs X Y                 absolute pointer, display pixels
 *   rel DX DY               relative motion
 *   button N 0|1            0 left, 1 right, 2 middle
 *   click N                 down + up
 *   scroll DX DY            1/120 detent units (120 = one notch)
 *   reset                   release everything
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#define _GNU_SOURCE
#include "umdisplay.h"

#include <ctype.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static uint64_t mono_ns(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static void push(struct umin_dev *in, uint16_t type, uint32_t code, int32_t value, int32_t x, int32_t y)
{
	struct umin_event e = { .type = type, .code = code, .value = value, .x = x, .y = y, .time_ns = mono_ns() };
	umin_push(in, &e);
}

static void sync_ev(struct umin_dev *in)
{
	push(in, UMIN_EV_SYNC, 0, 0, 0, 0);
}

/* US layout: ASCII -> (usage, shift) */
static int ascii_usage(int c, uint32_t *usage, int *shift)
{
	static const char *un = "-=[]\\;'`,./", *sh = "_+{}|:\"~<>?";
	static const uint8_t pu[] = { 0x2d, 0x2e, 0x2f, 0x30, 0x31, 0x33, 0x34, 0x35, 0x36, 0x37, 0x38 };
	static const char *num_sh = ")!@#$%^&*(";
	*shift = 0;
	if (c >= 'a' && c <= 'z') { *usage = 0x04 + (uint32_t)(c - 'a'); return 0; }
	if (c >= 'A' && c <= 'Z') { *usage = 0x04 + (uint32_t)(c - 'A'); *shift = 1; return 0; }
	if (c >= '1' && c <= '9') { *usage = 0x1e + (uint32_t)(c - '1'); return 0; }
	if (c == '0') { *usage = 0x27; return 0; }
	if (c == ' ') { *usage = 0x2c; return 0; }
	if (c == '\t') { *usage = 0x2b; return 0; }
	const char *p;
	if (c && (p = strchr(num_sh, c))) { *usage = p == num_sh ? 0x27 : 0x1e + (uint32_t)(p - num_sh - 1); *shift = 1; return 0; }
	if (c && (p = strchr(un, c))) { *usage = pu[p - un]; return 0; }
	if (c && (p = strchr(sh, c))) { *usage = pu[p - sh]; *shift = 1; return 0; }
	return -1;
}

static void key(struct umin_dev *in, uint32_t page, uint32_t usage, int down)
{
	push(in, UMIN_EV_KEY, page << 16 | usage, down, 0, 0);
	sync_ev(in);
}

static int parse_usage(const char *s, uint32_t *page, uint32_t *usage)
{
	char *e;
	unsigned long a = strtoul(s, &e, 0);
	if (e == s)
		return -1;
	if (*e == ':') {
		const char *u = e + 1;
		unsigned long b = strtoul(u, &e, 0);
		if (e == u)
			return -1;
		*page = (uint32_t)a;
		*usage = (uint32_t)b;
	} else {
		*page = 0x07;
		*usage = (uint32_t)a;
	}
	return 0;
}

/* returns 0 at the end of the script, 1 if stopped, -errno if the file cannot be read */
int umin_script_run(struct umin_dev *in, const char *path, const volatile int *stop, unsigned *ncmds)
{
	FILE *f = fopen(path, "re");
	if (!f)
		return -errno;
	char line[1024];
	unsigned n = 0;
	int rc = 0;
	while (fgets(line, sizeof(line), f)) {
		if (stop && *stop) { rc = 1; break; }
		char *nl = strchr(line, '\n');
		if (nl)
			*nl = 0;
		char *s = line;
		while (isspace((unsigned char)*s))
			s++;
		if (!*s || *s == '#')
			continue;
		char cmd[16] = "", a1[64] = "", a2[64] = "";
		int na = sscanf(s, "%15s %63s %63s", cmd, a1, a2);
		long x = strtol(a1, NULL, 0), y = strtol(a2, NULL, 0);
		uint32_t page, usage;
		n++;
		if (!strcmp(cmd, "wait") && na >= 2) {
			for (long left = x; left > 0 && !(stop && *stop); left -= 10) {
				struct timespec ts = { 0, (left < 10 ? left : 10) * 1000000L };
				nanosleep(&ts, NULL);
			}
			continue;
		} else if (!strcmp(cmd, "key") && na == 3 && !parse_usage(a1, &page, &usage)) {
			key(in, page, usage, y != 0);
		} else if (!strcmp(cmd, "tap") && na >= 2 && !parse_usage(a1, &page, &usage)) {
			key(in, page, usage, 1);
			key(in, page, usage, 0);
		} else if (!strcmp(cmd, "type")) {
			const char *t = s + 4;
			if (*t == ' ')
				t++;
			for (; *t; t++) {
				int sh;
				if (ascii_usage((unsigned char)*t, &usage, &sh))
					continue;
				if (sh)
					key(in, 7, 0xe1, 1);
				key(in, 7, usage, 1);
				key(in, 7, usage, 0);
				if (sh)
					key(in, 7, 0xe1, 0);
			}
		} else if (!strcmp(cmd, "abs") && na == 3) {
			push(in, UMIN_EV_ABS, 0, 0, (int32_t)x, (int32_t)y);
			sync_ev(in);
		} else if (!strcmp(cmd, "rel") && na == 3) {
			push(in, UMIN_EV_REL, 0, 0, (int32_t)x, (int32_t)y);
			sync_ev(in);
		} else if (!strcmp(cmd, "button") && na == 3) {
			push(in, UMIN_EV_BUTTON, (uint32_t)x, y != 0, 0, 0);
			sync_ev(in);
		} else if (!strcmp(cmd, "click") && na >= 2) {
			push(in, UMIN_EV_BUTTON, (uint32_t)x, 1, 0, 0);
			sync_ev(in);
			push(in, UMIN_EV_BUTTON, (uint32_t)x, 0, 0, 0);
			sync_ev(in);
		} else if (!strcmp(cmd, "scroll") && na == 3) {
			push(in, UMIN_EV_SCROLL, 0, 0, (int32_t)x, (int32_t)y);
			sync_ev(in);
		} else if (!strcmp(cmd, "reset")) {
			push(in, UMIN_EV_RESET, 0, 0, 0, 0);
			sync_ev(in);
		} else {
			fprintf(stderr, "umdisplay: input script %s: bad line: %s\n", path, s);
			n--;
		}
	}
	fclose(f);
	if (ncmds)
		*ncmds = n;
	return rc;
}
