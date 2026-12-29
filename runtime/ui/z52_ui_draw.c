/*
 * z52_ui_draw.c — Hardware-Agnostic Declarative Control Vector Renderer (UI v4 Phase 3A-2).
 *
 * Pure read-only code module (ZERO writable .data/.bss, ZERO heap, ZERO libc).
 * All colors are 0xRRGGBBAA (verified against C1.20 0x402F1F14 color unpacker).
 */
#include "z52_ui_draw.h"

/* Palette (0xRRGGBBAA) tuned for Nikon native black menu + yellow focus highlight bar */
#define Z52_COL_LIT_NORMAL          0xF5F5F5FFu /* Crisp white active fill on black row */
#define Z52_COL_LIT_EDIT            0xFFD43BFFu /* Vivid Nikon amber active fill in edit mode */
#define Z52_COL_LIT_FOCUSED         0x1A1A1AFFu /* High-contrast dark ink on yellow focus bar */
#define Z52_COL_LIT_FOCUSED_EDIT    0x141414FFu /* Deep black active fill on yellow bar during edit */

#define Z52_COL_TRACK_BG_NORMAL     0x2A2A2AFFu /* Subtle dark fill for unlit track on black row */
#define Z52_COL_TRACK_BR_NORMAL     0x6E6E6EFFu /* Subtle grey border for unlit segment/track */
#define Z52_COL_TRACK_BG_FOCUSED    0xB89820FFu /* Warm muted track on yellow focus bar */
#define Z52_COL_TRACK_BR_FOCUSED    0x3A3208FFu /* Dark olive border on yellow focus bar */

#define Z52_COL_DIM_FILL            0x6E6E6EFFu /* Disabled / unfocused-while-editing value fill */
#define Z52_COL_DIM_BORDER          0x585858FFu /* Disabled border */
#define Z52_COL_DIM_FOCUSED         0x6B5A18FFu /* Disabled element on yellow focus bar */

#define Z52_COL_ARROW_ACTIVE        0xFFFFFFFFu /* Active edit arrow on dark row */
#define Z52_COL_ARROW_FOCUSED       0x181818FFu /* Active edit arrow on yellow focus row */
#define Z52_COL_ARROW_DIM_NORMAL    0x5A5A5AFFu /* Endpoint-clamped dim arrow on dark row */
#define Z52_COL_ARROW_DIM_FOCUSED   0x8E781CFFu /* Endpoint-clamped dim arrow on yellow focus row */

#define Z52_COL_TOGGLE_ON_BG        0xF2B800FFu /* Nikon warm amber ON capsule fill on dark row */
#define Z52_COL_TOGGLE_ON_BG_FOC    0x202020FFu /* Dark capsule fill when ON on yellow focus row */
#define Z52_COL_TOGGLE_OFF_BG       0x2E2E2EFFu /* Dark slate OFF capsule fill on dark row */
#define Z52_COL_TOGGLE_OFF_BG_FOC   0xA88A1AFFu /* Muted OFF capsule fill on yellow focus row */
#define Z52_COL_TOGGLE_KNOB_ON      0xFFFFFFFFu /* Bright white knob for ON */
#define Z52_COL_TOGGLE_KNOB_OFF     0xC4C4C4FFu /* Light grey knob for OFF on dark row */
#define Z52_COL_TOGGLE_KNOB_OFF_FOC 0x262626FFu /* Dark knob for OFF on yellow focus row */

#define Z52_COL_ZERO_TICK_NORMAL    0xB8B8B8FFu /* Center zero tick on dark row */
#define Z52_COL_ZERO_TICK_FOCUSED   0x181818FFu /* Center zero tick on yellow focus row */
#define Z52_COL_THUMB_RING_NORMAL   0x181818FFu /* Crisp outline around thumb */
#define Z52_COL_THUMB_RING_FOCUSED  0xF5D242FFu /* Yellow halo around dark thumb on focus row */

