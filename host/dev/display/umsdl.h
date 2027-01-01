/*
 * The SDL2 parts shared by the host's window sink (sdl.c) and the viewer's window (umview.c --window): SDL2 is
 * loaded with dlopen("libSDL2-2.0.so.0"), so neither needs SDL headers or libraries to build, and both run without
 * SDL. Only the stable SDL2 ABI subset used here is declared (values from SDL2's public headers, SDL 2.0.x ABI).
 *
 * umsdl_event() turns one SDL event into a neutral input record: a key (HID keyboard usage, page 7: SDL scancodes
 * are HID usages), the absolute pointer, a button (0 left, 1 right, 2 middle, 3 and 4 the side buttons), the wheel
 * in 1/120 detents, or a window event (focus lost, close, redraw). Key repeats are dropped: the guest repeats itself.
 *
 * Header only (static inline): each program takes what it uses.
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#ifndef UMSDL_H
#define UMSDL_H

#include <dlfcn.h>
#include <stdint.h>
#include <string.h>

#define SDL_INIT_VIDEO 0x20u
#define SDL_WINDOWPOS_UNDEFINED 0x1FFF0000
#define SDL_WINDOW_RESIZABLE 0x20u
#define SDL_PIXELFORMAT_ARGB8888 0x16362004u
#define SDL_TEXTUREACCESS_STREAMING 1
#define SDL_BLENDMODE_NONE 0
#define SDL_BLENDMODE_BLEND 1
#define SDL_BLENDFACTOR_ONE 2
#define SDL_BLENDFACTOR_ONE_MINUS_SRC_ALPHA 6
#define SDL_BLENDOPERATION_ADD 1
#define SDL_DISABLE 0
#define SDL_QUIT_EV 0x100u
#define SDL_WINDOWEVENT 0x200u
#define SDL_KEYDOWN 0x300u
#define SDL_KEYUP 0x301u
#define SDL_MOUSEMOTION 0x400u
#define SDL_MOUSEBUTTONDOWN 0x401u
#define SDL_MOUSEBUTTONUP 0x402u
#define SDL_MOUSEWHEEL 0x403u
#define SDL_WINDOWEVENT_EXPOSED 3u
#define SDL_WINDOWEVENT_RESIZED 5u
#define SDL_WINDOWEVENT_SIZE_CHANGED 6u
#define SDL_WINDOWEVENT_FOCUS_LOST 13u
#define SDL_WINDOWEVENT_CLOSE 14u
#define SDL_MOUSEWHEEL_FLIPPED 1u

typedef union {
	uint32_t type;
	struct { uint32_t type, timestamp, windowID; uint8_t event, p1, p2, p3; int32_t data1, data2; } window;
	struct {
		uint32_t type, timestamp, windowID;
		uint8_t state, repeat, p2, p3;
		int32_t scancode, sym;
		uint16_t mod;
		uint32_t unused;
	} key;
	struct { uint32_t type, timestamp, windowID, which, state; int32_t x, y, xrel, yrel; } motion;
	struct { uint32_t type, timestamp, windowID, which; uint8_t button, state, clicks, p1; int32_t x, y; } button;
	struct { uint32_t type, timestamp, windowID, which; int32_t x, y; uint32_t direction; float px, py; } wheel;
	uint8_t padding[56];
} SDL_Event_;

typedef struct { int x, y, w, h; } SDL_Rect_;
/* refresh_rate in Hz, 0: not known */
typedef struct { uint32_t format; int w, h, refresh_rate; void *driverdata; } SDL_DisplayMode_;

struct umsdl {
	void *lib;
	/* both programs */
	int (*Init)(uint32_t);
	void *(*CreateWindow)(const char *, int, int, int, int, uint32_t);
	void *(*CreateRenderer)(void *, int, uint32_t);
	void *(*CreateTexture)(void *, uint32_t, int, int, int);
	int (*UpdateTexture)(void *, const SDL_Rect_ *, const void *, int);
	int (*RenderClear)(void *);
	int (*RenderCopy)(void *, void *, const SDL_Rect_ *, const SDL_Rect_ *);
	void (*RenderPresent)(void *);
	int (*PollEvent)(SDL_Event_ *);
	void (*DestroyTexture)(void *);
	void (*DestroyRenderer)(void *);
	void (*DestroyWindow)(void *);
	void (*Quit)(void);
	/* the viewer's window (umsdl_load with full = 1) */
	int (*SetTextureBlendMode)(void *, int);
	int (*RenderSetLogicalSize)(void *, int, int);
	int (*ShowCursor)(int);
	int (*PushEvent)(SDL_Event_ *);
	const char *(*GetError)(void);
	int (*SetHint)(const char *, const char *);
	int (*ComposeCustomBlendMode)(int, int, int, int, int, int);   /* optional (SDL 2.0.6): NULL if missing */
	int (*RenderReadPixels)(void *, const SDL_Rect_ *, uint32_t, void *, int);   /* optional: tests only */
	int (*GetRendererOutputSize)(void *, int *, int *);                         /* optional: tests only */
	int (*GetWindowDisplayMode)(void *, SDL_DisplayMode_ *);                    /* optional: NULL if missing */
};

