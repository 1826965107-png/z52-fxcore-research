/*
 * z52_vg.c — Hardware-Agnostic Vector Primitive Batch & Synchronous OpenVG Driver (UI v4 Phase 3A-2).
 *
 * Pure read-only code module (ZERO writable .data/.bss, ZERO heap, ZERO libc).
 * Strictly executes via target's verified synchronous GRAPHIC-task IPC wrappers
 * (fw_vg_set_scissor_bl / fw_vg_fill_rect_bl / fw_vg_stroke_rect_bl / fw_vg_finish
 * using single-query cached surface height, eliminating per-primitive surface queries).
 */
#include "z52_vg.h"
#include "z52_mem.h"
#include "fw_platform_backend.h"

/* ---- Rect Utilities ---- */

int z52_vg_rect_intersect(const z52_vg_rect_t *a, const z52_vg_rect_t *b, z52_vg_rect_t *out) {
    if (!a || !b || !out) return 0;
    int16_t x0 = (a->x0 > b->x0) ? a->x0 : b->x0;
    int16_t y0 = (a->y0 > b->y0) ? a->y0 : b->y0;
    int16_t x1 = (a->x1 < b->x1) ? a->x1 : b->x1;
    int16_t y1 = (a->y1 < b->y1) ? a->y1 : b->y1;
    if (x1 <= x0 || y1 <= y0) {
        out->x0 = out->y0 = out->x1 = out->y1 = 0;
        return 0;
    }
    out->x0 = x0;
    out->y0 = y0;
    out->x1 = x1;
    out->y1 = y1;
    return 1;
}

void z52_vg_rect_union(z52_vg_rect_t *acc, int *has_acc, const z52_vg_rect_t *r) {
    if (!acc || !has_acc || z52_vg_rect_is_empty(r)) return;
    if (!(*has_acc)) {
        *acc     = *r;
        *has_acc = 1;
        return;
    }
    if (r->x0 < acc->x0) acc->x0 = r->x0;
    if (r->y0 < acc->y0) acc->y0 = r->y0;
    if (r->x1 > acc->x1) acc->x1 = r->x1;
    if (r->y1 > acc->y1) acc->y1 = r->y1;
}

/* ---- Batch Builder ---- */

int z52_vg_builder_begin(
    z52_vg_builder_t    *b,
    void                *buf,
    uint32_t             buf_cap,
    uint32_t             seq,
    uint32_t             mount_gen,
    uint32_t             page_gen,
    const z52_vg_rect_t *viewport) {
    if (!b) return Z52_VG_ERR_ARG;
    z52_mem_zero(b, sizeof(*b));
    if (!buf || buf_cap < (uint32_t)sizeof(z52_vg_batch_hdr_t)) {
        b->overflowed   = 1u;
        b->needed_bytes = (uint32_t)sizeof(z52_vg_batch_hdr_t);
        return Z52_VG_ERR_OVERFLOW;
    }
    if ((((uintptr_t)buf) & 3u) != 0u) {
        return Z52_VG_ERR_ARG;
    }
    uint32_t cmd_cap = (buf_cap - (uint32_t)sizeof(z52_vg_batch_hdr_t)) / (uint32_t)sizeof(z52_vg_cmd_t);
    z52_vg_batch_hdr_t *hdr = (z52_vg_batch_hdr_t *)buf;
    z52_mem_zero(hdr, sizeof(*hdr));
    hdr->magic     = Z52_VG_BATCH_MAGIC;
    hdr->version   = Z52_VG_BATCH_VERSION;
    hdr->seq       = seq;
    hdr->mount_gen = mount_gen;
    hdr->page_gen  = page_gen;
    hdr->cmd_count = 0u;
    hdr->cmd_cap   = cmd_cap;
    if (viewport) {
        hdr->viewport = *viewport;
    } else {
        hdr->viewport.x0 = 0;
        hdr->viewport.y0 = 0;
        hdr->viewport.x1 = 0x7FFF;
        hdr->viewport.y1 = 0x7FFF;
    }

    b->hdr          = hdr;
    b->cmds         = (z52_vg_cmd_t *)((uint8_t *)buf + sizeof(z52_vg_batch_hdr_t));
    b->buf_cap      = buf_cap;
    b->needed_bytes = (uint32_t)sizeof(z52_vg_batch_hdr_t);
    return Z52_VG_OK;
}

