/*
 * Copyright 2027 OSPrism Contributors
 * SPDX-License-Identifier: Apache-2.0
 *
 * Unified Host Protocol (UHP) v1 Core ABI (v1-draft, UHP_DRAFT_REV = 4).
 * Plain fixed-width integers only (no C11 _Atomic); compatible with C11 and C++17.
 * See docs/rfc/uhp-v1-core.md for memory ordering and state-machine contracts.
 */
#ifndef UHP_V1_H
#define UHP_V1_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#define UHP_STATIC_ASSERT(cond, msg) static_assert(cond, msg)
#else
#define UHP_STATIC_ASSERT(cond, msg) _Static_assert(cond, msg)
#endif

#define UHP_VERSION_MAJOR         1u
#define UHP_VERSION_MINOR         0u
#define UHP_DRAFT_REV             4u
#define UHP_MAX_PACKET_BYTES      16384u
#define UHP_MAX_PACKET_FDS        16u
#define UHP_MAX_PLANES            4u
#define UHP_MAX_DAMAGE_RECTS      16u
#define UHP_MAX_FORMAT_CANDIDATES 32u
#define UHP_MAX_BUFS_PER_REQUEST  8u
#define UHP_MAX_ACTIVE_BUFS       32u
#define UHP_MAX_TX_QUEUE          256u
#define UHP_MEMFD_OFFSET_ALIGN    16384u
#define UHP_TICK_MAX_DRIFT_NS     500000ull
#define UHP_TICK_DRIFT_MIN_GAP_NS 250000000ull

/* DRM fourcc (little-endian ASCII) */
#define UHP_FOURCC_XRGB8888       0x34325258u /* 'XR24': memory B,G,R,X (Step-1 mandatory) */
#define UHP_FOURCC_ARGB8888       0x34325241u /* 'AR24': memory B,G,R,A */
#define UHP_FOURCC_XBGR8888       0x34324258u /* 'XB24': memory R,G,B,X */
#define UHP_FOURCC_ABGR8888       0x34324241u /* 'AB24': memory R,G,B,A */

/* Capabilities bitmask (u64) */
#define UHP_CAP_MEMFD             (1ull << 0)  /* Core mandatory */
#define UHP_CAP_CURSOR            (1ull << 1)  /* Core optional: CURSOR_SHAPE/POS */
#define UHP_CAP_INPUT_RING        (1ull << 2)  /* Core optional: uhp_input_shm + eventfd */
/* Experimental (fields present in v1 ABI; must be default if not negotiated) */
#define UHP_CAP_DMABUF            (1ull << 3)
#define UHP_CAP_AHB               (1ull << 4)
#define UHP_CAP_SYNC_FENCE        (1ull << 5)
#define UHP_CAP_MULTI_LAYER       (1ull << 6)  /* layer_id != 0, z_order != 0 */
#define UHP_CAP_MULTI_DISPLAY     (1ull << 7)  /* display_id != 0; DISPLAY_ADD/REMOVE of display 0 is always allowed */
#define UHP_CAP_TIMING_TARGET     (1ull << 8)  /* non-zero PRESENT.target_ns */
#define UHP_CAP_VIEWPORT          (1ull << 9)  /* non-zero PRESENT.src / dst / transform */
/* Future extension slots (wire formats defined in separate RFCs) */
#define UHP_CAP_GUEST_ALLOC       (1ull << 16)
#define UHP_CAP_AUDIO_OUT         (1ull << 17)
#define UHP_CAP_AUDIO_IN          (1ull << 18)
#define UHP_CAP_CLIPBOARD         (1ull << 19)
#define UHP_CAP_GAMEPAD           (1ull << 20)
#define UHP_CAP_STYLUS            (1ull << 21)
#define UHP_CAP_NET_SNAPSHOT      (1ull << 22)
#define UHP_CAP_TOUCH             (1ull << 23)

/* Header flags */
#define UHP_MSG_F_MUST_UNDERSTAND (1u << 0)