void z52_ui_draw_compute_row_layout(
    const z52_vg_rect_t *row_rect,
    uint8_t              ctrl_kind,
    int                  has_val_col,
    z52_ui_row_layout_t *out) {
    if (!out) return;
    out->ctrl_rect.x0 = out->ctrl_rect.y0 = out->ctrl_rect.x1 = out->ctrl_rect.y1 = 0;
    out->val_rect.x0  = out->val_rect.y0  = out->val_rect.x1  = out->val_rect.y1  = 0;
    out->label_max_x  = 0;
    out->_pad         = 0;
    if (!row_rect || z52_vg_rect_is_empty(row_rect)) return;

    int32_t rw = (int32_t)row_rect->x1 - (int32_t)row_rect->x0;
    int32_t rh = (int32_t)row_rect->y1 - (int32_t)row_rect->y0;

    int32_t pad_r = (rw >= 400) ? 16 : 8;
    int32_t ctrl_h = 36;
    if (ctrl_h > rh - 6) ctrl_h = (rh > 12) ? (rh - 6) : rh;
    if (ctrl_h < 12)     ctrl_h = rh;

    int32_t cx1 = (int32_t)row_rect->x1 - pad_r;
    int32_t ctrl_w = 0;
    if (ctrl_kind == Z52_UI_CTRL_NONE) {
        ctrl_w = 0;
    } else if (ctrl_kind == Z52_UI_CTRL_SUBPAGE) {
        /* Compact right-edge chevron column (10px '>' + 13px right margin matching track right edge) */
        ctrl_w = (rw >= 400) ? 30 : 22;
    } else if (ctrl_kind == Z52_UI_CTRL_TOGGLE) {
        /* Compact capsule column (62px pill + 13px right margin matching track right edge) */
        ctrl_w = (rw >= 400) ? 80 : 60;
    } else {
        /* Full 130px column (104px centered track + 13px flanking edit arrow margins) */
        ctrl_w = 130;
        if (ctrl_w > rw / 3) ctrl_w = rw / 3;
        if (ctrl_w < 48)     ctrl_w = (rw > 48) ? 48 : rw;
    }

    int32_t cx0 = cx1 - ctrl_w;
    if (ctrl_w > 0) {
        int32_t cy0 = (int32_t)row_rect->y0 + (rh - ctrl_h) / 2;
        int32_t cy1 = cy0 + ctrl_h;
        out->ctrl_rect.x0 = (int16_t)cx0;
        out->ctrl_rect.y0 = (int16_t)cy0;
        out->ctrl_rect.x1 = (int16_t)cx1;
        out->ctrl_rect.y1 = (int16_t)cy1;
    }

    if (has_val_col) {
        int32_t val_gap = (ctrl_w == 0) ? 0 : ((ctrl_kind == Z52_UI_CTRL_SUBPAGE) ? 8 : ((rw >= 400) ? 12 : 6));
        int32_t vx1     = cx0 - val_gap;
        int32_t max_vw  = (ctrl_kind == Z52_UI_CTRL_SUBPAGE || ctrl_w == 0) ? 500 : 220;
        int32_t vx0     = vx1 - max_vw;
        int32_t min_vx0 = (int32_t)row_rect->x0 + ((ctrl_kind == Z52_UI_CTRL_SUBPAGE || ctrl_w == 0) ? (rw / 4) : (rw / 3));
        if (vx0 < min_vx0) vx0 = min_vx0;
        if (vx0 < vx1) {
            out->val_rect.x0 = (int16_t)vx0;
            out->val_rect.y0 = row_rect->y0;
            out->val_rect.x1 = (int16_t)vx1;
            out->val_rect.y1 = row_rect->y1;
            out->label_max_x = (int16_t)(vx0 - 8);
        } else {
            out->label_max_x = (int16_t)(cx0 - 8);
        }
    } else {
        out->label_max_x = (int16_t)(cx0 - 12);
    }
}

/* Compute fixed centered track box inside ctrl_rect (leaving 13px flanking margins for arrows
 * so browse and edit modes share 100% identical track geometry). */
static void compute_track_box(
    const z52_vg_rect_t *ctrl_rect,
    int16_t *out_tx, int16_t *out_tw, int16_t *out_arrow_margin) {
    int32_t cw = (int32_t)ctrl_rect->x1 - (int32_t)ctrl_rect->x0;
    int32_t margin = (cw >= 120) ? 13 : (cw / 10);
    if (margin < 6) margin = 6;
    int32_t tw = cw - 2 * margin;
    if (tw < 16) {
        margin = 0;
        tw = cw;
    }
    *out_tx           = (int16_t)((int32_t)ctrl_rect->x0 + margin);
    *out_tw           = (int16_t)tw;
    *out_arrow_margin = (int16_t)margin;
}