static int builder_push_cmd(z52_vg_builder_t *b, const z52_vg_cmd_t *cmd) {
    if (!b || !b->hdr || !cmd) return Z52_VG_ERR_ARG;
    if (cmd->w <= 0 || cmd->h <= 0) {
        return Z52_VG_ERR_ARG;
    }
    /* Always track exact required bytes even after overflow so caller records needed size */
    if (b->needed_bytes <= 0xFFFFFFFFu - (uint32_t)sizeof(z52_vg_cmd_t)) {
        b->needed_bytes += (uint32_t)sizeof(z52_vg_cmd_t);
    }
    if (b->overflowed || b->hdr->cmd_count >= b->hdr->cmd_cap) {
        b->overflowed = 1u;
        return Z52_VG_ERR_OVERFLOW;
    }
    b->cmds[b->hdr->cmd_count++] = *cmd;

    /* Expand dirty bounds */
    int32_t x1 = (int32_t)cmd->x + (int32_t)cmd->w;
    int32_t y1 = (int32_t)cmd->y + (int32_t)cmd->h;
    if (x1 > 0x7FFF) x1 = 0x7FFF;
    if (y1 > 0x7FFF) y1 = 0x7FFF;
    z52_vg_rect_t r = { cmd->x, cmd->y, (int16_t)x1, (int16_t)y1 };
    int has = (int)b->has_bounds;
    z52_vg_rect_union(&b->hdr->dirty_bounds, &has, &r);
    b->has_bounds = (uint8_t)has;
    return Z52_VG_OK;
}

int z52_vg_builder_fill_rect(
    z52_vg_builder_t *b, int16_t x, int16_t y, int16_t w, int16_t h, uint16_t radius, uint32_t color_rgba) {
    z52_vg_cmd_t c = {0};
    c.kind   = Z52_VG_CMD_FILL_RECT;
    c.radius = radius;
    c.x      = x;
    c.y      = y;
    c.w      = w;
    c.h      = h;
    c.color  = color_rgba;
    return builder_push_cmd(b, &c);
}

int z52_vg_builder_stroke_rect(
    z52_vg_builder_t *b, int16_t x, int16_t y, int16_t w, int16_t h, uint16_t radius, uint16_t stroke_w, uint32_t color_rgba) {
    z52_vg_cmd_t c = {0};
    c.kind     = Z52_VG_CMD_STROKE_RECT;
    c.radius   = radius;
    c.x        = x;
    c.y        = y;
    c.w        = w;
    c.h        = h;
    c.stroke_w = (stroke_w > 0u) ? stroke_w : 1u;
    c.color    = color_rgba;
    return builder_push_cmd(b, &c);
}

int z52_vg_builder_tick(
    z52_vg_builder_t *b, int16_t x, int16_t y, int16_t w, int16_t h, uint32_t color_rgba) {
    z52_vg_cmd_t c = {0};
    c.kind  = Z52_VG_CMD_TICK;
    c.x     = x;
    c.y     = y;
    c.w     = w;
    c.h     = h;
    c.color = color_rgba;
    return builder_push_cmd(b, &c);
}

int z52_vg_builder_arrow(
    z52_vg_builder_t *b, int16_t x, int16_t y, int16_t w, int16_t h, uint8_t dir_flag, uint32_t color_rgba) {
    if (dir_flag > Z52_VG_ARROW_CHEVRON_RIGHT) return Z52_VG_ERR_ARG;
    z52_vg_cmd_t c = {0};
    c.kind  = Z52_VG_CMD_ARROW;
    c.flags = dir_flag;
    c.x     = x;
    c.y     = y;
    c.w     = w;
    c.h     = h;
    c.color = color_rgba;
    return builder_push_cmd(b, &c);
}

int z52_vg_builder_finish(z52_vg_builder_t *b, uint32_t *out_used_bytes, uint32_t *out_needed_bytes) {
    if (out_used_bytes)   *out_used_bytes   = 0u;
    if (out_needed_bytes) *out_needed_bytes = b ? b->needed_bytes : 0u;
    if (!b || !b->hdr) return Z52_VG_ERR_ARG;
    if (b->overflowed) {
        /* Invalidate header magic so an overflowed buffer can never be consumed accidentally */
        b->hdr->magic = 0u;
        return Z52_VG_ERR_OVERFLOW;
    }
    uint32_t used = (uint32_t)sizeof(z52_vg_batch_hdr_t) + b->hdr->cmd_count * (uint32_t)sizeof(z52_vg_cmd_t);
    if (used > b->buf_cap) {
        b->hdr->magic = 0u;
        if (out_needed_bytes) *out_needed_bytes = used;
        return Z52_VG_ERR_OVERFLOW;
    }
    if (out_used_bytes) *out_used_bytes = used;
    return Z52_VG_OK;
}

