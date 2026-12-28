#include "z52_widgets.h"

/*
 * Pure read-only Dynamic Scrolling List Widget (UI v4 Phase 3A-1).
 * Used for 16-slot Photo LUT / Video LUT / Shutter Sound selectors (root or nested in Panel).
 * ZERO writable .data/.bss, ZERO heap, ZERO libc, ZERO firmware window offsets.
 */

static int list_on_enter(z52_view_stack_t *vs, z52_view_frame_t *frame, const void *cfg) {
    (void)vs;
    const z52_widget_list_t *w = (const z52_widget_list_t *)cfg;
    if (!frame || !w) return Z52_VIEW_ERR_ARG;
    if (w->on_open) {
        w->on_open();
    }
    z52_ui_shared_ram_t *r = z52_ui_ram();
    uint16_t cnt = (uint16_t)((r->count <= w->capacity) ? r->count : w->capacity);
    uint16_t cur = (cnt > 0u && r->cursor < cnt) ? (uint16_t)r->cursor : 0u;
    uint32_t item_id = (cnt > 0u && cur < sizeof(r->slots)) ? ((uint32_t)r->slots[cur] + 1u) : 0u;
    z52_view_frame_set_list(frame, cnt, cur, item_id, 0u);
    return Z52_VIEW_OK;
}

static z52_view_result_t list_on_event(
    const z52_view_stack_t *vs, const z52_view_frame_t *frame,
    const z52_ui_action_t *act, const void *cfg) {
    (void)cfg;
    z52_view_result_t r = {0};
    if (!frame || !act) return r;
    if (act->kind == Z52_UI_ACT_CONFIRM || act->kind == Z52_UI_ACT_MOVE_RIGHT) {
        if (frame->item_count == 0u || frame->row >= frame->item_count) {
            r.op = Z52_VIEW_RES_CONSUMED;
            return r;
        }
        uint8_t nav = (vs && vs->depth > 1u) ? Z52_NAV_POP : Z52_NAV_CLOSE;
        const z52_page_binding_t *b = z52_view_frame_binding(frame);
        if (b && b->commit_nav != Z52_NAV_DEFAULT) {
            nav = b->commit_nav;
        }
        r.op         = Z52_VIEW_RES_COMMIT;
        r.post_nav   = nav;
        r.item_id    = frame->selected_item_id;
        r.value      = (int32_t)frame->row;
        r.dirty_mask = Z52_VIEW_DIRTY_ROW;
        return r;
    }
    r.op = Z52_VIEW_RES_DEFAULT;
    return r;
}

static int list_on_commit(
    const z52_view_frame_t *frame, z52_view_commit_t *commit, const void *cfg) {
    (void)frame;
    const z52_widget_list_t *w = (const z52_widget_list_t *)cfg;
    if (!w || !commit) return Z52_COMMIT_ERR_REJECTED;
    if (w->on_pick) {
        return w->on_pick(commit->row);
    }
    return Z52_COMMIT_OK;
}

static const z52_bilingual_text_t k_str_list_active = { "当前", "Active" };
static const z52_bilingual_text_t k_str_list_err    = { "槽位不可用", "Slot unavailable" };

static int32_t list_find_active_row(const z52_widget_list_t *w, uint16_t cnt) {
    if (!w || cnt == 0u || !w->get_value) return -1;
    uint32_t active = w->get_value();
    const z52_ui_shared_ram_t *r = z52_ui_ram();
    uint32_t limit = (cnt < (uint16_t)sizeof(r->slots)) ? (uint32_t)cnt : (uint32_t)sizeof(r->slots);
    for (uint32_t i = 0u; i < limit; i++) {
        if ((uint32_t)r->slots[i] == active) {
            return (int32_t)i;
        }
    }
    return -1;
}

static const char *list_format_row(
    const z52_view_stack_t *vs, const z52_view_frame_t *frame,
    uint32_t row, uint32_t lang, char *buf, uint32_t cap, const void *cfg) {
    (void)vs;
    (void)frame;
    (void)buf;
    (void)cap;
    const z52_widget_list_t *w = (const z52_widget_list_t *)cfg;
    if (!w) return "";
    if (w->get_option_label) {
        const char *lbl = w->get_option_label(row);
        if (lbl && lbl[0] != '\0') return lbl;
    }
    if (w->fallback_options && row < w->capacity) {
        return z52_ui_tr(&w->fallback_options[row], lang);
    }
    return "";
}

