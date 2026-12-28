/*
 * z52_vg.h — Hardware-Agnostic Vector Primitive Batch & Synchronous OpenVG Driver (UI v4 Phase 3A-2).
 *
 * Pure read-only code module (ZERO writable .data/.bss, ZERO heap, ZERO libc).
 * Layering boundary (03a2_graphics.md):
 *   - Lives in runtime/drivers/; NEVER includes runtime/ui/ or features/.
 *   - Knows ONLY geometric primitives, clip rects, surface bounds, and synchronous
 *     GRAPHIC-task OpenVG IPC wrappers (never calls bare Khronos vg* on MenuApp!).
 *   - Zero persistent VGPath/VGPaint handles across frames; restores VG scissor on
 *     every exit path (normal or error) and latches first error cleanly.
 */
#ifndef Z52_VG_H
#define Z52_VG_H

#include <stddef.h>
#include <stdint.h>

#define Z52_VG_BATCH_MAGIC          0x5A355647u /* "Z5VG" */
#define Z52_VG_BATCH_VERSION        1u

/* Status / error codes */
#define Z52_VG_OK                   0
#define Z52_VG_ERR_ARG              (-1)
#define Z52_VG_ERR_OVERFLOW         (-2)
#define Z52_VG_ERR_BAD_BATCH        (-3)
#define Z52_VG_ERR_SURFACE          (-4)
#define Z52_VG_ERR_BAD_CMD          (-5)
#define Z52_VG_ERR_BACKEND          (-6)

/* Vector primitive kinds */
#define Z52_VG_CMD_FILL_RECT        1u /* Filled rect / rounded rect */
#define Z52_VG_CMD_STROKE_RECT      2u /* Stroked rect / rounded rect */
#define Z52_VG_CMD_TICK             3u /* Crisp tick mark (vertical or horizontal) */
#define Z52_VG_CMD_ARROW            4u /* Crisp directional arrow / subpage chevron */

/* Arrow direction flags (for Z52_VG_CMD_ARROW) */
#define Z52_VG_ARROW_LEFT           0u /* '<' filled triangle pointing left */
#define Z52_VG_ARROW_RIGHT          1u /* '>' filled triangle pointing right */
#define Z52_VG_ARROW_CHEVRON_RIGHT  2u /* '>' crisp open chevron for subpage branch */

/* Top-left screen rectangle (inclusive x0/y0, exclusive x1/y1) */
typedef struct z52_vg_rect {
    int16_t x0;
    int16_t y0;
    int16_t x1;
    int16_t y1;
} z52_vg_rect_t;

/* Packed 20-byte POD primitive command (zero pointers) */
typedef struct z52_vg_cmd {
    uint8_t  kind;     /* Z52_VG_CMD_* */
    uint8_t  flags;    /* Z52_VG_ARROW_* for ARROW, 0 otherwise */
    uint16_t radius;   /* Corner radius in px (clamped to min(w, h) / 2) */
    int16_t  x;
    int16_t  y;
    int16_t  w;
    int16_t  h;
    uint16_t stroke_w; /* Line width for STROKE_RECT (>= 1) */
    uint16_t _pad;
    uint32_t color;    /* 0xRRGGBBAA */
} z52_vg_cmd_t;

_Static_assert(sizeof(z52_vg_cmd_t) == 20u, "z52_vg_cmd_t must be 20 bytes");

/* Batch header stored at offset 0 of a draw_batch buffer (44 bytes, 4-byte aligned) */
typedef struct z52_vg_batch_hdr {
    uint32_t      magic;
    uint16_t      version;
    uint16_t      flags;
    uint32_t      seq;          /* Content sequence matching text & graphics */
    uint32_t      mount_gen;    /* Active native GUI object mount generation */
    uint32_t      page_gen;     /* Active logical page generation */
    uint32_t      cmd_count;    /* Number of emitted z52_vg_cmd_t following header */
    uint32_t      cmd_cap;      /* Maximum z52_vg_cmd_t capacity in buffer */
    z52_vg_rect_t viewport;     /* Logical viewport clip rect */
    z52_vg_rect_t dirty_bounds; /* Union of all emitted primitive bounds */
} z52_vg_batch_hdr_t;