/* ---- Default C1.20 Synchronous GRAPHIC IPC Backend ---- */

static int fw_default_get_surface_wh(void *ctx, uint32_t *out_w, uint32_t *out_h) {
    if (!fw_be_vg_get_surface_wh(out_w, out_h)) {
        return Z52_VG_ERR_SURFACE;
    }
    if (ctx) {
        *(uint32_t *)ctx = *out_h;
    }
    return Z52_VG_OK;
}

static int fw_default_set_scissor(void *ctx, const z52_vg_rect_t *rect) {
    uint32_t sh = ctx ? *(const uint32_t *)ctx : 0u;
    if (rect) {
        int16_t xyxy[4] = { rect->x0, rect->y0, rect->x1, rect->y1 };
        fw_be_vg_set_scissor_tl_with_sh(sh, xyxy);
    } else {
        fw_be_vg_set_scissor_tl_with_sh(sh, NULL);
    }
    return Z52_VG_OK;
}

static int fw_default_fill_rect(
    void *ctx, int32_t x, int32_t y, int32_t w, int32_t h, uint32_t color_rgba, int32_t radius) {
    uint32_t sh = ctx ? *(const uint32_t *)ctx : 0u;
    fw_be_vg_fill_rect_tl_with_sh(sh, x, y, w, h, color_rgba, radius);
    return Z52_VG_OK;
}

static int fw_default_stroke_rect(
    void *ctx, int32_t x, int32_t y, int32_t w, int32_t h, uint32_t color_rgba, int32_t stroke_w, int32_t radius) {
    uint32_t sh = ctx ? *(const uint32_t *)ctx : 0u;
    fw_be_vg_stroke_rect_tl_with_sh(sh, x, y, w, h, color_rgba, stroke_w, radius);
    return Z52_VG_OK;
}

static int fw_default_finish(void *ctx) {
    (void)ctx;
#if FW_BE_BARE_METAL
    fw_vg_finish();
#endif
    return Z52_VG_OK;
}

static const z52_vg_ops_t k_default_vg_ops = {
    .ctx            = NULL,
    .get_surface_wh = fw_default_get_surface_wh,
    .set_scissor    = fw_default_set_scissor,
    .fill_rect      = fw_default_fill_rect,
    .stroke_rect    = fw_default_stroke_rect,
    .finish         = fw_default_finish,
};

/* Compose crisp pixel-aligned directional triangles / chevrons purely from verified
 * synchronous fill_rect calls (zero unmodelled VG opcodes, zero Z63_GFX skips). */
static int exec_arrow(const z52_vg_ops_t *be, const z52_vg_cmd_t *c) {
    int32_t x = (int32_t)c->x;
    int32_t y = (int32_t)c->y;
    int32_t w = (int32_t)c->w;
    int32_t h = (int32_t)c->h;
    if (w < 2 || h < 3) return Z52_VG_ERR_BAD_CMD;

    if (c->flags == Z52_VG_ARROW_CHEVRON_RIGHT) {
        /* Crisp 2px-thick '>' chevron composed from horizontal step bars */
        int32_t half = h / 2;
        if (half < 2) half = 2;
        int32_t steps = (half < w) ? half : w;
        if (steps < 2) steps = 2;
        int32_t thick = (w >= 8) ? 3 : 2;
        for (int32_t s = 0; s < steps; s++) {
            int32_t dx = (s * (w - thick)) / ((steps > 1) ? (steps - 1) : 1);
            int32_t ty = y + (s * half) / steps;
            int32_t by = y + h - 1 - (s * half) / steps;
            int32_t sh = (half / steps) + 1;
            if (sh < 2) sh = 2;
            int rc = be->fill_rect(be->ctx, x + dx, ty, thick, sh, c->color, 0);
            if (rc != Z52_VG_OK) return rc;
            if (by > ty) {
                rc = be->fill_rect(be->ctx, x + dx, by - (sh - 1), thick, sh, c->color, 0);
                if (rc != Z52_VG_OK) return rc;
            }
        }
        return Z52_VG_OK;
    }

    /* Filled '<' or '>' edit triangle composed from vertical slices (1 slice per px of width, capped) */
    int32_t cols = (w > 10) ? 10 : w;
    int32_t col_w = (w + cols - 1) / cols;
    for (int32_t i = 0; i < cols; i++) {
        /* fraction from apex (i=0) to base (i=cols-1) */
        int32_t frac_num = i + 1;
        int32_t slice_h  = (h * frac_num) / cols;
        if (slice_h < 2) slice_h = 2;
        if (slice_h > h) slice_h = h;
        int32_t sy = y + (h - slice_h) / 2;
        int32_t sx;
        if (c->flags == Z52_VG_ARROW_LEFT) {
            sx = x + (i * w) / cols;
        } else {
            sx = x + w - ((i + 1) * w) / cols;
        }
        int32_t sw = col_w;
        if (sx + sw > x + w) sw = (x + w) - sx;
        if (sw < 1) sw = 1;
        int rc = be->fill_rect(be->ctx, sx, sy, sw, slice_h, c->color, 0);
        if (rc != Z52_VG_OK) return rc;
    }
    return Z52_VG_OK;
}