enum uhp_msg_type {
    UHP_MSG_HELLO            = 1,  /* G->H (MUST_UNDERSTAND) */
    UHP_MSG_HELLO_ACK        = 2,  /* H->G (MUST_UNDERSTAND; + fds: input_shm, input_efd, opt ahb_sock) */
    UHP_MSG_DISPLAY_ADD      = 10, /* H->G (MUST_UNDERSTAND) */
    UHP_MSG_DISPLAY_REMOVE   = 11, /* H->G (MUST_UNDERSTAND) */
    UHP_MSG_CONFIGURE        = 12, /* H->G (MUST_UNDERSTAND) */
    UHP_MSG_CONFIGURE_REJECT = 13, /* G->H (MUST_UNDERSTAND) */
    UHP_MSG_REQUEST_MODE     = 14, /* G->H (MUST_UNDERSTAND) */
    UHP_MSG_VISIBLE          = 15, /* H->G (MUST_UNDERSTAND) */
    UHP_MSG_REQUEST_BUFS     = 19, /* G->H (MUST_UNDERSTAND) */
    UHP_MSG_REG_BUF          = 20, /* H->G (MUST_UNDERSTAND; + plane fds if MEMFD/DMABUF) */
    UHP_MSG_BUFS_FAILED      = 21, /* H->G (MUST_UNDERSTAND) */
    UHP_MSG_UNREG_BUF        = 22, /* G->H (MUST_UNDERSTAND) */
    UHP_MSG_PRESENT          = 23, /* G->H (MUST_UNDERSTAND; + optional acquire sync_file fd) */
    UHP_MSG_RELEASE          = 24, /* H->G (MUST_UNDERSTAND; + optional release sync_file fd) */
    UHP_MSG_PRESENTED        = 25, /* H->G (MUST_UNDERSTAND) */
    UHP_MSG_TICK_CTL         = 26, /* G->H (MUST_UNDERSTAND) */
    UHP_MSG_TICK             = 27, /* H->G (MUST_UNDERSTAND) */
    UHP_MSG_CURSOR_SHAPE     = 30, /* G->H (MUST_UNDERSTAND; + 1 memfd iff width != 0) */
    UHP_MSG_CURSOR_POS       = 31, /* G->H (MUST_UNDERSTAND) */
};

struct uhp_msg_hdr {
    uint16_t type;
    uint16_t flags;
    uint32_t size;
    uint16_t fd_count;
    uint16_t reserved0;
    uint32_t reserved1;
}; /* 16 bytes */

struct uhp_rect {
    int32_t x, y, w, h;
}; /* 16 bytes */

/* 1. Handshake */
#define UHP_HELLO_F_DRAFT         (1u << 0)
#define UHP_HELLO_DRAFT_REV_SHIFT 16u
#define UHP_HELLO_DRAFT_REV_MASK  0xFFFF0000u

struct uhp_hello {
    struct uhp_msg_hdr hdr; /* 0..16 */
    uint16_t major;         /* 16 */
    uint16_t minor;         /* 18 */
    uint32_t hello_flags;   /* 20: bit0=DRAFT, bits[31:16]=UHP_DRAFT_REV while DRAFT set */
    uint64_t session_id;    /* 24: 0 in HELLO; host-assigned non-zero in HELLO_ACK */
    uint64_t caps;          /* 32: offered (HELLO) / negotiated intersection (HELLO_ACK) */
    uint16_t max_displays;  /* 40 */
    uint16_t max_layers;    /* 42 */
    uint16_t cursor_max_w;  /* 44 */
    uint16_t cursor_max_h;  /* 46 */
}; /* 48 bytes */

/* 2. Display & Mode */
struct uhp_display_event {
    struct uhp_msg_hdr hdr; /* DISPLAY_ADD or DISPLAY_REMOVE */
    uint32_t display_id;
    uint32_t flags;
}; /* 24 bytes */

enum uhp_transform {
    UHP_TRANSFORM_IDENTITY = 0,
    UHP_TRANSFORM_ROT_90   = 1,
    UHP_TRANSFORM_ROT_180  = 2,
    UHP_TRANSFORM_ROT_270  = 3,
};