_Static_assert(sizeof(z52_vg_batch_hdr_t) == 44u, "z52_vg_batch_hdr_t must be 44 bytes");

/* Builder state (stack-allocated by caller while writing into a draw_batch buffer) */
typedef struct z52_vg_builder {
    z52_vg_batch_hdr_t *hdr;
    z52_vg_cmd_t       *cmds;
    uint32_t            buf_cap;
    uint32_t            needed_bytes;
    uint8_t             overflowed;
    uint8_t             has_bounds;
    uint8_t             _pad[2];
} z52_vg_builder_t;

/* Optional backend ops vtable (NULL => default C1.20 synchronous GRAPHIC IPC backend;
 * injectable by host unit tests without hardware stubs in production code). */
typedef struct z52_vg_ops {
    void *ctx;
    int (*get_surface_wh)(void *ctx, uint32_t *out_w, uint32_t *out_h);
    int (*set_scissor)(void *ctx, const z52_vg_rect_t *rect); /* NULL => restore full surface */
    int (*fill_rect)(void *ctx, int32_t x, int32_t y, int32_t w, int32_t h, uint32_t color_rgba, int32_t radius);
    int (*stroke_rect)(void *ctx, int32_t x, int32_t y, int32_t w, int32_t h, uint32_t color_rgba, int32_t stroke_w, int32_t radius);
    int (*finish)(void *ctx);
} z52_vg_ops_t;

typedef struct z52_vg_exec_result {
    int32_t  error;           /* Z52_VG_OK or first latched error code */
    uint32_t cmds_executed;
    uint32_t surface_w;
    uint32_t surface_h;
    uint8_t  clipped_empty;   /* 1 if effective scissor intersection was empty */
    uint8_t  scissor_restored;/* 1 if scissor was cleanly restored before exit */
    uint8_t  _pad[2];
} z52_vg_exec_result_t;

/* ---- Rect helpers ---- */

static inline int z52_vg_rect_is_empty(const z52_vg_rect_t *r) {
    return (!r || r->x1 <= r->x0 || r->y1 <= r->y0);
}

int z52_vg_rect_intersect(const z52_vg_rect_t *a, const z52_vg_rect_t *b, z52_vg_rect_t *out);
void z52_vg_rect_union(z52_vg_rect_t *acc, int *has_acc, const z52_vg_rect_t *r);

/* ---- Batch Builder API (pure value writes into caller's draw_batch buffer) ---- */

int z52_vg_builder_begin(
    z52_vg_builder_t    *b,
    void                *buf,
    uint32_t             buf_cap,
    uint32_t             seq,
    uint32_t             mount_gen,
    uint32_t             page_gen,
    const z52_vg_rect_t *viewport);

int z52_vg_builder_fill_rect(
    z52_vg_builder_t *b, int16_t x, int16_t y, int16_t w, int16_t h, uint16_t radius, uint32_t color_rgba);

int z52_vg_builder_stroke_rect(
    z52_vg_builder_t *b, int16_t x, int16_t y, int16_t w, int16_t h, uint16_t radius, uint16_t stroke_w, uint32_t color_rgba);

int z52_vg_builder_tick(
    z52_vg_builder_t *b, int16_t x, int16_t y, int16_t w, int16_t h, uint32_t color_rgba);

int z52_vg_builder_arrow(
    z52_vg_builder_t *b, int16_t x, int16_t y, int16_t w, int16_t h, uint8_t dir_flag, uint32_t color_rgba);

/* Finalize batch. Returns Z52_VG_OK and writes total byte length to *out_used_bytes,
 * or Z52_VG_ERR_OVERFLOW (writing required bytes to *out_needed_bytes) if capacity was exceeded. */
int z52_vg_builder_finish(z52_vg_builder_t *b, uint32_t *out_used_bytes, uint32_t *out_needed_bytes);

/* ---- Batch Execution API (synchronous GRAPHIC IPC; zero persistent VG handles) ---- */

int z52_vg_execute_batch(
    const void           *batch_buf,
    uint32_t              batch_bytes,
    const z52_vg_rect_t  *native_clip,
    const z52_vg_ops_t   *ops,
    z52_vg_exec_result_t *out_res);

#endif /* Z52_VG_H */