/* 0: loaded; -1: no libSDL2-2.0.so.0 (or a symbol missing), *s cleared */
static inline int umsdl_load(struct umsdl *s, int full)
{
	memset(s, 0, sizeof(*s));
	void *lib = dlopen("libSDL2-2.0.so.0", RTLD_NOW | RTLD_LOCAL);
	if (!lib)
		return -1;
#define UMSDL_L(f) do { *(void **)&s->f = dlsym(lib, "SDL_" #f); if (!s->f) goto fail; } while (0)
	UMSDL_L(Init); UMSDL_L(CreateWindow); UMSDL_L(CreateRenderer); UMSDL_L(CreateTexture); UMSDL_L(UpdateTexture);
	UMSDL_L(RenderClear); UMSDL_L(RenderCopy); UMSDL_L(RenderPresent); UMSDL_L(PollEvent);
	UMSDL_L(DestroyTexture); UMSDL_L(DestroyRenderer); UMSDL_L(DestroyWindow); UMSDL_L(Quit);
	if (full) {
		UMSDL_L(SetTextureBlendMode); UMSDL_L(RenderSetLogicalSize); UMSDL_L(ShowCursor); UMSDL_L(PushEvent);
		UMSDL_L(GetError); UMSDL_L(SetHint);
		*(void **)&s->ComposeCustomBlendMode = dlsym(lib, "SDL_ComposeCustomBlendMode");
		*(void **)&s->RenderReadPixels = dlsym(lib, "SDL_RenderReadPixels");
		*(void **)&s->GetRendererOutputSize = dlsym(lib, "SDL_GetRendererOutputSize");
		*(void **)&s->GetWindowDisplayMode = dlsym(lib, "SDL_GetWindowDisplayMode");
	}
#undef UMSDL_L
	s->lib = lib;
	return 0;
fail:
	dlclose(lib);
	memset(s, 0, sizeof(*s));
	return -1;
}

static inline void umsdl_unload(struct umsdl *s)
{
	if (s->lib)
		dlclose(s->lib);
	memset(s, 0, sizeof(*s));
}

enum umsdl_kind {
	UMSDL_NONE = 0,       /* nothing for the guest */
	UMSDL_KEY,            /* code = HID usage 4..231, value 1 down / 0 up */
	UMSDL_POINTER,        /* x, y = window (or logical) pixels */
	UMSDL_BUTTON,         /* code = 0 left, 1 right, 2 middle, 3, 4; value 1 down / 0 up */
	UMSDL_WHEEL,          /* x, y = 1/120 detents, y > 0 away from the user */
	UMSDL_FOCUS_LOST,     /* the window lost the keyboard focus: release everything */
	UMSDL_CLOSE,          /* the window was closed (or SDL asks to quit) */
	UMSDL_REDRAW,         /* exposed or resized: present again */
};

struct umsdl_in {
	enum umsdl_kind kind;
	uint32_t code;
	int32_t value, x, y;
};

static inline enum umsdl_kind umsdl_event(const SDL_Event_ *e, struct umsdl_in *o)
{
	memset(o, 0, sizeof(*o));
	switch (e->type) {
	case SDL_KEYDOWN:
	case SDL_KEYUP:
		if (e->key.repeat || e->key.scancode < 4 || e->key.scancode > 231)
			return UMSDL_NONE;
		o->kind = UMSDL_KEY;
		o->code = (uint32_t)e->key.scancode;
		o->value = e->type == SDL_KEYDOWN;
		break;
	case SDL_MOUSEMOTION:
		o->kind = UMSDL_POINTER;
		o->x = e->motion.x;
		o->y = e->motion.y;
		break;
	case SDL_MOUSEBUTTONDOWN:
	case SDL_MOUSEBUTTONUP: {
		uint8_t b = e->button.button;   /* SDL: 1 left, 2 middle, 3 right, 4 and 5 the side buttons */
		if (b < 1 || b > 5)
			return UMSDL_NONE;
		o->kind = UMSDL_BUTTON;
		o->code = b == 1 ? 0u : b == 3 ? 1u : b == 2 ? 2u : (uint32_t)b - 1u;
		o->value = e->type == SDL_MOUSEBUTTONDOWN;
		break;
	}
	case SDL_MOUSEWHEEL: {
		int32_t f = e->wheel.direction == SDL_MOUSEWHEEL_FLIPPED ? -1 : 1;
		if (e->wheel.x < -100 || e->wheel.x > 100 || e->wheel.y < -100 || e->wheel.y > 100)
			return UMSDL_NONE;
		o->kind = UMSDL_WHEEL;
		o->x = f * e->wheel.x * 120;
		o->y = f * e->wheel.y * 120;
		break;
	}
	case SDL_WINDOWEVENT:
		if (e->window.event == SDL_WINDOWEVENT_FOCUS_LOST)
			o->kind = UMSDL_FOCUS_LOST;
		else if (e->window.event == SDL_WINDOWEVENT_CLOSE)
			o->kind = UMSDL_CLOSE;
		else if (e->window.event == SDL_WINDOWEVENT_EXPOSED || e->window.event == SDL_WINDOWEVENT_RESIZED ||
		         e->window.event == SDL_WINDOWEVENT_SIZE_CHANGED)
			o->kind = UMSDL_REDRAW;
		break;
	case SDL_QUIT_EV:
		o->kind = UMSDL_CLOSE;
		break;
	default:
		break;
	}
	return o->kind;
}

#endif