struct uhp_configure {
    struct uhp_msg_hdr hdr; /* 0..16 */
    uint32_t display_id;    /* 16 */
    uint32_t serial;        /* 20: monotonic non-zero, UNIQUE across entire connection */
    uint32_t width;         /* 24: user-visible orientation width in pixels */
    uint32_t height;        /* 28: user-visible orientation height in pixels */
    uint32_t dpi;           /* 32 */
    uint32_t refresh_mhz;   /* 36 */
    uint32_t transform;     /* 40: advisory pre-rotation hint only */
    uint32_t reserved;      /* 44 */
}; /* 48 bytes */

enum uhp_configure_reject_reason {
    UHP_CFG_REJECT_UNSUPPORTED_MODE = 0,
    UHP_CFG_REJECT_FIXED_SIZE       = 1,
    UHP_CFG_REJECT_BUSY             = 2,
};

struct uhp_configure_reject {
    struct uhp_msg_hdr hdr; /* 0..16 */
    uint32_t display_id;    /* 16 */
    uint32_t serial;        /* 20 */
    uint32_t reason;        /* 24: enum uhp_configure_reject_reason */
    uint32_t reserved;      /* 28 */
    uint32_t width;         /* 32: acceptable width (required when reason=FIXED_SIZE; 0=unknown) */
    uint32_t height;        /* 36: acceptable height (required when reason=FIXED_SIZE; 0=unknown) */
}; /* 40 bytes */

struct uhp_request_mode {
    struct uhp_msg_hdr hdr;
    uint32_t display_id;
    uint32_t width;
    uint32_t height;
    uint32_t refresh_mhz;   /* 0 = keep current */
}; /* 32 bytes */

struct uhp_visible {
    struct uhp_msg_hdr hdr;
    uint32_t display_id;
    uint32_t visible;       /* 0=hidden, 1=visible */
}; /* 24 bytes */

/* 3. Buffers & Presentation */
enum uhp_buf_kind {
    UHP_BUF_MEMFD  = 1,
    UHP_BUF_DMABUF = 2,
    UHP_BUF_AHB    = 3,
};

#define UHP_USAGE_CPU_WRITE  (1u << 0)
#define UHP_USAGE_GPU_RENDER (1u << 1)

enum uhp_dataspace {
    UHP_DATASPACE_UNSPECIFIED = 0,
    UHP_DATASPACE_SRGB        = 1,
    UHP_DATASPACE_DISPLAY_P3  = 2,
};

struct uhp_format_candidate {
    uint32_t fourcc;
    uint32_t reserved;
    uint64_t modifier;
}; /* 16 bytes */

struct uhp_request_bufs {
    struct uhp_msg_hdr hdr; /* 0..16 */
    uint32_t request_id;    /* 16 */
    uint32_t display_id;    /* 20 */
    uint32_t layer_id;      /* 24 */
    uint32_t serial;        /* 28 */
    uint32_t width;         /* 32 */
    uint32_t height;        /* 36 */
    uint32_t count;         /* 40 */
    uint32_t kinds_mask;    /* 44: unordered bitmask of (1u << uhp_buf_kind) */
    uint32_t usage;         /* 48: UHP_USAGE_* */
    uint32_t format_count;  /* 52: 1..=32 (guest preference order) */
    struct uhp_format_candidate formats[UHP_MAX_FORMAT_CANDIDATES]; /* 56..568 */
}; /* 568 bytes */

struct uhp_plane_desc {
    uint32_t fd_index;
    uint32_t stride;
    uint64_t offset;
    uint64_t size;
}; /* 24 bytes */

struct uhp_reg_buf {
    struct uhp_msg_hdr hdr; /* 0..16 */
    uint32_t request_id;    /* 16 */
    uint32_t display_id;    /* 20 */
    uint32_t layer_id;      /* 24 */
    uint32_t serial;        /* 28 */
    uint32_t buffer_id;     /* 32: unique non-zero across entire connection */
    uint32_t kind;          /* 36: enum uhp_buf_kind */
    uint32_t fourcc;        /* 40 */
    uint32_t width;         /* 44 */
    uint32_t height;        /* 48 */
    uint32_t dataspace;     /* 52: enum uhp_dataspace */
    uint64_t modifier;      /* 56 */
    uint32_t plane_count;   /* 64: 0 for AHB, 1..=4 for MEMFD/DMABUF */
    uint32_t reserved;      /* 68 */
    struct uhp_plane_desc planes[UHP_MAX_PLANES]; /* 72..168 */
}; /* 168 bytes */