int z52_vg_execute_batch(
    const void           *batch_buf,
    uint32_t              batch_bytes,
    const z52_vg_rect_t  *native_clip,
    const z52_vg_ops_t   *ops,
    z52_vg_exec_result_t *out_res) {
    z52_vg_exec_result_t res;
    z52_mem_zero(&res, sizeof(res));

    uint32_t default_sh = 0u;
    z52_vg_ops_t local_ops;
    const z52_vg_ops_t *be;
    if (ops) {
        be = ops;
    } else {
        local_ops     = k_default_vg_ops;
        local_ops.ctx = &default_sh;
        be            = &local_ops;
    }
    if (!be->get_surface_wh || !be->set_scissor || !be->fill_rect || !be->stroke_rect) {
        res.error = Z52_VG_ERR_ARG;
        if (out_res) *out_res = res;
        return res.error;
    }
    if (!batch_buf || batch_bytes < (uint32_t)sizeof(z52_vg_batch_hdr_t) || (((uintptr_t)batch_buf) & 3u) != 0u) {
        res.error = Z52_VG_ERR_BAD_BATCH;
        if (out_res) *out_res = res;
        return res.error;
    }

    const z52_vg_batch_hdr_t *hdr = (const z52_vg_batch_hdr_t *)batch_buf;
    if (hdr->magic != Z52_VG_BATCH_MAGIC || hdr->version != Z52_VG_BATCH_VERSION || hdr->cmd_count > hdr->cmd_cap) {
        res.error = Z52_VG_ERR_BAD_BATCH;
        if (out_res) *out_res = res;
        return res.error;
    }
    uint32_t required = (uint32_t)sizeof(z52_vg_batch_hdr_t) + hdr->cmd_count * (uint32_t)sizeof(z52_vg_cmd_t);
    if (required > batch_bytes) {
        res.error = Z52_VG_ERR_BAD_BATCH;
        if (out_res) *out_res = res;
        return res.error;
    }
    if (hdr->cmd_count == 0u) {
        if (out_res) *out_res = res;
        return Z52_VG_OK;
    }

    uint32_t sw = 0u, sh = 0u;
    if (be->get_surface_wh(be->ctx, &sw, &sh) != Z52_VG_OK || sw == 0u || sh == 0u || sw > 0x7FFFu || sh > 0x7FFFu) {
        res.error = Z52_VG_ERR_SURFACE;
        if (out_res) *out_res = res;
        return res.error;
    }
    res.surface_w = sw;
    res.surface_h = sh;

    /* Effective scissor = surface ∩ batch.viewport ∩ native_clip (if provided) */
    z52_vg_rect_t eff = { 0, 0, (int16_t)sw, (int16_t)sh };
    if (!z52_vg_rect_intersect(&eff, &hdr->viewport, &eff)) {
        res.clipped_empty = 1u;
        if (out_res) *out_res = res;
        return Z52_VG_OK;
    }
    if (native_clip && !z52_vg_rect_intersect(&eff, native_clip, &eff)) {
        res.clipped_empty = 1u;
        if (out_res) *out_res = res;
        return Z52_VG_OK;
    }

    int rc = be->set_scissor(be->ctx, &eff);
    if (rc != Z52_VG_OK) {
        res.error = (rc < 0) ? rc : Z52_VG_ERR_BACKEND;
        if (out_res) *out_res = res;
        return res.error;
    }

    const z52_vg_cmd_t *cmds = (const z52_vg_cmd_t *)((const uint8_t *)batch_buf + sizeof(z52_vg_batch_hdr_t));
    for (uint32_t i = 0u; i < hdr->cmd_count; i++) {
        const z52_vg_cmd_t *c = &cmds[i];
        if (c->w <= 0 || c->h <= 0 ||
            c->kind < Z52_VG_CMD_FILL_RECT || c->kind > Z52_VG_CMD_ARROW) {
            res.error = Z52_VG_ERR_BAD_CMD;
            break;
        }
        /* CPU-side effective scissor bounding-box culling before issuing backend IPC.
         * Expand STROKE_RECT by half stroke width (rounded up) so edge strokes are never mis-culled. */
        int32_t pad = 0;
        if (c->kind == Z52_VG_CMD_STROKE_RECT) {
            int32_t sw_px = (c->stroke_w > 0u) ? (int32_t)c->stroke_w : 1;
            pad = (sw_px + 1) / 2;
        }
        int32_t cx0 = (int32_t)c->x - pad;
        int32_t cy0 = (int32_t)c->y - pad;
        int32_t cx1 = (int32_t)c->x + (int32_t)c->w + pad;
        int32_t cy1 = (int32_t)c->y + (int32_t)c->h + pad;
        if (cx1 <= (int32_t)eff.x0 || cx0 >= (int32_t)eff.x1 ||
            cy1 <= (int32_t)eff.y0 || cy0 >= (int32_t)eff.y1) {
            continue;
        }
        /* Clamp rounded-corner radius to min(w, h) / 2 to satisfy platform rounded-rect invariant (w - 2*r >= 0) */
        int32_t max_r = ((c->w < c->h) ? (int32_t)c->w : (int32_t)c->h) / 2;
        int32_t r     = ((int32_t)c->radius > max_r) ? max_r : (int32_t)c->radius;
        if (r < 0) r = 0;

        int cmd_rc = Z52_VG_OK;
        if (c->kind == Z52_VG_CMD_FILL_RECT || c->kind == Z52_VG_CMD_TICK) {
            if ((c->color & 0xFFu) != 0u) {
                cmd_rc = be->fill_rect(be->ctx, c->x, c->y, c->w, c->h, c->color, (c->kind == Z52_VG_CMD_TICK) ? 0 : r);
            }
        } else if (c->kind == Z52_VG_CMD_STROKE_RECT) {
            if ((c->color & 0xFFu) != 0u) {
                int32_t stroke_w = (c->stroke_w > 0u) ? (int32_t)c->stroke_w : 1;
                cmd_rc = be->stroke_rect(be->ctx, c->x, c->y, c->w, c->h, c->color, stroke_w, r);
            }
        } else if (c->kind == Z52_VG_CMD_ARROW) {
            if ((c->color & 0xFFu) != 0u) {
                cmd_rc = exec_arrow(be, c);
            }
        } else {
            cmd_rc = Z52_VG_ERR_BAD_CMD;
        }

        if (cmd_rc != Z52_VG_OK) {
            res.error = (cmd_rc < 0) ? cmd_rc : Z52_VG_ERR_BACKEND;
            break;
        }
        res.cmds_executed++;
    }

    /* Unconditionally restore full-surface scissor on every exit path (normal OR error!) */
    int restore_rc = be->set_scissor(be->ctx, NULL);
    res.scissor_restored = (restore_rc == Z52_VG_OK) ? 1u : 0u;
    if (res.error == Z52_VG_OK && restore_rc != Z52_VG_OK) {
        res.error = (restore_rc < 0) ? restore_rc : Z52_VG_ERR_BACKEND;
    }

    if (res.error == Z52_VG_OK && res.cmds_executed > 0u && be->finish) {
        int fin_rc = be->finish(be->ctx);
        if (fin_rc != Z52_VG_OK) {
            res.error = (fin_rc < 0) ? fin_rc : Z52_VG_ERR_BACKEND;
        }
    }

    if (out_res) *out_res = res;
    return res.error;
}