static int emit_edit_arrows(
    z52_vg_builder_t       *b,
    const z52_vg_rect_t    *ctrl_rect,
    int16_t                 arrow_margin,
    const z52_ui_control_t *ctrl) {
    if ((ctrl->flags & Z52_UI_CTRL_F_EDITING) == 0u || (ctrl->flags & Z52_UI_CTRL_F_DISABLED) != 0u) {
        return Z52_VG_OK;
    }
    if (arrow_margin < 7) return Z52_VG_OK;

    const int focused = (ctrl->flags & Z52_UI_CTRL_F_FOCUSED) != 0u;
    const int at_min  = (ctrl->flags & Z52_UI_CTRL_F_AT_MIN) != 0u;
    const int at_max  = (ctrl->flags & Z52_UI_CTRL_F_AT_MAX) != 0u;

    uint32_t active_col = focused ? Z52_COL_ARROW_FOCUSED     : Z52_COL_ARROW_ACTIVE;
    uint32_t dim_col    = focused ? Z52_COL_ARROW_DIM_FOCUSED : Z52_COL_ARROW_DIM_NORMAL;

    int32_t ch = (int32_t)ctrl_rect->y1 - (int32_t)ctrl_rect->y0;
    int32_t aw = (arrow_margin >= 11) ? 7 : (arrow_margin - 3);
    int32_t ah = (ch >= 20) ? 14 : (ch - 4);
    if (aw < 4) aw = 4;
    if (ah < 6) ah = 6;

    int16_t ay  = (int16_t)((int32_t)ctrl_rect->y0 + (ch - ah) / 2);
    int16_t lx  = (int16_t)((int32_t)ctrl_rect->x0 + (arrow_margin - aw) / 2 - 1);
    int16_t rx  = (int16_t)((int32_t)ctrl_rect->x1 - arrow_margin + (arrow_margin - aw) / 2 + 1);

    int rc = z52_vg_builder_arrow(b, lx, ay, (int16_t)aw, (int16_t)ah, Z52_VG_ARROW_LEFT, at_min ? dim_col : active_col);
    if (rc != Z52_VG_OK) return rc;
    return z52_vg_builder_arrow(b, rx, ay, (int16_t)aw, (int16_t)ah, Z52_VG_ARROW_RIGHT, at_max ? dim_col : active_col);
}

