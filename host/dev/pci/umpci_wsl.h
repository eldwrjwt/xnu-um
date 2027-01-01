/* The PCI slot's key wsl=1 (--pci-slot, off by default, only with gpu=1): WSL2's GPU path in the device's root, for
 * a device whose Vulkan driver runs on Direct3D 12 (Mesa's dzn). Not run on WSL2 by us.
 *
 * WSL2 gives a Linux system the host's GPU through three things: the device /dev/dxg (the dxgkrnl driver),
 * libd3d12.so and libdxcore.so in /usr/lib/wsl/lib, which WSL2 names to the loader itself, and the host's driver
 * package in /usr/lib/wsl/drivers, from which Direct3D 12 loads the GPU maker's user-mode driver. Each of the two
 * folders is a mount of its own there (the driver package a read-only share, the libraries an overlay).
 *
 * With wsl=1 the device's root gets, beside what gpu=1 gives:
 *   - /dev/dxg, a character device, bound as the render node is (read-write, nosuid, noexec). Missing or not a
 *     character device: the device is not started, with one line;
 *   - /usr/lib/wsl/lib and /usr/lib/wsl/drivers, read-only, nosuid, nodev, at their own paths, as the library folders
 *     are (a missing one is left out and named in the helper's line);
 *   - LD_LIBRARY_PATH=/usr/lib/wsl/lib in the device's fixed environment, so its loader finds libd3d12.so there.
 * A render node and /dev/udmabuf stay what they are with gpu=1: taken when the host has them, not needed.
 * Without wsl=1 nothing of this is added: the root and the environment are as before. No detection: only the key.
 *
 * Pure functions, no I/O but the callback, shared by umpci_host.c and host/tests/test_helper.c.
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef UMPCI_WSL_H
#define UMPCI_WSL_H
#include <errno.h>
#include <string.h>

#define UMPCI_WSL_DXG "/dev/dxg"
#define UMPCI_WSL_LIB "/usr/lib/wsl/lib"
#define UMPCI_WSL_DRIVERS "/usr/lib/wsl/drivers"
#define UMPCI_WSL_LDPATH "LD_LIBRARY_PATH=" UMPCI_WSL_LIB
#define UMPCI_WSL_RO 2                  /* read-only entries wsl=1 adds */

/* the value of wsl=: "0" or "1" into *on and 0; anything else -EINVAL (*on unchanged) */
static inline int umpci_wsl_key(const char *v, int *on)
{
	if (v == NULL || (strcmp(v, "0") && strcmp(v, "1")))
		return -EINVAL;
	*on = v[0] == '1';
	return 0;
}

/* The root's additions for wsl=1. wsl 0: nothing changes, 0. Else is_chr(UMPCI_WSL_DXG) must be 1 (-ENODEV
   otherwise), and UMPCI_WSL_DXG goes to dev[*nd] (at most max_dev entries in all), the two folders to ro[*nr] (at most
   max_ro); -E2BIG when they do not fit, with nothing added. */
static inline int umpci_wsl_root(int wsl, int (*is_chr)(const char *path), const char **ro, int *nr, int max_ro,
                                 const char **dev, int *nd, int max_dev)
{
	if (!wsl)
		return 0;
	if (!is_chr || is_chr(UMPCI_WSL_DXG) != 1)
		return -ENODEV;
	if (*nd + 1 > max_dev || *nr + UMPCI_WSL_RO > max_ro)
		return -E2BIG;
	dev[(*nd)++] = UMPCI_WSL_DXG;
	ro[(*nr)++] = UMPCI_WSL_LIB;
	ro[(*nr)++] = UMPCI_WSL_DRIVERS;
	return 0;
}
#endif