enum uhp_buf_fail_reason {
    UHP_BUF_FAIL_UNSUPPORTED_FORMAT = 0,
    UHP_BUF_FAIL_UNSUPPORTED_KIND   = 1,
    UHP_BUF_FAIL_INVALID_PARAMS     = 2,
    UHP_BUF_FAIL_LIMIT_EXCEEDED     = 3,
    UHP_BUF_FAIL_ALLOC_FAILED       = 4,
};

struct uhp_bufs_failed {
    struct uhp_msg_hdr hdr;
    uint32_t request_id;
    uint32_t reason;
}; /* 24 bytes */

struct uhp_unreg_buf {
    struct uhp_msg_hdr hdr;
    uint32_t buffer_id;
    uint32_t reserved;
}; /* 24 bytes */

#define UHP_PRESENT_F_FULL              (1u << 0)
#define UHP_PRESENT_F_HAS_ACQUIRE_FENCE (1u << 1)
#define UHP_PRESENT_F_OPAQUE            (1u << 2)
#define UHP_PRESENT_F_PREMULTIPLIED     (1u << 3)
#define UHP_PRESENT_F_HIDE_LAYER        (1u << 4)

struct uhp_present {
    struct uhp_msg_hdr hdr; /* 0..16 */
    uint32_t display_id;    /* 16 */
    uint32_t layer_id;      /* 20 */
    uint32_t serial;        /* 24 */
    uint32_t buffer_id;     /* 28 */
    uint64_t frame_seq;     /* 32 */
    uint64_t input_seq;     /* 40 */
    uint64_t target_ns;     /* 48 */
    uint32_t flags;         /* 56 */
    int32_t  z_order;       /* 60 */
    uint32_t transform;     /* 64 */
    uint32_t damage_count;  /* 68 */
    struct uhp_rect src;    /* 72..88 */
    struct uhp_rect dst;    /* 88..104 */
    struct uhp_rect damage[UHP_MAX_DAMAGE_RECTS]; /* 104..360 */
}; /* 360 bytes */

#define UHP_RELEASE_F_HAS_FENCE (1u << 0)

struct uhp_release {
    struct uhp_msg_hdr hdr;
    uint32_t buffer_id;
    uint32_t flags;
    uint64_t frame_seq;
}; /* 32 bytes */

enum uhp_present_status {
    UHP_PRESENT_SHOWN            = 0,
    UHP_PRESENT_DROPPED          = 1,
    UHP_PRESENT_LATE             = 2,
    UHP_PRESENT_TIMEOUT_HOST_ERR = 3,
};

enum uhp_time_source {
    UHP_TIME_UNKNOWN       = 0,
    UHP_TIME_HWC_FENCE     = 1,
    UHP_TIME_SUBMIT_RETURN = 2,
};

struct uhp_presented {
    struct uhp_msg_hdr hdr;
    uint32_t display_id;
    uint32_t layer_id;
    uint32_t status;
    uint32_t time_source;
    uint64_t frame_seq;
    uint64_t present_ns;
}; /* 48 bytes */

/* 4. VSync Clock Calibration */
struct uhp_tick_ctl {
    struct uhp_msg_hdr hdr;
    uint32_t display_id;
    uint32_t enable;
}; /* 24 bytes */

struct uhp_tick {
    struct uhp_msg_hdr hdr;
    uint32_t display_id;
    uint32_t time_source;
    uint64_t vsync_ns;
    uint64_t period_ns;
    uint64_t deadline_offset_ns;
}; /* 48 bytes */

/* 5. Cursor */
#define UHP_CURSOR_F_HAS_MEMFD (1u << 0)

struct uhp_cursor_shape {
    struct uhp_msg_hdr hdr;
    uint32_t display_id;
    uint32_t flags;
    uint32_t width;
    uint32_t height;
    int32_t  hot_x;
    int32_t  hot_y;
    uint32_t stride;
    uint32_t format;
    uint64_t offset;
    uint64_t size;
}; /* 64 bytes */