static int emit_segments_or_radio(
    z52_vg_builder_t       *b,
    const z52_vg_rect_t    *ctrl_rect,
    const z52_ui_control_t *ctrl,
    int                     is_radio) {
    uint32_t cnt = ctrl->count;
    if (cnt < 2u) cnt = 2u;
    if (cnt > 8u) cnt = 8u;

    int16_t tx = 0, tw = 0, arrow_margin = 0;
    compute_track_box(ctrl_rect, &tx, &tw, &arrow_margin);

    int32_t ch = (int32_t)ctrl_rect->y1 - (int32_t)ctrl_rect->y0;
    int32_t bh = is_radio ? ((ch >= 22) ? 16 : (ch - 6)) : ((ch >= 22) ? 14 : (ch - 8));
    if (bh < 6) bh = 6;
    int16_t by = (int16_t)((int32_t)ctrl_rect->y0 + (ch - bh) / 2);

    int32_t gap = (cnt <= 4u) ? 5 : 4;
    int32_t total_gap = gap * (int32_t)(cnt - 1u);
    int32_t seg_w = ((int32_t)tw - total_gap) / (int32_t)cnt;
    if (seg_w < 4) {
        gap = 2;
        total_gap = gap * (int32_t)(cnt - 1u);
        seg_w = ((int32_t)tw - total_gap) / (int32_t)cnt;
        if (seg_w < 2) seg_w = 2;
    }
    int32_t used_w = seg_w * (int32_t)cnt + total_gap;
    int32_t start_x = (int32_t)tx + ((int32_t)tw - used_w) / 2;

    const int disabled = (ctrl->flags & Z52_UI_CTRL_F_DISABLED) != 0u;
    const int focused  = (ctrl->flags & Z52_UI_CTRL_F_FOCUSED) != 0u;
    const int editing  = (ctrl->flags & Z52_UI_CTRL_F_EDITING) != 0u;

    uint32_t lit_col, unlit_bg, unlit_br;
    if (disabled) {
        lit_col  = focused ? Z52_COL_DIM_FOCUSED : Z52_COL_DIM_FILL;
        unlit_bg = focused ? Z52_COL_TRACK_BG_FOCUSED : Z52_COL_TRACK_BG_NORMAL;
        unlit_br = focused ? Z52_COL_DIM_FOCUSED : Z52_COL_DIM_BORDER;
    } else if (focused) {
        lit_col  = editing ? Z52_COL_LIT_FOCUSED_EDIT : Z52_COL_LIT_FOCUSED;
        unlit_bg = Z52_COL_TRACK_BG_FOCUSED;
        unlit_br = Z52_COL_TRACK_BR_FOCUSED;
    } else {
        lit_col  = editing ? Z52_COL_LIT_EDIT : Z52_COL_LIT_NORMAL;
        unlit_bg = Z52_COL_TRACK_BG_NORMAL;
        unlit_br = Z52_COL_TRACK_BR_NORMAL;
    }

    uint16_t radius = is_radio ? (uint16_t)(bh / 2) : 3u;

    for (uint32_t i = 0u; i < cnt; i++) {
        int16_t sx = (int16_t)(start_x + (int32_t)i * (seg_w + gap));
        int lit = is_radio ? ((int32_t)i == ctrl->value) : ((int32_t)i < ctrl->value);
        int rc;
        if (lit) {
            rc = z52_vg_builder_fill_rect(b, sx, by, (int16_t)seg_w, (int16_t)bh, radius, lit_col);
            if (rc != Z52_VG_OK) return rc;
            /* For radio, add subtle inner highlight dot on dark/focused contrast to further distinguish from cumulative */
            if (is_radio && seg_w >= 10 && bh >= 10) {
                int16_t dw = 4, dh = 4;
                int16_t dx = (int16_t)(sx + (seg_w - dw) / 2);
                int16_t dy = (int16_t)(by + (bh - dh) / 2);
                uint32_t dot_col = disabled
                    ? (focused ? Z52_COL_TRACK_BG_FOCUSED : Z52_COL_TRACK_BG_NORMAL)
                    : (focused ? 0xF5D242FFu : 0x1A1A1AFFu);
                rc = z52_vg_builder_fill_rect(b, dx, dy, dw, dh, 2u, dot_col);
                if (rc != Z52_VG_OK) return rc;
            }
        } else {
            rc = z52_vg_builder_fill_rect(b, sx, by, (int16_t)seg_w, (int16_t)bh, radius, unlit_bg);
            if (rc != Z52_VG_OK) return rc;
            rc = z52_vg_builder_stroke_rect(b, sx, by, (int16_t)seg_w, (int16_t)bh, radius, 1u, unlit_br);
            if (rc != Z52_VG_OK) return rc;
        }
    }

    return emit_edit_arrows(b, ctrl_rect, arrow_margin, ctrl);
}

