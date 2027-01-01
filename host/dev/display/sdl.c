/*
 * Optional SDL2 window sink, loaded with dlopen("libSDL2-2.0.so.0") so the backend builds and
 * runs (headless) without SDL headers or libraries. The SDL2 ABI subset, the loader and the event
 * translation are shared with the viewer's window (umsdl.h, umview.c --window).
 * The window is created and pumped on the thread that calls umdisp_sdl_present (vsync thread).
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#define _GNU_SOURCE
#include "umdisplay.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#ifdef UM_FAST
/* The fast-mode host loads no shared library (host/Makefile, "fast"). display_module.c refuses sink=sdl there;
   the window is the viewer's (umview --window over share=). */
struct umdisp_sdl *umdisp_sdl_open(uint32_t w, uint32_t h, struct umin_dev *input)
{
	(void)w;
	(void)h;
	(void)input;
	return NULL;
}
void umdisp_sdl_present(struct umdisp_sdl *s, const uint32_t *xrgb, uint32_t w, uint32_t h)
{
	(void)s;
	(void)xrgb;
	(void)w;
	(void)h;
}
void umdisp_sdl_close(struct umdisp_sdl *s) { (void)s; }
void umdisp_sdl_set_input(struct umdisp_sdl *s, struct umin_dev *input) { (void)s; (void)input; }
#else
#include "umsdl.h"

struct umdisp_sdl {
	struct umsdl sdl;
	void *win, *ren, *tex;
	uint32_t w, h, tw, th;
	struct umin_dev *input;
	int failed;
};

struct umdisp_sdl *umdisp_sdl_open(uint32_t w, uint32_t h, struct umin_dev *input)
{
	struct umdisp_sdl *s = calloc(1, sizeof(*s));
	if (!s)
		return NULL;
	if (umsdl_load(&s->sdl, 0)) {
		free(s);
		return NULL;
	}
	s->w = w;
	s->h = h;
	s->input = input;
	return s;
}

static uint64_t mono_ns(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static void pump(struct umdisp_sdl *s)
{
	SDL_Event_ e;
	while (s->sdl.PollEvent(&e)) {
		struct umsdl_in u;
		struct umin_event ev;
		memset(&ev, 0, sizeof(ev));
		ev.time_ns = mono_ns();
		switch (umsdl_event(&e, &u)) {
		case UMSDL_KEY:
			ev.type = UMIN_EV_KEY;
			ev.code = (0x07u << 16) | u.code;
			ev.value = u.value;
			break;
		case UMSDL_POINTER:
			ev.type = UMIN_EV_ABS;
			ev.x = u.x;
			ev.y = u.y;
			break;
		case UMSDL_BUTTON:
			ev.type = UMIN_EV_BUTTON;
			ev.code = u.code;
			ev.value = u.value;
			break;
		case UMSDL_WHEEL:
			ev.type = UMIN_EV_SCROLL;
			ev.x = u.x;
			ev.y = u.y;
			break;
		case UMSDL_FOCUS_LOST:
			ev.type = UMIN_EV_RESET;   /* nothing stays pressed in the guest */
			break;
		default:
			continue;
		}
		struct umin_dev *in = __atomic_load_n(&s->input, __ATOMIC_ACQUIRE);
		if (in) {
			umin_push(in, &ev);
			struct umin_event sync = { .type = UMIN_EV_SYNC, .time_ns = ev.time_ns };
			umin_push(in, &sync);
		}
	}
}

void umdisp_sdl_present(struct umdisp_sdl *s, const uint32_t *xrgb, uint32_t w, uint32_t h)
{
	if (s->failed)
		return;
	if (!s->win) {
		if (s->sdl.Init(SDL_INIT_VIDEO) != 0 ||
		    !(s->win = s->sdl.CreateWindow("xnu-um", SDL_WINDOWPOS_UNDEFINED, SDL_WINDOWPOS_UNDEFINED,
		                                   (int)s->w, (int)s->h, SDL_WINDOW_RESIZABLE)) ||
		    !(s->ren = s->sdl.CreateRenderer(s->win, -1, 0))) {
			fprintf(stderr, "umdisplay: SDL window creation failed, frames dropped\n");
			s->failed = 1;
			return;
		}
	}
	if (!s->tex || s->tw != w || s->th != h) {
		if (s->tex)
			s->sdl.DestroyTexture(s->tex);
		s->tex = s->sdl.CreateTexture(s->ren, SDL_PIXELFORMAT_ARGB8888, SDL_TEXTUREACCESS_STREAMING, (int)w, (int)h);
		s->tw = w;
		s->th = h;
		if (!s->tex)
			return;
	}
	s->sdl.UpdateTexture(s->tex, NULL, xrgb, (int)(w * 4));
	s->sdl.RenderClear(s->ren);
	s->sdl.RenderCopy(s->ren, s->tex, NULL, NULL);
	s->sdl.RenderPresent(s->ren);
	pump(s);
}

void umdisp_sdl_close(struct umdisp_sdl *s)
{
	if (s->tex) s->sdl.DestroyTexture(s->tex);
	if (s->ren) s->sdl.DestroyRenderer(s->ren);
	if (s->win) { s->sdl.DestroyWindow(s->win); s->sdl.Quit(); }
	umsdl_unload(&s->sdl);
	free(s);
}

void umdisp_sdl_set_input(struct umdisp_sdl *s, struct umin_dev *input)
{
	__atomic_store_n(&s->input, input, __ATOMIC_RELEASE);
}
#endif