struct uhp_cursor_pos {
    struct uhp_msg_hdr hdr;
    uint32_t display_id;
    uint32_t serial;
    uint32_t visible;
    uint32_t reserved;
    int32_t  x_fp16;
    int32_t  y_fp16;
}; /* 40 bytes */

/* 6. Lock-Free SPSC Input Ring */
#define UHP_INPUT_MAGIC    0x49504855u /* 'UHPI' */
#define UHP_INPUT_VERSION  1u
#define UHP_INPUT_RING_CAP 1024u

enum uhp_input_type {
    UHP_IN_KEY         = 1,
    UHP_IN_POINTER_ABS = 2,
    UHP_IN_POINTER_REL = 3,
    UHP_IN_SCROLL      = 4,
    UHP_IN_RESET       = 5,
};

#define UHP_IN_F_COALESCABLE (1u << 0)
#define UHP_IN_F_BATCH_END   (1u << 1)

#define UHP_BTN_LEFT    (1u << 0)
#define UHP_BTN_RIGHT   (1u << 1)
#define UHP_BTN_MIDDLE  (1u << 2)
#define UHP_BTN_BACK    (1u << 3)
#define UHP_BTN_FORWARD (1u << 4)

#define UHP_MOD_LCTRL       (1u << 0)
#define UHP_MOD_LSHIFT      (1u << 1)
#define UHP_MOD_LALT        (1u << 2)
#define UHP_MOD_LGUI        (1u << 3)
#define UHP_MOD_RCTRL       (1u << 4)
#define UHP_MOD_RSHIFT      (1u << 5)
#define UHP_MOD_RALT        (1u << 6)
#define UHP_MOD_RGUI        (1u << 7)
#define UHP_MOD_CAPS_LOCK   (1u << 8)
#define UHP_MOD_NUM_LOCK    (1u << 9)
#define UHP_MOD_SCROLL_LOCK (1u << 10)

enum uhp_scroll_phase {
    UHP_SCROLL_DISCRETE        = 0,
    UHP_SCROLL_BEGIN           = 1,
    UHP_SCROLL_CHANGE          = 2,
    UHP_SCROLL_END             = 3,
    UHP_SCROLL_MOMENTUM_CHANGE = 4,
    UHP_SCROLL_MOMENTUM_END    = 5,
    UHP_SCROLL_CANCEL          = 6,
};

#define UHP_SCROLL_F_HIGH_RES         (1u << 0)
#define UHP_SCROLL_F_NATURAL_INVERTED (1u << 1)

struct uhp_input_event {
    uint64_t time_ns;   /* 0..8 */
    uint64_t seq;       /* 8..16 */
    uint16_t type;      /* 16..18 */
    uint16_t flags;     /* 18..20 */
    uint32_t serial;    /* 20..24 */
    union {
        struct { uint16_t page; uint16_t usage; uint8_t pressed; uint8_t repeat; uint16_t pad; } key;
        struct { int32_t x_fp16; int32_t y_fp16; uint32_t buttons; } ptr_abs;
        struct { int32_t dx_fp16; int32_t dy_fp16; uint32_t buttons; } ptr_rel;
        struct { int32_t dx_120; int32_t dy_120; uint8_t phase; uint8_t axis_flags; uint16_t pad; } scroll;
        struct { uint32_t buttons; uint32_t modifiers; uint32_t reason; } reset;
        uint8_t raw[40];
    } u;                /* 24..64 */
}; /* 64 bytes */

struct uhp_input_shm_hdr {
    uint32_t magic;             /* 0 */
    uint32_t version;           /* 4 */
    uint32_t data_offset;       /* 8:  192 */
    uint32_t entry_size;        /* 12: 64 */
    uint32_t capacity;          /* 16: power of 2 (default 1024) */
    uint32_t flags;             /* 20 */
    uint8_t  pad0[40];          /* 24..64 */

    uint32_t head;              /* 64 */
    uint32_t host_flags;        /* 68 */
    uint32_t dropped;           /* 72 */
    uint8_t  pad1[52];          /* 76..128 */

    uint32_t tail;              /* 128 */
    uint32_t consumer_sleeping; /* 132 */
    uint8_t  pad2[56];          /* 136..192 */
}; /* 192 bytes */