static int emit_slider(
    z52_vg_builder_t       *b,
    const z52_vg_rect_t    *ctrl_rect,
    const z52_ui_control_t *ctrl,
    int                     is_bidir) {
    int16_t tx = 0, tw = 0, arrow_margin = 0;
    compute_track_box(ctrl_rect, &tx, &tw, &arrow_margin);

    int32_t ch = (int32_t)ctrl_rect->y1 - (int32_t)ctrl_rect->y0;
    int32_t track_h = 8;
    int16_t track_y = (int16_t)((int32_t)ctrl_rect->y0 + (ch - track_h) / 2);
    uint16_t track_r = 4u;

    const int disabled = (ctrl->flags & Z52_UI_CTRL_F_DISABLED) != 0u;
    const int focused  = (ctrl->flags & Z52_UI_CTRL_F_FOCUSED) != 0u;
    const int editing  = (ctrl->flags & Z52_UI_CTRL_F_EDITING) != 0u;

    uint32_t track_bg = focused ? Z52_COL_TRACK_BG_FOCUSED : Z52_COL_TRACK_BG_NORMAL;
    uint32_t track_br = disabled
        ? (focused ? Z52_COL_DIM_FOCUSED : Z52_COL_DIM_BORDER)
        : (focused ? Z52_COL_TRACK_BR_FOCUSED : Z52_COL_TRACK_BR_NORMAL);
    uint32_t fill_col = disabled
        ? (focused ? Z52_COL_DIM_FOCUSED : Z52_COL_DIM_FILL)
        : (focused ? (editing ? Z52_COL_LIT_FOCUSED_EDIT : Z52_COL_LIT_FOCUSED)
                   : (editing ? Z52_COL_LIT_EDIT : Z52_COL_LIT_NORMAL));

    /* 1. Rounded track background + border */
    int rc = z52_vg_builder_fill_rect(b, tx, track_y, tw, (int16_t)track_h, track_r, track_bg);
    if (rc != Z52_VG_OK) return rc;
    rc = z52_vg_builder_stroke_rect(b, tx, track_y, tw, (int16_t)track_h, track_r, 1u, track_br);
    if (rc != Z52_VG_OK) return rc;

    /* Clamp value into [min_val, max_val] */
    int32_t min_v = ctrl->min_val;
    int32_t max_v = ctrl->max_val;
    if (max_v <= min_v) max_v = min_v + 1;
    int32_t val = ctrl->value;
    if (val < min_v) val = min_v;
    if (val > max_v) val = max_v;

    int64_t span = (int64_t)max_v - (int64_t)min_v;
    int32_t usable_w = (int32_t)tw - 4; /* 2px inset so thumb never crosses track border */
    if (usable_w < 4) usable_w = (int32_t)tw;
    int32_t thumb_cx = (int32_t)tx + 2 + (int32_t)(((int64_t)(val - min_v) * (int64_t)usable_w) / span);
    if (thumb_cx < (int32_t)tx + 2) thumb_cx = (int32_t)tx + 2;
    if (thumb_cx > (int32_t)tx + (int32_t)tw - 2) thumb_cx = (int32_t)tx + (int32_t)tw - 2;

    if (is_bidir) {
        /* Zero position along track (exact proportional position of 0 inside [min_v, max_v]) */
        int32_t zero_cx;
        if (min_v < 0 && max_v > 0) {
            zero_cx = (int32_t)tx + 2 + (int32_t)(((int64_t)(0 - min_v) * (int64_t)usable_w) / span);
        } else {
            zero_cx = (int32_t)tx + (int32_t)tw / 2;
        }
        /* Directional fill ONLY when val != 0 (zero value => zero directional fill!) */
        if (val != 0) {
            int32_t fx0 = (val > 0) ? zero_cx : thumb_cx;
            int32_t fx1 = (val > 0) ? thumb_cx : zero_cx;
            int32_t fw  = fx1 - fx0;
            if (fw < 2) fw = 2;
            if (fx0 < (int32_t)tx) fx0 = (int32_t)tx;
            if (fx0 + fw > (int32_t)tx + (int32_t)tw) fw = (int32_t)tx + (int32_t)tw - fx0;
            if (fw > 0) {
                rc = z52_vg_builder_fill_rect(b, (int16_t)fx0, track_y, (int16_t)fw, (int16_t)track_h, 2u, fill_col);
                if (rc != Z52_VG_OK) return rc;
            }
        }
        /* Crisp center zero tick extending above & below track */
        int32_t tick_h = (ch >= 22) ? 18 : (ch - 4);
        int16_t tick_y = (int16_t)((int32_t)ctrl_rect->y0 + (ch - tick_h) / 2);
        uint32_t tick_col = disabled
            ? (focused ? Z52_COL_DIM_FOCUSED : Z52_COL_DIM_BORDER)
            : (focused ? Z52_COL_ZERO_TICK_FOCUSED : Z52_COL_ZERO_TICK_NORMAL);
        rc = z52_vg_builder_tick(b, (int16_t)(zero_cx - 1), tick_y, 2, (int16_t)tick_h, tick_col);
        if (rc != Z52_VG_OK) return rc;
    } else {
        /* Unidirectional continuous fill from left edge to thumb */
        if (val > min_v) {
            int32_t fw = thumb_cx - (int32_t)tx;
            if (fw < 4) fw = 4;
            if (fw > (int32_t)tw) fw = (int32_t)tw;
            rc = z52_vg_builder_fill_rect(b, tx, track_y, (int16_t)fw, (int16_t)track_h, track_r, fill_col);
            if (rc != Z52_VG_OK) return rc;
        }
    }

    /* Crisp positioning thumb marker (always inside track X span) */
    int32_t thumb_w = 8;
    int32_t thumb_h = (ch >= 24) ? 18 : (ch - 4);
    int32_t thumb_x = thumb_cx - thumb_w / 2;
    if (thumb_x < (int32_t)tx) thumb_x = (int32_t)tx;
    if (thumb_x + thumb_w > (int32_t)tx + (int32_t)tw) thumb_x = (int32_t)tx + (int32_t)tw - thumb_w;
    int16_t thumb_y = (int16_t)((int32_t)ctrl_rect->y0 + (ch - thumb_h) / 2);

    uint32_t ring_col = focused ? Z52_COL_THUMB_RING_FOCUSED : Z52_COL_THUMB_RING_NORMAL;
    rc = z52_vg_builder_fill_rect(b, (int16_t)thumb_x, thumb_y, (int16_t)thumb_w, (int16_t)thumb_h, 3u, fill_col);
    if (rc != Z52_VG_OK) return rc;
    rc = z52_vg_builder_stroke_rect(b, (int16_t)thumb_x, thumb_y, (int16_t)thumb_w, (int16_t)thumb_h, 3u, 1u, ring_col);
    if (rc != Z52_VG_OK) return rc;

    return emit_edit_arrows(b, ctrl_rect, arrow_margin, ctrl);
}

