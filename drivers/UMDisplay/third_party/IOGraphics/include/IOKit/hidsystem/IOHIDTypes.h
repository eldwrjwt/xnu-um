/*
 * xnu-um shim: the subset of IOHIDFamily's <IOKit/hidsystem/IOHIDTypes.h> that IOGraphics'
 * IOFramebufferShared.h uses (IOGPoint/IOGBounds come from IOGraphicsTypes.h; it needs nothing else
 * from this header at the IOGraphics-600 revision). Replace with the real header when IOHIDFamily is vendored.
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#ifndef _IOKIT_IOHIDTYPES_H
#define _IOKIT_IOHIDTYPES_H
#include <IOKit/IOTypes.h>
#include <IOKit/graphics/IOGraphicsTypes.h>
#endif
