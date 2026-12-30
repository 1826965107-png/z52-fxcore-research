"""Host C unit & AArch64 Pure-RO tests for UI v4 Phase 3A-2 (C4): OpenVG batch, native GUI object, and 6 vector controls."""
from __future__ import annotations

import shutil
import tempfile
import unittest
from pathlib import Path

from tests.helpers import assert_aarch64_pure_ro, compile_and_run_host_c, prepare_target_gen_dir
from z52patch.image import ROOT


class TestUiV4GraphicsHostRuntime(unittest.TestCase):
    """Deep host C behavioral verification of z52_vg, z52_gui_object, and z52_ui_draw."""

    @unittest.skipUnless(shutil.which("clang") or shutil.which("cc"), "host C compiler required")
    def test_vg_batch_gui_object_fenestra_lifecycle_and_all_six_controls(self) -> None:
        cc = shutil.which("clang") or shutil.which("cc")
        harness = r"""
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "z52_vg.h"
#include "z52_gui_object.h"
#include "z52_ui_draw.h"
#include "z52_ui_memory.h"

/* ============================================================================
 * Mock OpenVG Backend (tracks every fill/stroke/scissor/finish & injects faults)
 * ============================================================================ */
typedef struct mock_vg_call {
    uint8_t  kind; /* 1=fill, 2=stroke */
    int32_t  x, y, w, h, radius, stroke_w;
    uint32_t color;
} mock_vg_call_t;

typedef struct mock_vg_ctx {
    uint32_t sw, sh;
    int      fail_surface;
    int      fail_set_scissor;
    int      fail_on_call_idx; /* -1 => never fail */
    int      fail_finish;
    int      scissor_active;
    z52_vg_rect_t last_scissor;
    uint32_t scissor_set_cnt;
    uint32_t scissor_restore_cnt;
    uint32_t finish_cnt;
    uint32_t call_cnt;
    mock_vg_call_t calls[512];
    /* Optional hook invoked mid-draw to test reentrancy & busy-remove guards */
    void (*mid_draw_hook)(void *arg);
    void *mid_draw_arg;
} mock_vg_ctx_t;

static int mock_vg_get_wh(void *vctx, uint32_t *w, uint32_t *h) {
    mock_vg_ctx_t *c = (mock_vg_ctx_t *)vctx;
    if (c->fail_surface) return Z52_VG_ERR_SURFACE;
    *w = c->sw;
    *h = c->sh;
    return Z52_VG_OK;
}

static int mock_vg_set_scissor(void *vctx, const z52_vg_rect_t *r) {
    mock_vg_ctx_t *c = (mock_vg_ctx_t *)vctx;
    if (r) {
        if (c->fail_set_scissor) return Z52_VG_ERR_BACKEND;
        c->scissor_active = 1;
        c->last_scissor = *r;
        c->scissor_set_cnt++;
    } else {
        c->scissor_active = 0;
        c->scissor_restore_cnt++;
    }
    return Z52_VG_OK;
}

static int mock_vg_fill(void *vctx, int32_t x, int32_t y, int32_t w, int32_t h, uint32_t color, int32_t radius) {
    mock_vg_ctx_t *c = (mock_vg_ctx_t *)vctx;
    /* Invariant: rounded-corner radius must NEVER violate w - 2*r >= 0 or h - 2*r >= 0 */
    assert(w > 0 && h > 0);
    assert(radius >= 0 && radius * 2 <= w && radius * 2 <= h);
    if (c->mid_draw_hook && c->call_cnt == 0u) {
        void (*fn)(void *) = c->mid_draw_hook;
        c->mid_draw_hook = NULL;
        fn(c->mid_draw_arg);
    }
    if (c->fail_on_call_idx >= 0 && (int)c->call_cnt == c->fail_on_call_idx) {
        return Z52_VG_ERR_BACKEND;
    }
    if (c->call_cnt < 512u) {
        c->calls[c->call_cnt] = (mock_vg_call_t){1u, x, y, w, h, radius, 0, color};
    }
    c->call_cnt++;
    return Z52_VG_OK;
}

static int mock_vg_stroke(void *vctx, int32_t x, int32_t y, int32_t w, int32_t h, uint32_t color, int32_t sw, int32_t radius) {
    mock_vg_ctx_t *c = (mock_vg_ctx_t *)vctx;
    assert(w > 0 && h > 0 && sw >= 1);
    assert(radius >= 0 && radius * 2 <= w && radius * 2 <= h);
    if (c->fail_on_call_idx >= 0 && (int)c->call_cnt == c->fail_on_call_idx) {
        return Z52_VG_ERR_BACKEND;
    }
    if (c->call_cnt < 512u) {
        c->calls[c->call_cnt] = (mock_vg_call_t){2u, x, y, w, h, radius, sw, color};
    }
    c->call_cnt++;
    return Z52_VG_OK;
}

static int mock_vg_finish(void *vctx) {
    mock_vg_ctx_t *c = (mock_vg_ctx_t *)vctx;
    c->finish_cnt++;
    return c->fail_finish ? Z52_VG_ERR_BACKEND : Z52_VG_OK;
}

static void init_mock_vg(mock_vg_ctx_t *c, z52_vg_ops_t *ops) {
    memset(c, 0, sizeof(*c));
    c->sw = 720u;
    c->sh = 480u;
    c->fail_on_call_idx = -1;
    ops->ctx = c;
    ops->get_surface_wh = mock_vg_get_wh;
    ops->set_scissor = mock_vg_set_scissor;
    ops->fill_rect = mock_vg_fill;
    ops->stroke_rect = mock_vg_stroke;
    ops->finish = mock_vg_finish;
}

/* ============================================================================
 * Mock Native Container (simulates Nikon [win+0x20] linked list & fault cases)
 * ============================================================================ */
typedef struct mock_container {
    void *items[8];
    uint32_t count;
    int fail_add;
    int fail_add_but_exposed; /* insert fails AFTER exposing item in container */
    int fail_remove_stuck;    /* remove leaves item stuck in container -> MUST quarantine */
    uint32_t dirty_cnt;
} mock_container_t;

static int mc_contains(void *vctx, void *container, void *obj) {
    (void)container;
    mock_container_t *mc = (mock_container_t *)vctx;
    for (uint32_t i = 0u; i < mc->count; i++) {
        if (mc->items[i] == obj) return 1;
    }
    return 0;
}

static int mc_add(void *vctx, void *container, void *obj) {
    (void)container;
    mock_container_t *mc = (mock_container_t *)vctx;
    if (mc->fail_add_but_exposed) {
        if (mc->count < 8u) mc->items[mc->count++] = obj;
        return 0; /* report failure despite exposing obj */
    }
    if (mc->fail_add) return 0;
    if (mc->count >= 8u) return 0;
    mc->items[mc->count++] = obj;
    return 1;
}

static int mc_remove(void *vctx, void *container, void *obj) {
    (void)container;
    mock_container_t *mc = (mock_container_t *)vctx;
    if (mc->fail_remove_stuck) return 0;
    for (uint32_t i = 0u; i < mc->count; i++) {
        if (mc->items[i] == obj) {
            for (uint32_t j = i + 1u; j < mc->count; j++) mc->items[j - 1u] = mc->items[j];
            mc->count--;
            return 1;
        }
    }
    return 1;
}

static int mc_mark_dirty(void *vctx, void *container) {
    (void)container;
    mock_container_t *mc = (mock_container_t *)vctx;
    mc->dirty_cnt++;
    return 1;
}

static void init_mock_container(mock_container_t *mc, z52_gui_container_ops_t *ops) {
    memset(mc, 0, sizeof(*mc));
    ops->ctx = mc;
    ops->add = mc_add;
    ops->remove = mc_remove;
    ops->contains = mc_contains;
    ops->mark_dirty = mc_mark_dirty;
}

/* ============================================================================
 * Batch Consumer Adapter wired to real z52_ui_mem_t
 * ============================================================================ */
static uint8_t g_pool_buf[65536] __attribute__((aligned(64)));

uint32_t z52_ui_effective_lang(void) { return 1u; }

static int pool_batch_acquire(void *ctx, uint64_t *out_tok, const void **out_ptr, uint32_t *out_len) {
    z52_ui_mem_t *mem = (z52_ui_mem_t *)ctx;
    z52_ui_batch_handle_t bh = {0u, 0u};
    uint32_t seq = 0u;
    if (z52_ui_mem_batch_acquire_read(mem, &bh, out_ptr, out_len, &seq) != Z52_UI_MEM_OK) return 0;
    *out_tok = (((uint64_t)bh.gen) << 32u) | (uint64_t)bh.slot;
    return 1;
}

static void pool_batch_release(void *ctx, uint64_t tok) {
    z52_ui_mem_t *mem = (z52_ui_mem_t *)ctx;
    z52_ui_batch_handle_t bh = { (uint32_t)(tok & 0xFFFFFFFFu), (uint32_t)(tok >> 32u) };
    (void)z52_ui_mem_batch_release_read(mem, bh);
}

/* ============================================================================
 * 1. Test z52_vg: batch overflow, scissor intersection, error restore, radius
 * ============================================================================ */
static void test_vg_batch_and_executor(void) {
    mock_vg_ctx_t vg;
    z52_vg_ops_t ops;
    init_mock_vg(&vg, &ops);

    /* 1a. Builder overflow must NOT write past buf_cap and MUST report exact needed_bytes */
    uint8_t tiny[sizeof(z52_vg_batch_hdr_t) + 2u * sizeof(z52_vg_cmd_t) + 16u];
    memset(tiny, 0xCC, sizeof(tiny));
    const uint32_t cap = (uint32_t)(sizeof(z52_vg_batch_hdr_t) + 2u * sizeof(z52_vg_cmd_t));
    z52_vg_builder_t b;
    z52_vg_rect_t vp = { 80, 70, 680, 420 };
    assert(z52_vg_builder_begin(&b, tiny, cap, 1u, 1u, 1u, &vp) == Z52_VG_OK);
    assert(z52_vg_builder_fill_rect(&b, 100, 100, 40, 20, 4u, 0xFFFFFFFFu) == Z52_VG_OK);
    assert(z52_vg_builder_stroke_rect(&b, 150, 100, 40, 20, 4u, 2u, 0xFFFFFFFFu) == Z52_VG_OK);
    assert(z52_vg_builder_fill_rect(&b, 200, 100, 40, 20, 4u, 0xFFFFFFFFu) == Z52_VG_ERR_OVERFLOW);
    uint32_t used = 999u, needed = 0u;
    assert(z52_vg_builder_finish(&b, &used, &needed) == Z52_VG_ERR_OVERFLOW);
    assert(needed == (uint32_t)(sizeof(z52_vg_batch_hdr_t) + 3u * sizeof(z52_vg_cmd_t)));
    for (size_t i = cap; i < sizeof(tiny); i++) assert(tiny[i] == 0xCCu);

    /* 1b. Normal execution + scissor intersection (surface ∩ viewport ∩ native_clip) + radius clamping */
    uint8_t buf[1024] __attribute__((aligned(8)));
    assert(z52_vg_builder_begin(&b, buf, sizeof(buf), 2u, 1u, 1u, &vp) == Z52_VG_OK);
    /* Huge radius=50 on 20x10 rect must clamp to 5 (min(20,10)/2) */
    assert(z52_vg_builder_fill_rect(&b, 100, 100, 20, 10, 50u, 0x112233FFu) == Z52_VG_OK);
    assert(z52_vg_builder_stroke_rect(&b, 130, 100, 20, 10, 99u, 2u, 0x445566FFu) == Z52_VG_OK);
    assert(z52_vg_builder_tick(&b, 160, 100, 2, 12, 0xFFFFFFFFu) == Z52_VG_OK);
    assert(z52_vg_builder_arrow(&b, 180, 100, 10, 14, Z52_VG_ARROW_CHEVRON_RIGHT, 0xFFFFFFFFu) == Z52_VG_OK);
    assert(z52_vg_builder_finish(&b, &used, &needed) == Z52_VG_OK);

    z52_vg_rect_t native_clip = { 100, 50, 750, 400 };
    z52_vg_exec_result_t res;
    assert(z52_vg_execute_batch(buf, used, &native_clip, &ops, &res) == Z52_VG_OK);
    assert(res.error == Z52_VG_OK && res.cmds_executed == 4u && res.scissor_restored == 1u);
    assert(vg.scissor_active == 0 && vg.scissor_set_cnt == 1u && vg.scissor_restore_cnt == 1u);
    assert(vg.last_scissor.x0 == 100 && vg.last_scissor.y0 == 70 && vg.last_scissor.x1 == 680 && vg.last_scissor.y1 == 400);
    assert(vg.calls[0].radius == 5 && vg.calls[1].radius == 5);
    assert(vg.finish_cnt == 1u);

    /* 1c. Disjoint clip -> clipped_empty=1, 0 draw calls, 0 scissor changes */
    init_mock_vg(&vg, &ops);
    z52_vg_rect_t disjoint = { 0, 0, 50, 50 };
    assert(z52_vg_execute_batch(buf, used, &disjoint, &ops, &res) == Z52_VG_OK);
    assert(res.clipped_empty == 1u && vg.call_cnt == 0u && vg.scissor_set_cnt == 0u);

    /* 1d. Mid-batch backend error -> latches error, skips remaining cmds, STILL restores scissor! */
    init_mock_vg(&vg, &ops);
    vg.fail_on_call_idx = 1;
    assert(z52_vg_execute_batch(buf, used, &native_clip, &ops, &res) == Z52_VG_ERR_BACKEND);
    assert(res.error == Z52_VG_ERR_BACKEND && res.cmds_executed == 1u);
    assert(res.scissor_restored == 1u && vg.scissor_active == 0 && vg.scissor_restore_cnt == 1u);
    assert(vg.finish_cnt == 0u); /* do not finish after mid-batch failure */

    /* 1e. Malformed batches rejected cleanly */
    assert(z52_vg_execute_batch(NULL, used, NULL, &ops, &res) == Z52_VG_ERR_BAD_BATCH);
    assert(z52_vg_execute_batch(buf, 16u, NULL, &ops, &res) == Z52_VG_ERR_BAD_BATCH);
    buf[0] ^= 0xFFu;
    assert(z52_vg_execute_batch(buf, used, NULL, &ops, &res) == Z52_VG_ERR_BAD_BATCH);

    /* 1f. CPU-side effective scissor bounding-box culling (including STROKE_RECT half-width padding) */
    {
        uint8_t cbuf[1024] __attribute__((aligned(8)));
        z52_vg_rect_t cvp = { 100, 100, 300, 200 };
        assert(z52_vg_builder_begin(&b, cbuf, sizeof(cbuf), 3u, 1u, 1u, &cvp) == Z52_VG_OK);
        /* Culled: completely left/right/above/below eff */
        assert(z52_vg_builder_fill_rect(&b, 50, 120, 50, 20, 0u, 0xFFFFFFFFu) == Z52_VG_OK);   /* x1=100 == eff.x0 -> culled */
        assert(z52_vg_builder_fill_rect(&b, 300, 120, 40, 20, 0u, 0xFFFFFFFFu) == Z52_VG_OK);  /* x0=300 == eff.x1 -> culled */
        assert(z52_vg_builder_tick(&b, 150, 200, 2, 10, 0xFFFFFFFFu) == Z52_VG_OK);            /* y0=200 == eff.y1 -> culled */
        assert(z52_vg_builder_arrow(&b, 150, 80, 10, 20, Z52_VG_ARROW_RIGHT, 0xFFFFFFFFu) == Z52_VG_OK); /* y1=100 == eff.y0 -> culled */
        /* STROKE_RECT with stroke_w=4 -> pad=(4+1)/2=2:
         *   x=78, w=20 => x1=98, x1+pad=100 == eff.x0 -> culled
         *   x=79, w=20 => x1=99, x1+pad=101 >  eff.x0 -> NOT culled (stroke overlaps scissor!) */
        assert(z52_vg_builder_stroke_rect(&b, 78, 120, 20, 20, 0u, 4u, 0xFF0000FFu) == Z52_VG_OK);
        assert(z52_vg_builder_stroke_rect(&b, 79, 120, 20, 20, 0u, 4u, 0x00FF00FFu) == Z52_VG_OK);
        /* Partially overlapping FILL_RECT -> NOT culled */
        assert(z52_vg_builder_fill_rect(&b, 290, 190, 30, 30, 0u, 0x0000FFFFu) == Z52_VG_OK);
        assert(z52_vg_builder_finish(&b, &used, &needed) == Z52_VG_OK);

        init_mock_vg(&vg, &ops);
        assert(z52_vg_execute_batch(cbuf, used, NULL, &ops, &res) == Z52_VG_OK);
        assert(res.error == Z52_VG_OK && res.cmds_executed == 2u && vg.call_cnt == 2u && vg.finish_cnt == 1u);
        assert(vg.calls[0].kind == 2u && vg.calls[0].x == 79 && vg.calls[0].color == 0x00FF00FFu);
        assert(vg.calls[1].kind == 1u && vg.calls[1].x == 290 && vg.calls[1].color == 0x0000FFFFu);

        /* All commands culled -> 0 backend draw calls, 0 finish calls, scissor still cleanly restored */
        assert(z52_vg_builder_begin(&b, cbuf, sizeof(cbuf), 4u, 1u, 1u, &cvp) == Z52_VG_OK);
        assert(z52_vg_builder_fill_rect(&b, 0, 0, 50, 50, 0u, 0xFFFFFFFFu) == Z52_VG_OK);
        assert(z52_vg_builder_stroke_rect(&b, 305, 120, 20, 20, 0u, 4u, 0xFFFFFFFFu) == Z52_VG_OK);
        assert(z52_vg_builder_finish(&b, &used, &needed) == Z52_VG_OK);
        init_mock_vg(&vg, &ops);
        assert(z52_vg_execute_batch(cbuf, used, NULL, &ops, &res) == Z52_VG_OK);
        assert(res.cmds_executed == 0u && vg.call_cnt == 0u && vg.finish_cnt == 0u && res.scissor_restored == 1u);
    }
}

/* ============================================================================
 * 2. Test z52_ui_draw: 3-column layout, browse/edit track invariance, all 6 kinds
 * ============================================================================ */
static uint32_t build_ctrl_batch(
    uint8_t *buf, uint32_t cap, const z52_vg_rect_t *ctrl_rect, const z52_ui_control_t *ctrl,
    mock_vg_ctx_t *vg, z52_vg_ops_t *ops) {
    z52_vg_builder_t b;
    z52_vg_rect_t vp = { 0, 0, 720, 480 };
    assert(z52_vg_builder_begin(&b, buf, cap, 1u, 1u, 1u, &vp) == Z52_VG_OK);
    assert(z52_ui_draw_emit_control(&b, ctrl_rect, ctrl) == Z52_VG_OK);
    uint32_t used = 0u, needed = 0u;
    assert(z52_vg_builder_finish(&b, &used, &needed) == Z52_VG_OK);
    init_mock_vg(vg, ops);
    z52_vg_exec_result_t res;
    assert(z52_vg_execute_batch(buf, used, NULL, ops, &res) == Z52_VG_OK);
    assert(res.error == Z52_VG_OK && res.scissor_restored == 1u);
    return used;
}

static void test_ui_draw_layout_and_six_controls(void) {
    /* 2a. 3-column layout relative to live native row rect (control-kind-aware, non-overlapping, right-aligned) */
    z52_vg_rect_t row = { 90, 76, 682, 134 };
    z52_ui_row_layout_t lay_val, lay_noval, lay_sub, lay_none;
    z52_ui_draw_compute_row_layout(&row, Z52_UI_CTRL_SEGMENTS, 1, &lay_val);
    z52_ui_draw_compute_row_layout(&row, Z52_UI_CTRL_TOGGLE,   0, &lay_noval);
    z52_ui_draw_compute_row_layout(&row, Z52_UI_CTRL_SUBPAGE,  1, &lay_sub);
    z52_ui_draw_compute_row_layout(&row, Z52_UI_CTRL_NONE,     1, &lay_none);

    assert(lay_val.label_max_x < lay_val.val_rect.x0);
    assert(lay_val.val_rect.x1 <= lay_val.ctrl_rect.x0);
    assert(lay_val.ctrl_rect.x1 <= row.x1);
    assert(lay_noval.val_rect.x0 == lay_noval.val_rect.x1);
    assert(lay_noval.label_max_x > lay_val.label_max_x);
    assert(lay_noval.label_max_x < lay_noval.ctrl_rect.x0);
    /* SUBPAGE reserves compact '>' column so value sits snugly beside '>' (NOT 130px away!) */
    assert(lay_sub.val_rect.x1 > lay_val.val_rect.x1 + 80);
    assert(lay_sub.ctrl_rect.x1 == lay_val.ctrl_rect.x1); /* Same right edge alignment */
    assert(lay_sub.ctrl_rect.x0 - lay_sub.val_rect.x1 <= 12);
    /* NONE reserves zero control column so right value aligns cleanly to row right margin */
    assert(z52_vg_rect_is_empty(&lay_none.ctrl_rect));
    assert(lay_none.val_rect.x1 == lay_val.ctrl_rect.x1);

    uint8_t buf[2048] __attribute__((aligned(8)));
    mock_vg_ctx_t vg_browse, vg_edit, vg_focus, vg_dis;
    z52_vg_ops_t ops;

    /* 2b. SEGMENTS: browse vs edit share IDENTICAL segment coordinates (arrows sit in reserved flanking slots!) */
    z52_ui_control_t c_seg_b = { .kind = Z52_UI_CTRL_SEGMENTS, .flags = 0u, .count = 4u, .value = 2, .min_val = 0, .max_val = 4 };
    z52_ui_control_t c_seg_e = c_seg_b;
    c_seg_e.flags = Z52_UI_CTRL_F_EDITING | Z52_UI_CTRL_F_FOCUSED;
    build_ctrl_batch(buf, sizeof(buf), &lay_val.ctrl_rect, &c_seg_b, &vg_browse, &ops);
    build_ctrl_batch(buf, sizeof(buf), &lay_val.ctrl_rect, &c_seg_e, &vg_edit, &ops);
    assert(vg_browse.call_cnt == 6u); /* 2 lit fills + 2 unlit (fill+stroke) = 6 */
    assert(vg_edit.call_cnt > vg_browse.call_cnt); /* 6 segment calls + left/right arrows */
    for (uint32_t i = 0u; i < vg_browse.call_cnt; i++) {
        assert(vg_browse.calls[i].x == vg_edit.calls[i].x);
        assert(vg_browse.calls[i].y == vg_edit.calls[i].y);
        assert(vg_browse.calls[i].w == vg_edit.calls[i].w);
        assert(vg_browse.calls[i].h == vg_edit.calls[i].h);
    }

    /* Endpoint AT_MIN dims left arrow compared to non-AT_MIN */
    z52_ui_control_t c_seg_min = c_seg_e;
    c_seg_min.flags |= Z52_UI_CTRL_F_AT_MIN;
    mock_vg_ctx_t vg_min;
    build_ctrl_batch(buf, sizeof(buf), &lay_val.ctrl_rect, &c_seg_min, &vg_min, &ops);
    assert(vg_min.calls[6].color != vg_edit.calls[6].color); /* first arrow column is left arrow */

    /* 2c. RADIO: exclusive active cell + edit arrows + focus contrast */
    z52_ui_control_t c_rad = { .kind = Z52_UI_CTRL_RADIO, .flags = 0u, .count = 3u, .value = 1, .min_val = 0, .max_val = 2 };
    z52_ui_control_t c_rad_f = c_rad;
    c_rad_f.flags = Z52_UI_CTRL_F_FOCUSED;
    build_ctrl_batch(buf, sizeof(buf), &lay_val.ctrl_rect, &c_rad, &vg_browse, &ops);
    build_ctrl_batch(buf, sizeof(buf), &lay_val.ctrl_rect, &c_rad_f, &vg_focus, &ops);
    assert(vg_browse.call_cnt == 6u);
    assert(vg_browse.calls[2].color != vg_focus.calls[2].color); /* active cell contrasts against yellow focus bar */

    /* 2d. SLIDER: min => 0 fill, mid => partial fill, max => full fill; identical track in browse vs edit */
    z52_ui_control_t c_sl_min = { .kind = Z52_UI_CTRL_SLIDER, .flags = 0u, .count = 0u, .value = 0, .min_val = 0, .max_val = 100 };
    z52_ui_control_t c_sl_mid = { .kind = Z52_UI_CTRL_SLIDER, .flags = 0u, .count = 0u, .value = 50, .min_val = 0, .max_val = 100 };
    z52_ui_control_t c_sl_ed  = { .kind = Z52_UI_CTRL_SLIDER, .flags = Z52_UI_CTRL_F_EDITING, .count = 0u, .value = 50, .min_val = 0, .max_val = 100 };
    build_ctrl_batch(buf, sizeof(buf), &lay_val.ctrl_rect, &c_sl_min, &vg_browse, &ops);
    build_ctrl_batch(buf, sizeof(buf), &lay_val.ctrl_rect, &c_sl_mid, &vg_focus, &ops);
    build_ctrl_batch(buf, sizeof(buf), &lay_val.ctrl_rect, &c_sl_ed,  &vg_edit,  &ops);
    assert(vg_browse.call_cnt == 4u); /* track(fill+stroke) + thumb(fill+stroke), 0 fill at min */
    assert(vg_focus.call_cnt  == 5u); /* track(2) + fill(1) + thumb(2) */
    assert(vg_focus.calls[0].x == vg_edit.calls[0].x && vg_focus.calls[0].w == vg_edit.calls[0].w);

    /* 2e. BIDIR: val==0 has NO fill rect; val<0 fills left of center; val>0 fills right of center */
    z52_ui_control_t c_bi_0 = { .kind = Z52_UI_CTRL_BIDIR, .flags = 0u, .value = 0, .min_val = -10, .max_val = 10 };
    z52_ui_control_t c_bi_n = { .kind = Z52_UI_CTRL_BIDIR, .flags = 0u, .value = -6, .min_val = -10, .max_val = 10 };
    z52_ui_control_t c_bi_p = { .kind = Z52_UI_CTRL_BIDIR, .flags = 0u, .value = +6, .min_val = -10, .max_val = 10 };
    mock_vg_ctx_t vg0, vgn, vgp;
    build_ctrl_batch(buf, sizeof(buf), &lay_val.ctrl_rect, &c_bi_0, &vg0, &ops);
    build_ctrl_batch(buf, sizeof(buf), &lay_val.ctrl_rect, &c_bi_n, &vgn, &ops);
    build_ctrl_batch(buf, sizeof(buf), &lay_val.ctrl_rect, &c_bi_p, &vgp, &ops);
    assert(vg0.call_cnt == 5u); /* track(2) + center tick(1) + thumb(2), 0 fill! */
    assert(vgn.call_cnt == 6u && vgp.call_cnt == 6u);
    int32_t center_x = vgn.calls[0].x + vgn.calls[0].w / 2;
    assert(vgn.calls[2].x < center_x);  /* negative fill starts left of center */
    assert(vgp.calls[2].x >= center_x - 1); /* positive fill starts at center */

    /* 2f. TOGGLE: OFF knob on left vs ON knob on right; DISABLED dims colors */
    z52_ui_control_t c_tog_off = { .kind = Z52_UI_CTRL_TOGGLE, .flags = 0u, .count = 2u, .value = 0 };
    z52_ui_control_t c_tog_on  = { .kind = Z52_UI_CTRL_TOGGLE, .flags = 0u, .count = 2u, .value = 1 };
    z52_ui_control_t c_tog_dis = { .kind = Z52_UI_CTRL_TOGGLE, .flags = Z52_UI_CTRL_F_DISABLED, .count = 2u, .value = 1 };
    build_ctrl_batch(buf, sizeof(buf), &lay_noval.ctrl_rect, &c_tog_off, &vg_browse, &ops);
    build_ctrl_batch(buf, sizeof(buf), &lay_noval.ctrl_rect, &c_tog_on,  &vg_focus,  &ops);
    build_ctrl_batch(buf, sizeof(buf), &lay_noval.ctrl_rect, &c_tog_dis, &vg_dis,    &ops);
    /* Last call is knob fill: ON knob must sit strictly to the right of OFF knob */
    assert(vg_focus.calls[vg_focus.call_cnt - 1u].x > vg_browse.calls[vg_browse.call_cnt - 1u].x);
    assert(vg_dis.calls[0].color != vg_focus.calls[0].color);

    /* 2g. SUBPAGE: crisp right chevron built purely from fill_rect inside compact ctrl_rect (0 stroke calls) */
    z52_ui_control_t c_sub = { .kind = Z52_UI_CTRL_SUBPAGE, .flags = 0u };
    build_ctrl_batch(buf, sizeof(buf), &lay_sub.ctrl_rect, &c_sub, &vg_browse, &ops);
    assert(vg_browse.call_cnt >= 4u);
    for (uint32_t i = 0u; i < vg_browse.call_cnt; i++) assert(vg_browse.calls[i].kind == 1u);
}

/* ============================================================================
 * 3. Test z52_gui_object: Fenestra lifecycle, guards, fault latch, quarantine
 * ============================================================================ */
typedef struct reent_probe {
    z52_gui_mount_t *m;
    z52_gui_handle_t h;
    void            *native_obj;
    int              reent_rc;
    int              busy_remove_rc;
} reent_probe_t;

static void mid_draw_reentrancy_and_busy_probe(void *arg) {
    reent_probe_t *p = (reent_probe_t *)arg;
    /* Nested draw callback MUST be blocked by in_flight_draw guard */
    p->reent_rc = (int)z52_gui_obj_dispatch_draw(p->native_obj, NULL, NULL);
    /* remove_and_reclaim while draw is in flight MUST return Z52_GUI_ERR_BUSY */
    p->busy_remove_rc = z52_gui_obj_remove_and_reclaim(p->m, p->h, 1);
}

static void publish_simple_batch(z52_ui_mem_t *mem, uint32_t seq, uint32_t mount_gen) {
    z52_ui_batch_handle_t bh = {0u, 0u};
    void *buf = NULL;
    uint32_t cap = 0u;
    assert(z52_ui_mem_batch_begin_write(mem, &bh, &buf, &cap) == Z52_UI_MEM_OK);
    z52_vg_builder_t b;
    z52_vg_rect_t vp = { 80, 70, 680, 420 };
    assert(z52_vg_builder_begin(&b, buf, cap, seq, mount_gen, 1u, &vp) == Z52_VG_OK);
    assert(z52_vg_builder_fill_rect(&b, 100, 100, 40, 20, 4u, 0xFFFFFFFFu) == Z52_VG_OK);
    assert(z52_vg_builder_fill_rect(&b, 160, 100, 40, 20, 4u, 0xFFE030FFu) == Z52_VG_OK);
    uint32_t used = 0u, needed = 0u;
    assert(z52_vg_builder_finish(&b, &used, &needed) == Z52_VG_OK);
    assert(z52_ui_mem_batch_publish(mem, bh, used, seq) == Z52_UI_MEM_OK);
}

static void test_gui_object_fenestra_lifecycle(void) {
    z52_ui_mem_t mem;
    z52_ui_mem_init(&mem, g_pool_buf, 32768u, 16384u, 16384u);

    mock_vg_ctx_t vg;
    z52_vg_ops_t vg_ops;
    mock_container_t mc;
    z52_gui_container_ops_t cops;
    z52_gui_batch_consumer_t consumer = { &mem, pool_batch_acquire, pool_batch_release };

    z52_gui_mount_t m;
    memset(&m, 0, sizeof(m));
    z52_gui_mount_init(&m);
    z52_vg_rect_t bounds = { 80, 70, 680, 420 };
    uint32_t obj_min = z52_gui_obj_min_storage_bytes();
    assert(obj_min >= 0xD0u);

    int fake_win = 1, fake_cont = 2;

    /* 3a. Normal 50x mount -> publish -> draw -> revoke -> remove_and_reclaim cycle:
     *     Every pool partition returns to exact baseline 0 with flat peak! */
    init_mock_vg(&vg, &vg_ops);
    init_mock_container(&mc, &cops);
    uint32_t prev_gen = 0u;
    for (uint32_t iter = 0u; iter < 50u; iter++) {
        z52_ui_obj_handle_t obj_h = {0u, 0u};
        void *obj_mem = NULL;
        uint32_t obj_sz = 0u;
        assert(z52_ui_mem_obj_acquire(&mem, &obj_h, &obj_mem, &obj_sz) == Z52_UI_MEM_OK);
        assert(obj_h.gen != 0u && obj_mem != NULL && obj_sz >= obj_min);

        z52_gui_handle_t gh = {0};
        assert(z52_gui_obj_prepare(&m, &fake_win, &fake_cont, 100u, obj_mem, obj_sz, &bounds, &consumer, &cops, &vg_ops, &gh) == Z52_GUI_OK);
        assert(gh.mount_gen > prev_gen);
        prev_gen = gh.mount_gen;
        /* Prepare keeps draw disabled until mount */
        assert(z52_gui_obj_dispatch_draw(obj_mem, NULL, NULL) == 0u);

        assert(z52_gui_obj_mount(&m, gh) == Z52_GUI_OK);
        assert(mc.count == 1u);
        /* Second mount on already-mounted handle MUST be rejected */
        assert(z52_gui_obj_mount(&m, gh) == Z52_GUI_ERR_STATE);
        /* Stale handle MUST be rejected */
        z52_gui_handle_t stale = { gh.mount_gen - 1u };
        assert(z52_gui_obj_notify_batch(&m, stale, &bounds) == Z52_GUI_ERR_STALE);

        publish_simple_batch(&mem, iter + 1u, gh.mount_gen);
        assert(z52_gui_obj_notify_batch(&m, gh, &bounds) == Z52_GUI_OK);

        /* On iteration 0, also test reentrancy + busy-remove guards mid-draw */
        reent_probe_t probe = { &m, gh, obj_mem, -99, -99 };
        if (iter == 0u) {
            vg.mid_draw_hook = mid_draw_reentrancy_and_busy_probe;
            vg.mid_draw_arg = &probe;
        }
        uint32_t before_calls = vg.call_cnt;
        assert(z52_gui_obj_dispatch_draw(obj_mem, NULL, NULL) == 1u);
        assert(vg.call_cnt == before_calls + 2u);
        {
            z52_ui_mem_stats_t ms_mid;
            z52_ui_mem_get_stats(&mem, &ms_mid);
            assert(ms_mid.batch_active_readers == 0u);
        }
        if (iter == 0u) {
            assert(probe.reent_rc == 0);
            assert(probe.busy_remove_rc == Z52_GUI_ERR_BUSY);
            assert(mc.count == 1u);
        }

        /* Idempotent revoke blocks subsequent draws immediately */
        assert(z52_gui_obj_revoke(&m, gh) == Z52_GUI_OK);
        assert(z52_gui_obj_revoke(&m, gh) == Z52_GUI_OK);
        before_calls = vg.call_cnt;
        assert(z52_gui_obj_dispatch_draw(obj_mem, NULL, NULL) == 0u);
        assert(vg.call_cnt == before_calls);

        /* Confirmed remove -> calls ops->mark_dirty on valid container, then retire + release obj_block */
        uint32_t dirty_before = mc.dirty_cnt;
        assert(z52_gui_obj_remove_and_reclaim(&m, gh, 1) == Z52_GUI_OK);
        assert(mc.count == 0u && mc.dirty_cnt == dirty_before + 1u);
        assert(z52_ui_mem_obj_retire(&mem, obj_h) == Z52_UI_MEM_OK);
        assert(z52_ui_mem_obj_release(&mem, obj_h) == Z52_UI_MEM_OK);
        assert(z52_ui_mem_batch_unpublish(&mem) == Z52_UI_MEM_OK);

        z52_ui_mem_stats_t ms;
        z52_ui_mem_get_stats(&mem, &ms);
        assert(ms.obj_mounted == 0u && ms.obj_retiring == 0u && ms.obj_quarantined == 0u && ms.batch_active_readers == 0u);
        assert(ms.obj_fail_count == 0u && ms.batch_overflow_count == 0u);
    }

    z52_gui_stats_t gs;
    z52_gui_obj_get_stats(&m, &gs);
    assert(gs.state == Z52_GUI_ST_UNMOUNTED && gs.draw_count == 50u && gs.draw_error_count == 0u);
    assert(gs.mount_count == 50u && gs.remove_count == 50u && gs.quarantine_count == 0u);

    /* 3b. Mid-draw VG fault -> latches fault, restores scissor, releases batch ref, skips further draws */
    init_mock_vg(&vg, &vg_ops);
    init_mock_container(&mc, &cops);
    memset(&m, 0, sizeof(m));
    z52_gui_mount_init(&m);
    z52_ui_obj_handle_t h_fault = {0u, 0u};
    void *p_fault = NULL;
    uint32_t sz_fault = 0u;
    assert(z52_ui_mem_obj_acquire(&mem, &h_fault, &p_fault, &sz_fault) == Z52_UI_MEM_OK);
    z52_gui_handle_t gh_fault = {0};
    assert(z52_gui_obj_prepare(&m, &fake_win, &fake_cont, 101u, p_fault, sz_fault, &bounds, &consumer, &cops, &vg_ops, &gh_fault) == Z52_GUI_OK);
    assert(z52_gui_obj_mount(&m, gh_fault) == Z52_GUI_OK);
    publish_simple_batch(&mem, 1u, gh_fault.mount_gen);
    vg.fail_on_call_idx = 0;
    z52_gui_obj_dispatch_draw(p_fault, NULL, NULL);
    z52_gui_obj_get_stats(&m, &gs);
    {
        z52_ui_mem_stats_t ms_f;
        z52_ui_mem_get_stats(&mem, &ms_f);
        assert(gs.fault_latched == 1u && gs.draw_error_count == 1u && vg.scissor_active == 0 && ms_f.batch_active_readers == 0u);
    }
    /* Second draw must be a no-op (fault latched) */
    vg.fail_on_call_idx = -1;
    uint32_t sc_before = vg.scissor_set_cnt;
    z52_gui_obj_dispatch_draw(p_fault, NULL, NULL);
    assert(vg.scissor_set_cnt == sc_before);
    assert(z52_gui_obj_revoke(&m, gh_fault) == Z52_GUI_OK);
    assert(z52_gui_obj_remove_and_reclaim(&m, gh_fault, 1) == Z52_GUI_OK);
    assert(z52_ui_mem_obj_retire(&mem, h_fault) == Z52_UI_MEM_OK);
    assert(z52_ui_mem_obj_release(&mem, h_fault) == Z52_UI_MEM_OK);

    /* 3c. Mount insert failure (unexposed) -> direct reclaim; mount failure (exposed!) -> quarantine! */
    init_mock_container(&mc, &cops);
    memset(&m, 0, sizeof(m));
    z52_gui_mount_init(&m);
    mc.fail_add = 1;
    z52_ui_obj_handle_t h_mf1 = {0u, 0u};
    void *p_mf1 = NULL;
    uint32_t sz_mf1 = 0u;
    assert(z52_ui_mem_obj_acquire(&mem, &h_mf1, &p_mf1, &sz_mf1) == Z52_UI_MEM_OK);
    z52_gui_handle_t gh_mf1 = {0};
    assert(z52_gui_obj_prepare(&m, &fake_win, &fake_cont, 102u, p_mf1, sz_mf1, &bounds, &consumer, &cops, &vg_ops, &gh_mf1) == Z52_GUI_OK);
    assert(z52_gui_obj_mount(&m, gh_mf1) == Z52_GUI_ERR_INSERT_FAIL);
    z52_gui_obj_get_stats(&m, &gs);
    assert(gs.state == Z52_GUI_ST_UNMOUNTED && gs.quarantine_count == 0u);
    assert(z52_ui_mem_obj_retire(&mem, h_mf1) == Z52_UI_MEM_OK);
    assert(z52_ui_mem_obj_release(&mem, h_mf1) == Z52_UI_MEM_OK);

    /* 3c-2. Mount insert fails AFTER exposing item:
     *       (i) recoverable remove with target_valid=1 removes, marks container dirty, keeps mount==remove==0!
     *       (ii) stuck remove -> REVOKED then QUARANTINED! */
    init_mock_container(&mc, &cops);
    memset(&m, 0, sizeof(m));
    z52_gui_mount_init(&m);
    mc.fail_add_but_exposed = 1;
    z52_ui_obj_handle_t h_mf2a = {0u, 0u};
    void *p_mf2a = NULL;
    uint32_t sz_mf2a = 0u;
    assert(z52_ui_mem_obj_acquire(&mem, &h_mf2a, &p_mf2a, &sz_mf2a) == Z52_UI_MEM_OK);
    z52_gui_handle_t gh_mf2a = {0};
    assert(z52_gui_obj_prepare(&m, &fake_win, &fake_cont, 102u, p_mf2a, sz_mf2a, &bounds, &consumer, &cops, &vg_ops, &gh_mf2a) == Z52_GUI_OK);
    assert(z52_gui_obj_mount(&m, gh_mf2a) == Z52_GUI_ERR_INSERT_FAIL);
    z52_gui_obj_get_stats(&m, &gs);
    assert(gs.state == Z52_GUI_ST_REVOKED);
    assert(z52_gui_obj_remove_and_reclaim(&m, gh_mf2a, 1) == Z52_GUI_OK);
    assert(mc.count == 0u && mc.dirty_cnt == 1u);
    z52_gui_obj_get_stats(&m, &gs);
    assert(gs.state == Z52_GUI_ST_UNMOUNTED && gs.mount_count == 0u && gs.remove_count == 0u && gs.quarantine_count == 0u);
    assert(z52_ui_mem_obj_retire(&mem, h_mf2a) == Z52_UI_MEM_OK);
    assert(z52_ui_mem_obj_release(&mem, h_mf2a) == Z52_UI_MEM_OK);

    init_mock_container(&mc, &cops);
    memset(&m, 0, sizeof(m));
    z52_gui_mount_init(&m);
    mc.fail_add_but_exposed = 1;
    mc.fail_remove_stuck = 1;
    z52_ui_obj_handle_t h_mf2 = {0u, 0u};
    void *p_mf2 = NULL;
    uint32_t sz_mf2 = 0u;
    assert(z52_ui_mem_obj_acquire(&mem, &h_mf2, &p_mf2, &sz_mf2) == Z52_UI_MEM_OK);
    z52_gui_handle_t gh_mf2 = {0};
    assert(z52_gui_obj_prepare(&m, &fake_win, &fake_cont, 102u, p_mf2, sz_mf2, &bounds, &consumer, &cops, &vg_ops, &gh_mf2) == Z52_GUI_OK);
    assert(z52_gui_obj_mount(&m, gh_mf2) == Z52_GUI_ERR_INSERT_FAIL);
    z52_gui_obj_get_stats(&m, &gs);
    assert(gs.state == Z52_GUI_ST_REVOKED);
    assert(z52_gui_obj_remove_and_reclaim(&m, gh_mf2, 1) == Z52_GUI_ERR_QUARANTINED);
    z52_gui_obj_get_stats(&m, &gs);
    assert(gs.state == Z52_GUI_ST_QUARANTINED && gs.quarantine_count == 1u);
    assert(z52_ui_mem_obj_retire(&mem, h_mf2) == Z52_UI_MEM_OK);
    assert(z52_ui_mem_obj_release(&mem, h_mf2) == Z52_UI_MEM_OK);

    /* 3c-2b. Prepare -> Revoke (never mounted!) -> Remove(target_valid=0) must NOT quarantine or touch container! */
    init_mock_container(&mc, &cops);
    memset(&m, 0, sizeof(m));
    z52_gui_mount_init(&m);
    z52_ui_obj_handle_t h_unexp = {0u, 0u};
    void *p_unexp = NULL;
    uint32_t sz_unexp = 0u;
    assert(z52_ui_mem_obj_acquire(&mem, &h_unexp, &p_unexp, &sz_unexp) == Z52_UI_MEM_OK);
    z52_gui_handle_t gh_unexp = {0};
    assert(z52_gui_obj_prepare(&m, &fake_win, &fake_cont, 102u, p_unexp, sz_unexp, &bounds, &consumer, &cops, &vg_ops, &gh_unexp) == Z52_GUI_OK);
    assert(z52_gui_obj_revoke(&m, gh_unexp) == Z52_GUI_OK);
    assert(z52_gui_obj_remove_and_reclaim(&m, gh_unexp, 0) == Z52_GUI_OK);
    z52_gui_obj_get_stats(&m, &gs);
    assert(gs.state == Z52_GUI_ST_UNMOUNTED && gs.mount_count == 0u && gs.remove_count == 0u && gs.quarantine_count == 0u);
    assert(mc.dirty_cnt == 0u);
    assert(z52_ui_mem_obj_retire(&mem, h_unexp) == Z52_UI_MEM_OK);
    assert(z52_ui_mem_obj_release(&mem, h_unexp) == Z52_UI_MEM_OK);

    /* 3c-3. Pre-existing duplicate object in container -> Z52_GUI_ERR_DUPLICATE */
    init_mock_container(&mc, &cops);
    memset(&m, 0, sizeof(m));
    z52_gui_mount_init(&m);
    z52_ui_obj_handle_t h_dup = {0u, 0u};
    void *p_dup = NULL;
    uint32_t sz_dup = 0u;
    assert(z52_ui_mem_obj_acquire(&mem, &h_dup, &p_dup, &sz_dup) == Z52_UI_MEM_OK);
    mc.items[mc.count++] = p_dup;
    z52_gui_handle_t gh_dup = {0};
    assert(z52_gui_obj_prepare(&m, &fake_win, &fake_cont, 102u, p_dup, sz_dup, &bounds, &consumer, &cops, &vg_ops, &gh_dup) == Z52_GUI_OK);
    assert(z52_gui_obj_mount(&m, gh_dup) == Z52_GUI_ERR_DUPLICATE);
    assert(z52_ui_mem_obj_retire(&mem, h_dup) == Z52_UI_MEM_OK);
    assert(z52_ui_mem_obj_release(&mem, h_dup) == Z52_UI_MEM_OK);

    /* 3d. Unconfirmed remove (container still contains object!) -> QUARANTINED; block cannot be reallocated! */
    init_mock_container(&mc, &cops);
    memset(&m, 0, sizeof(m));
    z52_gui_mount_init(&m);
    mc.fail_remove_stuck = 1;
    z52_ui_obj_handle_t h_q = {0u, 0u};
    void *p_q = NULL;
    uint32_t sz_q = 0u;
    assert(z52_ui_mem_obj_acquire(&mem, &h_q, &p_q, &sz_q) == Z52_UI_MEM_OK);
    z52_gui_handle_t gh_q = {0};
    assert(z52_gui_obj_prepare(&m, &fake_win, &fake_cont, 103u, p_q, sz_q, &bounds, &consumer, &cops, &vg_ops, &gh_q) == Z52_GUI_OK);
    assert(z52_gui_obj_mount(&m, gh_q) == Z52_GUI_OK);
    assert(z52_gui_obj_revoke(&m, gh_q) == Z52_GUI_OK);
    assert(z52_gui_obj_remove_and_reclaim(&m, gh_q, 1) == Z52_GUI_ERR_QUARANTINED);
    assert(z52_ui_mem_obj_quarantine(&mem, h_q) == Z52_UI_MEM_OK);
    z52_gui_obj_get_stats(&m, &gs);
    assert(gs.state == Z52_GUI_ST_QUARANTINED && gs.quarantine_count == 1u);
    /* Trying to prepare again while quarantined MUST fail with Z52_GUI_ERR_QUARANTINED */
    z52_ui_obj_handle_t h_q2 = {0u, 0u};
    void *p_q2 = NULL;
    uint32_t sz_q2 = 0u;
    assert(z52_ui_mem_obj_acquire(&mem, &h_q2, &p_q2, &sz_q2) == Z52_UI_MEM_OK);
    assert(h_q2.gen != 0u && p_q2 != p_q); /* quarantined block NOT reused! */
    z52_gui_handle_t gh_q2 = {0};
    assert(z52_gui_obj_prepare(&m, &fake_win, &fake_cont, 104u, p_q2, sz_q2, &bounds, &consumer, &cops, &vg_ops, &gh_q2) == Z52_GUI_ERR_QUARANTINED);
    assert(z52_ui_mem_obj_retire(&mem, h_q2) == Z52_UI_MEM_OK);
    assert(z52_ui_mem_obj_release(&mem, h_q2) == Z52_UI_MEM_OK);
    z52_ui_mem_stats_t ms;
    z52_ui_mem_get_stats(&mem, &ms);
    assert(ms.obj_quarantined == 1u && ms.obj_mounted == 0u);
}

int main(void) {
    test_vg_batch_and_executor();
    test_ui_draw_layout_and_six_controls();
    test_gui_object_fenestra_lifecycle();
    printf("UI_V4_GRAPHICS_C4_ALL_OK\n");
    return 0;
}
"""
        with tempfile.TemporaryDirectory() as td:
            td_p = Path(td)
            # Minimal host stubs for fw_api.h (uses real firmware/z52_c120/fw_platform_backend.h)
            (td_p / "fw_api.h").write_text(
                "#ifndef FW_API_H\n#define FW_API_H\n#include <stdint.h>\n"
                "typedef struct fw_vg_fill_req { int32_t x,y,w,h; uint32_t color; int32_t r,a,b; } fw_vg_fill_req_t;\n"
                "static inline int fw_vg_set_scissor_tl(const int16_t *r) { (void)r; return 0; }\n"
                "static inline int fw_vg_fill_rect_tl(const fw_vg_fill_req_t *q) { (void)q; return 0; }\n"
                "static inline int fw_vg_stroke_rect_tl(int32_t x,int32_t y,int32_t w,int32_t h,uint32_t c,int32_t sw,int32_t r) { (void)x;(void)y;(void)w;(void)h;(void)c;(void)sw;(void)r; return 0; }\n"
                "static inline void fw_vg_finish(void) {}\n"
                "static inline int fw_gui_container_add(void *c, void *o) { (void)c;(void)o; return 0; }\n"
                "static inline int fw_gui_container_remove(void *c, void *o) { (void)c;(void)o; return 0; }\n"
                "static inline void *fw_gui_container_find_node(void *c, void *o) { (void)c;(void)o; return 0; }\n"
                "static inline void fw_gui_container_mark_dirty(void *c) { (void)c; }\n"
                "#endif\n",
                encoding="utf-8",
            )
            (td_p / "z52_mem.h").write_text(
                "#ifndef Z52_MEM_H\n#define Z52_MEM_H\n#include <stddef.h>\n#include <stdint.h>\n"
                "static inline void z52_mem_wmb(void) { __atomic_thread_fence(__ATOMIC_RELEASE); }\n"
                "static inline void z52_mem_zero(void *d, size_t n) { uint8_t *p = (uint8_t *)d; for (size_t i = 0; i < n; i++) p[i] = 0u; }\n"
                "#endif\n",
                encoding="utf-8",
            )
            src = td_p / "test_c4_graphics.c"
            src.write_text(harness, encoding="utf-8")
            run = compile_and_run_host_c(
                self,
                [
                    ROOT / "runtime" / "drivers" / "z52_vg.c",
                    ROOT / "runtime" / "drivers" / "z52_gui_object.c",
                    ROOT / "runtime" / "ui" / "z52_ui_draw.c",
                    ROOT / "runtime" / "ui" / "z52_ui_memory.c",
                    src,
                ],
                include_dirs=[
                    td_p,
                    ROOT / "firmware" / "z52_c120",
                    ROOT / "runtime" / "drivers",
                    ROOT / "runtime" / "ui",
                    ROOT / "runtime" / "services",
                ],
                extra_flags=("-std=c11", "-Wall", "-Wextra", "-Werror", "-DZ52_I18N_HOST_TEST"),
                work_dir=td_p,
                include_runtime=False,
                include_fw=False,
                compiler=cc,
                exe_name="test_c4_graphics",
            )
            self.assertIn("UI_V4_GRAPHICS_C4_ALL_OK", run.stdout)

    @unittest.skipUnless(shutil.which("clang"), "clang required")
    def test_aarch64_pure_ro_for_vg_gui_object_and_ui_draw(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            gen_dir = prepare_target_gen_dir(Path(td) / "gen")
            undef_map = assert_aarch64_pure_ro(
                self,
                [
                    ROOT / "runtime" / "drivers" / "z52_vg.c",
                    ROOT / "runtime" / "drivers" / "z52_gui_object.c",
                    ROOT / "runtime" / "ui" / "z52_ui_draw.c",
                ],
                include_dirs=[
                    gen_dir,
                    ROOT / "firmware" / "z52_c120",
                    ROOT / "runtime" / "core",
                    ROOT / "runtime" / "services",
                    ROOT / "runtime" / "drivers",
                    ROOT / "runtime" / "ui",
                ],
                extra_flags=["-fno-builtin", "-fno-pie"],
            )
            # Zero libc / libm / UI reverse dependencies in drivers
            for sym in undef_map["z52_vg.c"]:
                self.assertTrue(sym.startswith("fw_vg_"), f"Unexpected undef in z52_vg.c: {sym}")
            # Default backend uses single-query cached surface height + bottom-left IPC wrappers
            vg_syms = set(undef_map["z52_vg.c"])
            self.assertEqual(
                vg_syms,
                {
                    "fw_vg_get_surface_info",
                    "fw_vg_set_scissor_bl",
                    "fw_vg_fill_rect_bl",
                    "fw_vg_stroke_rect_bl",
                    "fw_vg_finish",
                },
            )
            for sym in undef_map["z52_gui_object.c"]:
                self.assertTrue(
                    sym.startswith("fw_gui_container_") or sym.startswith("z52_vg_"),
                    f"Unexpected undef in z52_gui_object.c: {sym}",
                )
            for sym in undef_map["z52_ui_draw.c"]:
                self.assertTrue(sym.startswith("z52_vg_"), f"Unexpected undef in z52_ui_draw.c: {sym}")

    @unittest.skipUnless(shutil.which("clang"), "clang required")
    def test_menu_kit_vg_to_nested_list_marks_overlay_and_container_dirty(self) -> None:
        """P1-2 regression: pushing a nested ListWidget (get_row_control==NULL, format_row_value!=NULL)
        on top of a VG Panel MUST unpublish the batch AND mark both native_obj and list container dirty."""
        src = (ROOT / "runtime" / "ui" / "z52_menu_kit.c").read_text(encoding="utf-8")
        # Extract mark_list_container_dirty + dynamic px helpers + sync_leaf_layout_and_vg
        h_start = src.index("static void mark_list_container_dirty")
        h_end = src.index("/* ---- Native GUI Overlay Object")
        s_start = src.index("static uint32_t menu_glyph_px(")
        s_end = src.index("#else\n\nstatic inline void teardown_gui_overlay")
        snippet = src[h_start:h_end] + "\n" + src[s_start:s_end]

        harness = r"""
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "z52_ui_memory.h"
#include "z52_view_stack.h"
#include "z52_widgets.h"
#include "z52_vg.h"
#include "z52_gui_object.h"
#include "z52_ui_draw.h"

#define Z52_SUB_DOMAIN_COUNT 4u
#define FW_MENU_VALUE_WIDGET 0x4B19u
#define FW_WIDGET_ALIGN_RIGHT 2u

static uint8_t g_pool_buf[65536] __attribute__((aligned(64)));
uint8_t g_ui_ram_buf[0x4000] __attribute__((aligned(16)));
static int g_fake_win = 1, g_fake_cont = 2, g_fake_native_obj = 3, g_fake_row_w = 4, g_fake_val_w = 5;

static uint32_t g_obj_dirty_calls = 0u;
static uint32_t g_row_dirty_calls = 0u;
static uint32_t g_cont_dirty_calls = 0u;
static uint32_t g_val_show_calls = 0u;
static char g_last_val_txt[64];
static int16_t g_last_val_rect[4];

uint32_t z52_ui_effective_lang(void) { return FW_LANG_EN; }
static z52_gui_mount_t *z52_ui_gui_mount(void) { return (z52_gui_mount_t *)(void *)z52_ui_ram()->gui_mount_storage; }

typedef struct {
    uint32_t sub_domain;
    uint32_t opt_item_base;
    uint32_t capacity;
    uint16_t val_slot_base;
    uint16_t val_slot_count;
} z52_menu_entry_t;

static const uint32_t k_sub_page_id[Z52_SUB_DOMAIN_COUNT] = { 0x0BCu, 0x114u, 0x23Fu, 0x2D7u };
static void *fw_be_win_list_container(void *w) { (void)w; return &g_fake_cont; }
int fw_gui_container_mark_dirty(void *c, uint32_t f) { (void)c; (void)f; g_cont_dirty_calls++; return 0; }
static void fw_be_gui_obj_mark_dirty(void *o, uint32_t f) {
    (void)f;
    if (o == &g_fake_native_obj) g_obj_dirty_calls++;
    else if (o == &g_fake_row_w || o == &g_fake_val_w) g_row_dirty_calls++;
}
static void teardown_gui_overlay(int tv) { (void)tv; }
static int ensure_gui_overlay_mounted(void *w, uint32_t pid) { (void)w; (void)pid; return 1; }
static void *fw_widget_find(uint32_t id, void *list) { (void)id; (void)list; return &g_fake_row_w; }
static void *fw_row_value(void *w, uint32_t id, uint32_t wid) { (void)w; (void)id; (void)wid; return &g_fake_val_w; }
static void fw_be_widget_get_rect(void *w, int16_t r[4]) { (void)w; r[0]=76; r[1]=58; r[2]=708; r[3]=116; }
static void fw_be_widget_get_text_rect(void *w, int16_t r[4]) { (void)w; r[0]=88; r[1]=66; r[2]=500; r[3]=108; }
static void fw_be_widget_set_text_rect(void *w, const int16_t r[4]) { (void)w; (void)r; }
static void fw_be_widget_set_rect_full(void *w, const int16_t r[4]) {
    (void)w;
    for (int k = 0; k < 4; k++) g_last_val_rect[k] = r[k];
}
static void fw_widget_set_align(void *w, uint32_t a) { (void)w; (void)a; }
static void fw_widget_show(void *w, uint32_t v) { (void)w; if (v) g_val_show_calls++; }
static void z52_menu_set_value(const char *s, uint32_t sl) {
    (void)sl;
    snprintf(g_last_val_txt, sizeof(g_last_val_txt), "%s", s ? s : "");
}
static void z52_menu_bind_utf8(void *w, uint32_t sl) { (void)w; (void)sl; }

""" + snippet + r"""

static const char *g_stub_lbl_txt = "";
static const char *g_stub_val_txt = "";
static uint8_t g_stub_ctrl_kind = Z52_UI_CTRL_NONE;

static const char *stub_row_lbl(
    const z52_view_stack_t *vs, const z52_view_frame_t *frame,
    uint32_t row, uint32_t lang, char *buf, uint32_t cap, const void *cfg) {
    (void)vs; (void)frame; (void)lang; (void)buf; (void)cap; (void)cfg;
    return (row == 0u) ? g_stub_lbl_txt : "";
}

static const char *stub_row_val(
    const z52_view_stack_t *vs, const z52_view_frame_t *frame,
    uint32_t row, uint32_t lang, char *buf, uint32_t cap, const void *cfg) {
    (void)vs; (void)frame; (void)lang; (void)buf; (void)cap; (void)cfg;
    if (g_stub_val_txt[0] != '\0') return (row == 0u) ? g_stub_val_txt : "";
    return (row == 1u) ? "Active" : "";
}

static uint8_t stub_row_ctrl(uint32_t row, const void *cfg, z52_ui_control_t *out) {
    (void)cfg;
    if (row != 0u || g_stub_ctrl_kind == Z52_UI_CTRL_NONE) return 0u;
    memset(out, 0, sizeof(*out));
    out->kind = g_stub_ctrl_kind;
    out->count = 3u;
    out->value = 2;
    return 1u;
}

int main(void) {
    memset(g_ui_ram_buf, 0, sizeof(g_ui_ram_buf));
    z52_ui_mem_t *uim = z52_ui_mem();
    z52_view_stack_t *vs = z52_ui_view_stack();
    assert(z52_ui_mem_init(uim, g_pool_buf, 32768u, 16384u, 16384u) == Z52_UI_MEM_OK);
    z52_view_stack_init(vs, 0u, 'A', 1u, 1u);

    /* Simulate a VG Panel having mounted native_obj and published a live VG draw batch */
    z52_gui_mount_t *gm = z52_ui_gui_mount();
    z52_gui_mount_init(gm);
    gm->state = Z52_GUI_ST_MOUNTED;
    gm->window = &g_fake_win;
    gm->native_obj = &g_fake_native_obj;

    z52_ui_batch_handle_t bh = {0u, 0u};
    void *bptr = NULL; uint32_t bcap = 0u;
    assert(z52_ui_mem_batch_begin_write(uim, &bh, &bptr, &bcap) == Z52_UI_MEM_OK);
    assert(z52_ui_mem_batch_publish(uim, bh, 64u, 1u) == Z52_UI_MEM_OK);
    z52_ui_mem_stats_t st;
    z52_ui_mem_get_stats(uim, &st);
    assert(st.batch_published_seq == 1u);

    /* Now transition to a nested ListWidget: get_row_control == NULL, format_row_value != NULL */
    z52_menu_entry_t entry = { .sub_domain = 0u, .opt_item_base = 0x3044u, .capacity = 17u, .val_slot_base = 274u, .val_slot_count = 17u };
    z52_ui_view_snapshot_t snap;
    memset(&snap, 0, sizeof(snap));
    snap.row_count = 2u;
    snap.cursor = 1u;
    snap.get_row_control = NULL;
    snap.format_row_value = stub_row_val;

    sync_leaf_layout_and_vg(&g_fake_win, &entry, &snap, 1u);

    /* Batch MUST be unpublished AND both native_obj & list container MUST be marked dirty! */
    z52_ui_mem_get_stats(uim, &st);
    assert(st.batch_published_seq == 0u);
    assert(g_obj_dirty_calls == 1u);
    assert(g_row_dirty_calls == 4u); /* Both rows mark val_w & row_w dirty for in-place redraw */
    assert(g_cont_dirty_calls == 1u);
    assert(g_val_show_calls == 1u); /* Row 1 "Active" still rendered in 0x4B19! */

    /* Dynamic right-value width regression via real sync_leaf_layout_and_vg():
     * short left label ("灵敏度") + 3-segment VG bar grants full remaining width so
     * "高(弱光/小目标)" and "High (LowLight)" are NOT truncated with "..."! */
    {
        const char *zh_lbl = "\xe7\x81\xb5\xe6\x95\x8f\xe5\xba\xa6"; /* 灵敏度 */
        const char *zh_hi  = "\xe9\xab\x98(\xe5\xbc\xb1\xe5\x85\x89/\xe5\xb0\x8f\xe7\x9b\xae\xe6\xa0\x87)"; /* 高(弱光/小目标) */
        z52_ui_view_snapshot_t p_snap;
        memset(&p_snap, 0, sizeof(p_snap));
        p_snap.row_count        = 1u;
        p_snap.cursor           = 0u;
        p_snap.format_row       = stub_row_lbl;
        p_snap.format_row_value = stub_row_val;
        p_snap.get_row_control  = stub_row_ctrl;

        g_stub_ctrl_kind = Z52_UI_CTRL_SEGMENTS;
        g_stub_lbl_txt   = zh_lbl;
        g_stub_val_txt   = zh_hi;
        g_last_val_txt[0] = '\0';
        memset(g_last_val_rect, 0, sizeof(g_last_val_rect));
        sync_leaf_layout_and_vg(&g_fake_win, &entry, &p_snap, 0u);
        assert(strcmp(g_last_val_txt, zh_hi) == 0);
        assert(g_last_val_rect[2] - g_last_val_rect[0] >= 300);

        g_stub_lbl_txt = "Sensitivity";
        g_stub_val_txt = "High (LowLight)";
        sync_leaf_layout_and_vg(&g_fake_win, &entry, &p_snap, 0u);
        assert(strcmp(g_last_val_txt, "High (LowLight)") == 0);
        assert(g_last_val_rect[0] > 76 + 100 && g_last_val_rect[2] > g_last_val_rect[0]);

        /* Overly long filename still truncates cleanly with "..." within pixel/u16 cap */
        g_stub_val_txt = "VERY_LONG_CUSTOM_MODEL_FILENAME_0123456789";
        sync_leaf_layout_and_vg(&g_fake_win, &entry, &p_snap, 0u);
        size_t olen = strlen(g_last_val_txt);
        assert(olen >= 4u && strcmp(g_last_val_txt + olen - 3u, "...") == 0);
    }

    printf("MENU_KIT_VG_TO_LIST_DIRTY_OK\n");
    return 0;
}
"""
        with tempfile.TemporaryDirectory() as td:
            td_p = Path(td)
            (td_p / "fw_api.h").write_text(
                "#ifndef FW_API_H\n#define FW_API_H\n#include <stdint.h>\n#include <stddef.h>\n"
                "#define FW_LANG_EN 1u\n#define FW_LANG_ZH 8u\n"
                "extern uint8_t g_ui_ram_buf[0x4000];\n"
                "#define Z52_UI_SHARED_RAM_VA ((uint64_t)(uintptr_t)g_ui_ram_buf)\n"
                "#define Z52_UI_SHARED_RAM_SIZE 0x4000u\n"
                "extern uint32_t z52_ui_effective_lang(void);\n"
                "static inline int fw_vg_get_surface_info(void *out) { (void)out; return 0; }\n"
                "static inline void fw_vg_set_scissor_tl(const void *r) { (void)r; }\n"
                "static inline int fw_vg_fill_rect_tl(int32_t x, int32_t y, int32_t w, int32_t h, uint32_t rx, uint32_t rgba) { (void)x;(void)y;(void)w;(void)h;(void)rx;(void)rgba; return 0; }\n"
                "static inline int fw_vg_stroke_rect_tl(int32_t x, int32_t y, int32_t w, int32_t h, uint32_t rx, uint32_t lw, uint32_t rgba) { (void)x;(void)y;(void)w;(void)h;(void)rx;(void)lw;(void)rgba; return 0; }\n"
                "static inline void fw_vg_finish(void) {}\n"
                "static inline int fw_gui_container_add(void *c, void *o) { (void)c;(void)o; return 0; }\n"
                "static inline int fw_gui_container_remove(void *c, void *o) { (void)c;(void)o; return 0; }\n"
                "static inline void *fw_gui_container_find_node(void *c, void *o) { (void)c;(void)o; return NULL; }\n"
                "extern int fw_gui_container_mark_dirty(void *c, uint32_t f);\n"
                "#endif\n",
                encoding="utf-8",
            )
            (td_p / "z52_mem.h").write_text(
                "#ifndef Z52_MEM_H\n#define Z52_MEM_H\n#include <stddef.h>\n#include <stdint.h>\n"
                "static inline void z52_mem_wmb(void) {}\n"
                "static inline void z52_mem_zero(void *d, size_t n) { uint8_t *p=(uint8_t*)d; for(size_t i=0;i<n;i++) p[i]=0; }\n#endif\n",
                encoding="utf-8",
            )
            (td_p / "z52_fs.h").write_text(
                "#ifndef Z52_FS_H\n#define Z52_FS_H\n#include <stdint.h>\n"
                "typedef struct z52_fs_dir_item { char name[64]; char short_name[16]; uint32_t size; uint32_t flags; } z52_fs_dir_item_t;\n"
                "#endif\n",
                encoding="utf-8",
            )
            (td_p / "z52_asset_svc.h").write_text(
                "#ifndef Z52_ASSET_SVC_H\n#define Z52_ASSET_SVC_H\n#include <stdint.h>\n"
                "typedef struct z52_file_ref { uint32_t dummy; } z52_file_ref_t;\n"
                "struct z52_slot_ref { uint32_t dummy; };\n"
                "typedef struct z52_browse_io { uint32_t dummy; } z52_browse_io_t;\n#endif\n",
                encoding="utf-8",
            )
            h_c = td_p / "test_vg_to_list.c"
            h_c.write_text(harness, encoding="utf-8")
            run = compile_and_run_host_c(
                self,
                [
                    h_c,
                    ROOT / "runtime" / "ui" / "z52_ui_memory.c",
                    ROOT / "runtime" / "ui" / "z52_view_stack.c",
                    ROOT / "runtime" / "drivers" / "z52_vg.c",
                    ROOT / "runtime" / "drivers" / "z52_gui_object.c",
                    ROOT / "runtime" / "ui" / "z52_ui_draw.c",
                    ROOT / "runtime" / "services" / "z52_str.c",
                ],
                include_dirs=[
                    td_p,
                    ROOT / "firmware" / "z52_c120",
                    ROOT / "runtime" / "drivers",
                    ROOT / "runtime" / "ui",
                    ROOT / "runtime" / "services",
                ],
                extra_flags=("-std=c11", "-Wall", "-Wextra", "-Werror", "-DZ52_I18N_HOST_TEST"),
                work_dir=td_p,
                include_runtime=False,
                include_fw=False,
                exe_name="test_vg_to_list",
            )
            self.assertIn("MENU_KIT_VG_TO_LIST_DIRTY_OK", run.stdout)


if __name__ == "__main__":
    unittest.main()