static int emit_toggle(
    z52_vg_builder_t       *b,
    const z52_vg_rect_t    *ctrl_rect,
    const z52_ui_control_t *ctrl) {
    int32_t cw = (int32_t)ctrl_rect->x1 - (int32_t)ctrl_rect->x0;
    int32_t ch = (int32_t)ctrl_rect->y1 - (int32_t)ctrl_rect->y0;

    int32_t pw = (cw >= 64) ? 62 : (cw - 8);
    int32_t ph = (ch >= 28) ? 26 : (ch - 4);
    if (pw < 32) pw = 32;
    if (ph < 16) ph = 16;
    if (ph > pw / 2) ph = pw / 2;

    /* Right-align capsule to the exact same visual right edge (ctrl_rect.x1 - 13) as bar tracks */
    int32_t right_margin = (cw >= 76) ? 13 : ((cw - pw) / 2);
    if (right_margin < 0) right_margin = 0;
    int32_t px_i = (int32_t)ctrl_rect->x1 - right_margin - pw;
    if (px_i < (int32_t)ctrl_rect->x0) px_i = (int32_t)ctrl_rect->x0;
    int16_t px = (int16_t)px_i;
    int16_t py = (int16_t)((int32_t)ctrl_rect->y0 + (ch - ph) / 2);
    uint16_t pr = (uint16_t)(ph / 2);

    const int is_on    = (ctrl->value != 0);
    const int disabled = (ctrl->flags & Z52_UI_CTRL_F_DISABLED) != 0u;
    const int focused  = (ctrl->flags & Z52_UI_CTRL_F_FOCUSED) != 0u;

    uint32_t bg_col, br_col, knob_col;
    if (disabled) {
        bg_col   = focused ? Z52_COL_TRACK_BG_FOCUSED : Z52_COL_TRACK_BG_NORMAL;
        br_col   = focused ? Z52_COL_DIM_FOCUSED      : Z52_COL_DIM_BORDER;
        knob_col = focused ? Z52_COL_DIM_FOCUSED      : Z52_COL_DIM_FILL;
    } else if (is_on) {
        bg_col   = focused ? Z52_COL_TOGGLE_ON_BG_FOC : Z52_COL_TOGGLE_ON_BG;
        br_col   = focused ? Z52_COL_LIT_FOCUSED      : Z52_COL_TOGGLE_ON_BG;
        knob_col = Z52_COL_TOGGLE_KNOB_ON;
    } else {
        bg_col   = focused ? Z52_COL_TOGGLE_OFF_BG_FOC : Z52_COL_TOGGLE_OFF_BG;
        br_col   = focused ? Z52_COL_TRACK_BR_FOCUSED  : Z52_COL_TRACK_BR_NORMAL;
        knob_col = focused ? Z52_COL_TOGGLE_KNOB_OFF_FOC : Z52_COL_TOGGLE_KNOB_OFF;
    }

    int rc = z52_vg_builder_fill_rect(b, px, py, (int16_t)pw, (int16_t)ph, pr, bg_col);
    if (rc != Z52_VG_OK) return rc;
    rc = z52_vg_builder_stroke_rect(b, px, py, (int16_t)pw, (int16_t)ph, pr, 2u, br_col);
    if (rc != Z52_VG_OK) return rc;

    /* Directional circular knob (left = OFF, right = ON) */
    int32_t inset = 4;
    int32_t kd    = ph - 2 * inset;
    if (kd < 8) kd = 8;
    int16_t kx = is_on ? (int16_t)((int32_t)px + pw - inset - kd) : (int16_t)((int32_t)px + inset);
    int16_t ky = (int16_t)((int32_t)py + (ph - kd) / 2);
    return z52_vg_builder_fill_rect(b, kx, ky, (int16_t)kd, (int16_t)kd, (uint16_t)(kd / 2), knob_col);
}

