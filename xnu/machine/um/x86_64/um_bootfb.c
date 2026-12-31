/*
 * xnu-um x86_64: boot framebuffer from host device "display0" (P-G1, include/um/PROPOSALS.md).
 * um_build_boot_args() calls um_bootfb_fill(): it opens display0 (include/um/dev_display.h) and describes its
 * framebuffer 0 at the preferred mode as boot_args->Video, which is what boot.efi passes on a Mac (GOP linear
 * framebuffer; v_display = FB_TEXT_MODE for a verbose boot, GRAPHICS_MODE otherwise). pexpert copies it to PE_state.video and osfmk/console/video_console.c draws the verbose-boot
 * console / panic text into it; the host display backend scans fb 0 out (headless PNG or SDL window).
 * The device stays open; UMFramebuffer takes it over through um_bootfb_device() instead of opening a second one.
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * UM-COMPONENT: osfmk
 */
#include <pexpert/i386/boot.h>
#include <stdbool.h>
#include <um/dev_display.h>
#include "../um_private.h"

static struct um_dev_info um_bootfb_info;   /* valid when shm_size != 0 */

/* "-v" (or "-s") among the boot-args words: boot.efi then passes FB_TEXT_MODE, so the console prints text */
static bool
um_bootfb_verbose(void)
{
	const char *p = um_bi.boot_args;
	while (p != NULL && *p != 0) {
		while (*p == ' ') {
			p++;
		}
		const char *w = p;
		while (*p != 0 && *p != ' ') {
			p++;
		}
		if (p - w == 2 && w[0] == '-' && (w[1] == 'v' || w[1] == 's')) {
			return true;
		}
	}
	return false;
}

void um_bootfb_fill(boot_args *a);
bool um_bootfb_device(struct um_dev_info *out);

void
um_bootfb_fill(boot_args *a)
{
	struct um_dev_info di;
	if (um_ops->dev_open == NULL || um_ops->dev_open("display0", &di) < 0) {
		return;          /* no display backend: serial console only, as before */
	}
	const struct umdisp_shm *s = (const struct umdisp_shm *)um_phystokv(di.shm_pa);
	bool ok = di.type == UMDISP_DEV_TYPE && di.shm_size >= sizeof(*s) && s->magic == UMDISP_MAGIC &&
	    (s->version >> 16) == (UMDISP_VERSION >> 16) && s->nmodes != 0 && s->nmodes <= UMDISP_MAX_MODES;
	uint32_t m = 0;
	if (ok) {
		for (uint32_t i = 0; i < s->nmodes; i++) {
			if (s->modes[i].flags & UMDISP_MODE_PREFERRED) {
				m = i;
				break;
			}
		}
		uint64_t need = (uint64_t)s->modes[m].width * s->modes[m].height * 4;
		ok = s->fb_count != 0 && need != 0 && need <= s->fb_size &&
		    (uint64_t)s->fb_offset + s->fb_size <= di.shm_size;
	}
	if (!ok) {
		um_ops->dev_close(di.dev_id);
		return;
	}
	/* the host composes plane 0 = fb 0, XRGB8888, stride width*4, at the preferred mode by default */
	a->Video.v_display = um_bootfb_verbose() ? FB_TEXT_MODE : GRAPHICS_MODE;
	a->Video.v_rowBytes = s->modes[m].width * 4;
	a->Video.v_width = s->modes[m].width;
	a->Video.v_height = s->modes[m].height;
	a->Video.v_depth = 32;
	a->Video.v_rotate = 0;
	a->Video.v_baseAddr = di.shm_pa + s->fb_offset;   /* physical, as from boot.efi */
	um_bootfb_info = di;
}

/* P-G2 driver KPI: the display0 instance the boot console uses, so UMFramebuffer does not open a second one */
bool
um_bootfb_device(struct um_dev_info *out)
{
	if (um_bootfb_info.shm_size == 0) {
		return false;
	}
	*out = um_bootfb_info;
	return true;
}
