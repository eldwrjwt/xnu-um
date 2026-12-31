/*
 * Optional SDL2 window sink, loaded with dlopen("libSDL2-2.0.so.0") so the backend builds and
 * runs (headless) without SDL headers or libraries. Only the stable SDL2 ABI subset used below is
 * declared here (values from SDL2's public headers, SDL 2.0.x ABI).
 * The window is created and pumped on the thread that calls umdisp_sdl_present (vsync thread).
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#define _GNU_SOURCE
#include "umdisplay.h"

#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define SDL_INIT_VIDEO 0x20u
#define SDL_WINDOWPOS_UNDEFINED 0x1FFF0000
#define SDL_WINDOW_RESIZABLE 0x20u
#define SDL_PIXELFORMAT_ARGB8888 0x16362004u
#define SDL_TEXTUREACCESS_STREAMING 1
#define SDL_QUIT_EV 0x100u
#define SDL_KEYDOWN 0x300u
#define SDL_KEYUP 0x301u
#define SDL_MOUSEMOTION 0x400u
#define SDL_MOUSEBUTTONDOWN 0x401u
#define SDL_MOUSEBUTTONUP 0x402u
#define SDL_MOUSEWHEEL 0x403u

typedef union {
	uint32_t type;
	struct { uint32_t type, timestamp, windowID; uint8_t state, repeat, p2, p3; int32_t scancode, sym; uint16_t mod; uint32_t unused; } key;
	struct { uint32_t type, timestamp, windowID, which, state; int32_t x, y, xrel, yrel; } motion;
	struct { uint32_t type, timestamp, windowID, which; uint8_t button, state, clicks, p1; int32_t x, y; } button;
	struct { uint32_t type, timestamp, windowID, which; int32_t x, y; uint32_t direction; float px, py; } wheel;
	uint8_t padding[56];
} SDL_Event_;

struct umdisp_sdl {
	void *lib;
	int (*Init)(uint32_t);
	void *(*CreateWindow)(const char *, int, int, int, int, uint32_t);
	void *(*CreateRenderer)(void *, int, uint32_t);
	void *(*CreateTexture)(void *, uint32_t, int, int, int);
	int (*UpdateTexture)(void *, const void *, const void *, int);
	int (*RenderClear)(void *);
	int (*RenderCopy)(void *, void *, const void *, const void *);
	void (*RenderPresent)(void *);
	int (*PollEvent)(SDL_Event_ *);
	void (*DestroyTexture)(void *);
	void (*DestroyRenderer)(void *);
	void (*DestroyWindow)(void *);
	void (*Quit)(void);
	void *win, *ren, *tex;
	uint32_t w, h, tw, th;
	struct umin_dev *input;
	int failed;
};

#ifdef UM_FAST
/* The fast-mode host loads no shared library (host/Makefile, "fast"). display_module.c refuses sink=sdl there. */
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
struct umdisp_sdl *umdisp_sdl_open(uint32_t w, uint32_t h, struct umin_dev *input)
{
	void *lib = dlopen("libSDL2-2.0.so.0", RTLD_NOW | RTLD_LOCAL);
	if (!lib)
		return NULL;
	struct umdisp_sdl *s = calloc(1, sizeof(*s));
	if (!s) {
		dlclose(lib);
		return NULL;
	}
	s->lib = lib;
#define L(f) do { *(void **)&s->f = dlsym(lib, "SDL_" #f); if (!s->f) goto fail; } while (0)
	L(Init); L(CreateWindow); L(CreateRenderer); L(CreateTexture); L(UpdateTexture);
	L(RenderClear); L(RenderCopy); L(RenderPresent); L(PollEvent);
	L(DestroyTexture); L(DestroyRenderer); L(DestroyWindow); L(Quit);
#undef L
	s->w = w;
	s->h = h;
	s->input = input;
	return s;
fail:
	dlclose(lib);
	free(s);
	return NULL;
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
	while (s->PollEvent(&e)) {
		struct umin_event ev;
		memset(&ev, 0, sizeof(ev));
		ev.time_ns = mono_ns();
		switch (e.type) {
		case SDL_KEYDOWN:
		case SDL_KEYUP:
			if (e.key.repeat)
				continue;
			ev.type = UMIN_EV_KEY;
			ev.code = (0x07u << 16) | (uint32_t)e.key.scancode; /* SDL scancodes are HID usages */
			ev.value = e.type == SDL_KEYDOWN;
			break;
		case SDL_MOUSEMOTION:
			ev.type = UMIN_EV_ABS;
			ev.x = e.motion.x;
			ev.y = e.motion.y;
			break;
		case SDL_MOUSEBUTTONDOWN:
		case SDL_MOUSEBUTTONUP:
			ev.type = UMIN_EV_BUTTON;
			ev.code = e.button.button == 1 ? 0 : e.button.button == 3 ? 1 : e.button.button == 2 ? 2 : e.button.button - 1u;
			ev.value = e.type == SDL_MOUSEBUTTONDOWN;
			break;
		case SDL_MOUSEWHEEL:
			ev.type = UMIN_EV_SCROLL;
			ev.x = e.wheel.x * 120;
			ev.y = e.wheel.y * 120;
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
		if (s->Init(SDL_INIT_VIDEO) != 0 ||
		    !(s->win = s->CreateWindow("xnu-um", SDL_WINDOWPOS_UNDEFINED, SDL_WINDOWPOS_UNDEFINED,
		                               (int)s->w, (int)s->h, SDL_WINDOW_RESIZABLE)) ||
		    !(s->ren = s->CreateRenderer(s->win, -1, 0))) {
			fprintf(stderr, "umdisplay: SDL window creation failed, frames dropped\n");
			s->failed = 1;
			return;
		}
	}
	if (!s->tex || s->tw != w || s->th != h) {
		if (s->tex)
			s->DestroyTexture(s->tex);
		s->tex = s->CreateTexture(s->ren, SDL_PIXELFORMAT_ARGB8888, SDL_TEXTUREACCESS_STREAMING, (int)w, (int)h);
		s->tw = w;
		s->th = h;
		if (!s->tex)
			return;
	}
	s->UpdateTexture(s->tex, NULL, xrgb, (int)(w * 4));
	s->RenderClear(s->ren);
	s->RenderCopy(s->ren, s->tex, NULL, NULL);
	s->RenderPresent(s->ren);
	pump(s);
}

void umdisp_sdl_close(struct umdisp_sdl *s)
{
	if (s->tex) s->DestroyTexture(s->tex);
	if (s->ren) s->DestroyRenderer(s->ren);
	if (s->win) { s->DestroyWindow(s->win); s->Quit(); }
	dlclose(s->lib);
	free(s);
}

void umdisp_sdl_set_input(struct umdisp_sdl *s, struct umin_dev *input)
{
	__atomic_store_n(&s->input, input, __ATOMIC_RELEASE);
}
#endif