static int emit_subpage_chevron(
    z52_vg_builder_t       *b,
    const z52_vg_rect_t    *ctrl_rect,
    const z52_ui_control_t *ctrl) {
    int32_t ch = (int32_t)ctrl_rect->y1 - (int32_t)ctrl_rect->y0;
    int32_t cw = (int32_t)ctrl_rect->x1 - (int32_t)ctrl_rect->x0;

    int32_t aw = 10;
    int32_t ah = (ch >= 22) ? 18 : (ch - 4);
    if (aw > cw - 4) aw = cw - 4;
    if (ah < 8) ah = 8;

    /* Right-align single '>' chevron to the same visual right edge (ctrl_rect.x1 - 13) as bar tracks */
    int32_t right_margin = (cw >= aw + 15) ? 13 : ((cw - aw) / 2);
    if (right_margin < 0) right_margin = 0;
    int32_t ax_i = (int32_t)ctrl_rect->x1 - right_margin - aw;
    if (ax_i < (int32_t)ctrl_rect->x0) ax_i = (int32_t)ctrl_rect->x0;
    int16_t ax = (int16_t)ax_i;
    int16_t ay = (int16_t)((int32_t)ctrl_rect->y0 + (ch - ah) / 2);

    const int disabled = (ctrl->flags & Z52_UI_CTRL_F_DISABLED) != 0u;
    const int focused  = (ctrl->flags & Z52_UI_CTRL_F_FOCUSED) != 0u;
    uint32_t col = disabled
        ? (focused ? Z52_COL_DIM_FOCUSED : Z52_COL_DIM_FILL)
        : (focused ? Z52_COL_LIT_FOCUSED : Z52_COL_LIT_NORMAL);

    return z52_vg_builder_arrow(b, ax, ay, (int16_t)aw, (int16_t)ah, Z52_VG_ARROW_CHEVRON_RIGHT, col);
}

int z52_ui_draw_emit_control(
    z52_vg_builder_t       *b,
    const z52_vg_rect_t    *ctrl_rect,
    const z52_ui_control_t *ctrl) {
    if (!b || !ctrl_rect || !ctrl || z52_vg_rect_is_empty(ctrl_rect)) {
        return Z52_VG_ERR_ARG;
    }
    switch (ctrl->kind) {
    case Z52_UI_CTRL_NONE:
        return Z52_VG_OK;
    case Z52_UI_CTRL_SEGMENTS:
        return emit_segments_or_radio(b, ctrl_rect, ctrl, 0);
    case Z52_UI_CTRL_RADIO:
        return emit_segments_or_radio(b, ctrl_rect, ctrl, 1);
    case Z52_UI_CTRL_SLIDER:
        return emit_slider(b, ctrl_rect, ctrl, 0);
    case Z52_UI_CTRL_BIDIR:
        return emit_slider(b, ctrl_rect, ctrl, 1);
    case Z52_UI_CTRL_TOGGLE:
        return emit_toggle(b, ctrl_rect, ctrl);
    case Z52_UI_CTRL_SUBPAGE:
        return emit_subpage_chevron(b, ctrl_rect, ctrl);
    default:
        return Z52_VG_ERR_BAD_CMD;
    }
}