/* Compile-time ABI layout verification */
UHP_STATIC_ASSERT(sizeof(struct uhp_msg_hdr) == 16, "uhp_msg_hdr size");
UHP_STATIC_ASSERT(sizeof(struct uhp_rect) == 16, "uhp_rect size");
UHP_STATIC_ASSERT(sizeof(struct uhp_hello) == 48, "uhp_hello size");
UHP_STATIC_ASSERT(sizeof(struct uhp_display_event) == 24, "uhp_display_event size");
UHP_STATIC_ASSERT(sizeof(struct uhp_configure) == 48, "uhp_configure size");
UHP_STATIC_ASSERT(sizeof(struct uhp_configure_reject) == 40, "uhp_configure_reject size");
UHP_STATIC_ASSERT(offsetof(struct uhp_configure_reject, width) == 32, "uhp_configure_reject.width");
UHP_STATIC_ASSERT(offsetof(struct uhp_configure_reject, height) == 36, "uhp_configure_reject.height");
UHP_STATIC_ASSERT(sizeof(struct uhp_request_mode) == 32, "uhp_request_mode size");
UHP_STATIC_ASSERT(sizeof(struct uhp_visible) == 24, "uhp_visible size");
UHP_STATIC_ASSERT(sizeof(struct uhp_format_candidate) == 16, "uhp_format_candidate size");
UHP_STATIC_ASSERT(sizeof(struct uhp_request_bufs) == 568, "uhp_request_bufs size");
UHP_STATIC_ASSERT(offsetof(struct uhp_request_bufs, formats) == 56, "uhp_request_bufs.formats");
UHP_STATIC_ASSERT(sizeof(struct uhp_plane_desc) == 24, "uhp_plane_desc size");
UHP_STATIC_ASSERT(sizeof(struct uhp_reg_buf) == 168, "uhp_reg_buf size");
UHP_STATIC_ASSERT(offsetof(struct uhp_reg_buf, modifier) == 56, "uhp_reg_buf.modifier");
UHP_STATIC_ASSERT(offsetof(struct uhp_reg_buf, planes) == 72, "uhp_reg_buf.planes");
UHP_STATIC_ASSERT(sizeof(struct uhp_bufs_failed) == 24, "uhp_bufs_failed size");
UHP_STATIC_ASSERT(sizeof(struct uhp_unreg_buf) == 24, "uhp_unreg_buf size");
UHP_STATIC_ASSERT(sizeof(struct uhp_present) == 360, "uhp_present size");
UHP_STATIC_ASSERT(offsetof(struct uhp_present, damage) == 104, "uhp_present.damage");
UHP_STATIC_ASSERT(sizeof(struct uhp_release) == 32, "uhp_release size");
UHP_STATIC_ASSERT(sizeof(struct uhp_presented) == 48, "uhp_presented size");
UHP_STATIC_ASSERT(sizeof(struct uhp_tick_ctl) == 24, "uhp_tick_ctl size");
UHP_STATIC_ASSERT(sizeof(struct uhp_tick) == 48, "uhp_tick size");
UHP_STATIC_ASSERT(sizeof(struct uhp_cursor_shape) == 64, "uhp_cursor_shape size");
UHP_STATIC_ASSERT(sizeof(struct uhp_cursor_pos) == 40, "uhp_cursor_pos size");
UHP_STATIC_ASSERT(sizeof(struct uhp_input_event) == 64, "uhp_input_event size");
UHP_STATIC_ASSERT(offsetof(struct uhp_input_event, u) == 24, "uhp_input_event.u");
UHP_STATIC_ASSERT(sizeof(struct uhp_input_shm_hdr) == 192, "uhp_input_shm_hdr size");
UHP_STATIC_ASSERT(offsetof(struct uhp_input_shm_hdr, head) == 64, "uhp_input_shm_hdr.head");
UHP_STATIC_ASSERT(offsetof(struct uhp_input_shm_hdr, tail) == 128, "uhp_input_shm_hdr.tail");

#undef UHP_STATIC_ASSERT
#ifdef __cplusplus
}
#endif

#endif /* UHP_V1_H */