static const char *list_format_row_value(
    const z52_view_stack_t *vs, const z52_view_frame_t *frame,
    uint32_t row, uint32_t lang, char *buf, uint32_t cap, const void *cfg) {
    (void)buf;
    (void)cap;
    if (!vs || vs->depth <= 1u || !frame) return "";
    const z52_widget_list_t *w = (const z52_widget_list_t *)cfg;
    int32_t active_row = list_find_active_row(w, frame->item_count);
    if (active_row >= 0 && row == (uint32_t)active_row) {
        return z52_ui_tr(&k_str_list_active, lang);
    }
    return "";
}

static void list_build_snapshot(
    const z52_view_stack_t *vs, const z52_view_frame_t *frame,
    uint32_t lang, const void *cfg, z52_ui_view_snapshot_t *out) {
    const z52_widget_list_t *w = (const z52_widget_list_t *)cfg;
    uint16_t cnt = frame ? frame->item_count : 0u;
    uint16_t cur = frame ? frame->row : 0u;
    int32_t active_row = list_find_active_row(w, cnt);
    uint8_t caps = Z52_UI_CAP_STAY_ON_PICK;
    if (vs && vs->depth > 1u) {
        caps |= Z52_UI_CAP_BACK;
    }
    if (cnt == 0u) {
        caps |= Z52_UI_CAP_READONLY;
    }
    out->title           = w ? z52_ui_tr(&w->title, lang) : "";
    if (vs && frame && vs->status_page_gen == frame->page_gen && vs->status_severity != Z52_STATUS_NONE) {
        out->subtitle = z52_ui_tr(&k_str_list_err, lang);
    } else if (w && w->get_subtitle) {
        z52_ui_shared_ram_t *r = z52_ui_ram();
        const char *sub = w->get_subtitle(lang, r->subtitle_buf, sizeof(r->subtitle_buf));
        out->subtitle = (sub && sub[0] != '\0') ? sub : NULL;
    } else {
        out->subtitle = NULL;
    }
    out->row_count       = cnt;
    out->cursor          = cur;
    out->checked_row     = active_row;
    out->input_caps      = caps;
    out->show_chevrons   = 0u;
    out->all_disabled    = (cnt == 0u) ? 1u : 0u;
    out->format_row       = list_format_row;
    out->format_row_value = (vs && vs->depth > 1u) ? list_format_row_value : NULL;
    out->is_row_disabled  = NULL;
    out->get_row_control  = NULL;
    out->row_cfg          = cfg;
}

const char *z52_widget_list_parent_value(const void *cfg, uint32_t lang, char *buf, uint32_t cap) {
    (void)buf;
    (void)cap;
    const z52_widget_list_t *w = (const z52_widget_list_t *)cfg;
    if (!w) return "";
    uint32_t val = w->get_value ? w->get_value() : 0u;
    if (w->get_short_label) {
        const char *dyn = w->get_short_label(val);
        if (dyn && dyn[0] != '\0') return dyn;
    }
    if (w->fallback_shorts && val < w->capacity) {
        return z52_ui_tr(&w->fallback_shorts[val], lang);
    }
    return "";
}

const z52_widget_page_t k_z52_widget_list_page = {
    .base = {
        .flags            = Z52_VIEW_PAGE_F_IMMEDIATE,
        .viewport_rows    = 6u,
        .on_enter         = list_on_enter,
        .on_pause         = NULL,
        .on_resume        = NULL,
        .on_exit          = NULL,
        .on_refresh       = NULL,
        .on_event         = list_on_event,
        .on_preview       = NULL,
        .on_cancel        = NULL,
        .on_commit        = list_on_commit,
        .on_retry_save    = NULL,
        .get_state_ver    = NULL,
        .resolve_item_row = NULL,
    },
    .build_snapshot = list_build_snapshot,
};
