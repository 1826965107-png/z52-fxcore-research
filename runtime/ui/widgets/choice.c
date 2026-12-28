#include "z52_widgets.h"

/*
 * Pure read-only Choice Widget (UI v4 Phase 3A-1).
 * Uses per-frame PageBinding config, propagates int commit status, and supports
 * both root (CLOSE on pick) and nested (POP on pick) navigation cleanly.
 * ZERO writable .data/.bss, ZERO heap, ZERO libc, ZERO firmware window offsets.
 */

static uint32_t choice_clamped_val(const z52_widget_choice_t *w) {
    if (!w || w->option_count == 0u) return 0u;
    uint32_t v = w->get_value ? w->get_value() : 0u;
    return (v < w->option_count) ? v : 0u;
}

static int choice_on_enter(z52_view_stack_t *vs, z52_view_frame_t *frame, const void *cfg) {
    (void)vs;
    const z52_widget_choice_t *w = (const z52_widget_choice_t *)cfg;
    if (!frame || !w) return Z52_VIEW_ERR_ARG;
    uint32_t cur = choice_clamped_val(w);
    z52_view_frame_set_list(frame, (uint16_t)w->option_count, (uint16_t)cur, (w->option_count > 0u) ? (cur + 1u) : 0u, 0u);
    return Z52_VIEW_OK;
}

static z52_view_result_t choice_on_event(
    const z52_view_stack_t *vs, const z52_view_frame_t *frame,
    const z52_ui_action_t *act, const void *cfg) {
    const z52_widget_choice_t *w = (const z52_widget_choice_t *)cfg;
    z52_view_result_t r = {0};
    if (!frame || !act) return r;
    if (act->kind == Z52_UI_ACT_CONFIRM || act->kind == Z52_UI_ACT_MOVE_RIGHT) {
        if (!w || w->option_count == 0u || frame->row >= w->option_count) {
            r.op = Z52_VIEW_RES_CONSUMED;
            return r;
        }
        uint8_t nav = (vs && vs->depth > 1u) ? Z52_NAV_POP : Z52_NAV_CLOSE;
        const z52_page_binding_t *b = z52_view_frame_binding(frame);
        if (b && b->commit_nav != Z52_NAV_DEFAULT) {
            nav = b->commit_nav;
        }
        if (w->confirm_prompt.en && w->confirm_prompt.en[0] != '\0') {
            uint32_t lang = z52_ui_ram()->active_lang;
            z52_ui_confirm_set_prompt(z52_ui_tr(&w->confirm_prompt, lang));
            r.op         = Z52_VIEW_RES_BEGIN_CONFIRM;
            r.post_nav   = nav;
            r.param      = (uint32_t)frame->row;
            r.item_id    = (uint32_t)frame->row + 1u;
            r.value      = (int32_t)frame->row;
            r.dirty_mask = Z52_VIEW_DIRTY_ROW;
            return r;
        }
        r.op         = Z52_VIEW_RES_COMMIT;
        r.post_nav   = nav;
        r.item_id    = (uint32_t)frame->row + 1u;
        r.value      = (int32_t)frame->row;
        r.dirty_mask = Z52_VIEW_DIRTY_ROW;
        return r;
    }
    r.op = Z52_VIEW_RES_DEFAULT;
    return r;
}

static int choice_on_commit(
    const z52_view_frame_t *frame, z52_view_commit_t *commit, const void *cfg) {
    (void)frame;
    const z52_widget_choice_t *w = (const z52_widget_choice_t *)cfg;
    if (!w || !commit || commit->row >= w->option_count) return Z52_COMMIT_ERR_REJECTED;
    if (w->on_pick) {
        return w->on_pick(commit->row);
    }
    return Z52_COMMIT_OK;
}

static const char *choice_format_row(
    const z52_view_stack_t *vs, const z52_view_frame_t *frame,
    uint32_t row, uint32_t lang, char *buf, uint32_t cap, const void *cfg) {
    (void)vs;
    (void)frame;
    (void)buf;
    (void)cap;
    const z52_widget_choice_t *w = (const z52_widget_choice_t *)cfg;
    if (!w || !w->options || row >= w->option_count) return "";
    return z52_ui_tr(&w->options[row], lang);
}

static uint8_t choice_get_row_bar(uint32_t row, const void *cfg, z52_ui_row_bar_t *out) {
    const z52_widget_choice_t *w = (const z52_widget_choice_t *)cfg;
    if (!w || !w->row_bars || !out || row >= w->option_count) return 0u;
    *out = w->row_bars[row];
    return (out->mode != Z52_UI_BAR_NONE) ? 1u : 0u;
}

static void choice_build_snapshot(
    const z52_view_stack_t *vs, const z52_view_frame_t *frame,
    uint32_t lang, const void *cfg, z52_ui_view_snapshot_t *out) {
    const z52_widget_choice_t *w = (const z52_widget_choice_t *)cfg;
    uint32_t cur = choice_clamped_val(w);
    uint8_t caps = Z52_UI_CAP_STAY_ON_PICK;
    if (vs && vs->depth > 1u) {
        caps |= Z52_UI_CAP_BACK;
    }
    if (!w || w->option_count == 0u) {
        caps |= Z52_UI_CAP_READONLY;
    }
    out->title           = w ? z52_ui_tr(&w->title, lang) : "";
    out->subtitle        = NULL;
    out->row_count       = w ? (uint16_t)w->option_count : 0u;
    out->cursor          = frame ? frame->row : (uint16_t)cur;
    out->checked_row     = (w && w->option_count > 0u) ? (int32_t)cur : -1;
    out->input_caps      = caps;
    out->show_chevrons   = 0u;
    out->all_disabled    = (w && w->option_count > 0u) ? 0u : 1u;
    out->format_row      = choice_format_row;
    out->is_row_disabled = NULL;
    out->get_row_bar     = (w && w->row_bars) ? choice_get_row_bar : NULL;
    out->row_cfg         = cfg;
}

const char *z52_widget_choice_parent_value(const void *cfg, uint32_t lang, char *buf, uint32_t cap) {
    (void)buf;
    (void)cap;
    const z52_widget_choice_t *w = (const z52_widget_choice_t *)cfg;
    if (!w || w->option_count == 0u) return "";
    uint32_t cur = choice_clamped_val(w);
    if (w->get_short_label) {
        const char *dyn = w->get_short_label(cur);
        if (dyn && dyn[0] != '\0') return dyn;
    }
    if (w->short_options) return z52_ui_tr(&w->short_options[cur], lang);
    if (w->options) return z52_ui_tr(&w->options[cur], lang);
    return "";
}

const z52_widget_page_t k_z52_widget_choice_page = {
    .base = {
        .flags            = Z52_VIEW_PAGE_F_IMMEDIATE,
        .viewport_rows    = 6u,
        .on_enter         = choice_on_enter,
        .on_pause         = NULL,
        .on_resume        = NULL,
        .on_exit          = NULL,
        .on_refresh       = NULL,
        .on_event         = choice_on_event,
        .on_preview       = NULL,
        .on_cancel        = NULL,
        .on_commit        = choice_on_commit,
        .on_retry_save    = NULL,
        .get_state_ver    = NULL,
        .resolve_item_row = NULL,
    },
    .build_snapshot = choice_build_snapshot,
};
