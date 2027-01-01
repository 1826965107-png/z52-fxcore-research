#include "z52_widgets.h"

/*
 * Pure read-only Multi-Row Parameter Panel Widget (UI v4 Phase 3A-1).
 *
 * Supports all 7 declarative row controls:
 *   STEPPER / RADIO / TOGGLE / SUBPAGE / NUMBER / ACTION / INFO
 *
 * Unified v4 interaction & editing protocol:
 *   - Unified visible_if row mapping shared across display, touch, edit, and commit.
 *   - Stable row_id focus restoration when rows hide/unhide or after child pop.
 *   - All-disabled / empty panels allow ONLY Back & reading (never fabricate selection).
 *   - Browse mode:
 *       LEFT            -> pop nested page or return to native parent menu
 *       UP / DOWN       -> move cursor across focusable enabled rows (skip INFO & disabled)
 *       OK / RIGHT      -> enter staged edit (STEPPER/RADIO/NUMBER), flip TOGGLE,
 *                          trigger/confirm ACTION, or push SUBPAGE binding
 *       MAIN/SUB DIAL   -> 1st click enters staged edit + steps 1 unit ONCE (0 commits!)
 *   - Active edit mode (Z52_VIEW_EDIT_NUMBER on STEPPER/RADIO/NUMBER):
 *       LEFT / RIGHT / DIAL -> update staged draft + optional on_preview (0 writes)
 *       UP / DOWN       -> locked on actively edited row
 *       OK              -> commit ONCE if changed (0 writes if unchanged) -> browse mode
 *       BACK / MENU     -> call idempotent on_cancel, 0 writes -> browse mode
 *
 * ZERO writable .data/.bss, ZERO heap, ZERO libc, ZERO firmware window offsets.
 */

/* Compact page-scoped instance allocated in ui_pool page_arena when Z52_BIND_F_USES_UI_POOL is set */
typedef struct z52_panel_page_inst {
    uint32_t magic;
    uint32_t visible_count;
    uint32_t focused_row_id;
} z52_panel_page_inst_t;

#define Z52_PANEL_INST_MAGIC 0x5A35504Eu /* "Z5PN" */

/* All Chinese characters verified in C1.20 face[2] cmap & fit within 408px right-aligned footer */
static const z52_bilingual_text_t k_str_panel_hint_edit = {
    "←→调节 [OK]存 [MENU]取消",
    "[OK]Set [MENU]Cancel",
};
static const z52_bilingual_text_t k_str_panel_hint_val_only = {
    "仅调值 [OK]存 [MENU]取消",
    "Value only [MENU]Back",
};
static const z52_bilingual_text_t k_str_panel_hint_save_fail = {
    "保存失败  [OK] 重试",
    "Save fail  [OK] Retry",
};
static const z52_bilingual_text_t k_str_panel_hint_err = {
    "应用失败",
    "Apply failed",
};
static const z52_bilingual_text_t k_str_panel_hint_oom = {
    "内存不足",
    "Out of memory",
};
static const z52_bilingual_text_t k_str_panel_hint_busy = {
    "正在处理中",
    "Busy",
};
static const z52_bilingual_text_t k_str_panel_hint_browse = {
    "← 返回  [OK] 编辑",
    "L Back  [OK] Edit",
};
static const z52_bilingual_text_t k_str_panel_hint_open = {
    "← 返回  [OK] 进入",
    "L Back  [OK] Open",
};
static const z52_bilingual_text_t k_str_panel_hint_toggle = {
    "← 返回  [OK] 切换",
    "L Back  [OK] Toggle",
};
static const z52_bilingual_text_t k_str_panel_hint_action = {
    "← 返回  [OK] 执行",
    "L Back  [OK] Run",
};
static const z52_bilingual_text_t k_str_panel_hint_back_only = {
    "← 返回",
    "L Back",
};

static uint32_t row_stable_id(const z52_panel_row_desc_t *rd, uint32_t abs_idx) {
    return (rd && rd->row_id != 0u) ? rd->row_id : (abs_idx + 1u);
}

static uint8_t row_is_visible(const z52_panel_row_desc_t *rd) {
    return (!rd || !rd->is_visible || rd->is_visible()) ? 1u : 0u;
}

static uint8_t row_is_disabled(const z52_panel_row_desc_t *rd) {
    if (!rd) return 1u;
    if (rd->kind == Z52_PANEL_ROW_INFO) return 1u;
    if (rd->is_disabled && rd->is_disabled()) return 1u;
    if (rd->is_enabled && !rd->is_enabled()) return 1u;
    return 0u;
}

static uint32_t panel_visible_count(const z52_widget_panel_t *w) {
    if (!w || !w->rows) return 0u;
    uint32_t vis = 0u;
    for (uint32_t i = 0u; i < w->row_count && vis < Z52_UI_MAX_ROWS; i++) {
        if (row_is_visible(&w->rows[i])) {
            vis++;
        }
    }
    return vis;
}

static const z52_panel_row_desc_t *panel_map_visible_row(
    const z52_widget_panel_t *w, uint32_t vis_row, uint32_t *out_abs_idx) {
    if (!w || !w->rows) return NULL;
    uint32_t vis = 0u;
    for (uint32_t i = 0u; i < w->row_count && vis < Z52_UI_MAX_ROWS; i++) {
        if (!row_is_visible(&w->rows[i])) continue;
        if (vis == vis_row) {
            if (out_abs_idx) *out_abs_idx = i;
            return &w->rows[i];
        }
        vis++;
    }
    return NULL;
}

static const z52_panel_row_desc_t *panel_find_row_by_id(
    const z52_widget_panel_t *w, uint32_t item_id) {
    if (!w || !w->rows || item_id == 0u) return NULL;
    for (uint32_t i = 0u; i < w->row_count; i++) {
        if (row_stable_id(&w->rows[i], i) == item_id) {
            return &w->rows[i];
        }
    }
    return NULL;
}

static const z52_panel_row_desc_t *panel_resolve_visible_row_checked(
    const z52_widget_panel_t *w, uint32_t vis_row, uint32_t expected_item_id) {
    uint32_t abs_idx = 0u;
    const z52_panel_row_desc_t *rd = panel_map_visible_row(w, vis_row, &abs_idx);
    if (!rd) return NULL;
    if (expected_item_id != 0u && row_stable_id(rd, abs_idx) != expected_item_id) {
        return NULL;
    }
    return rd;
}

static int panel_find_nearest_focusable(
    const z52_widget_panel_t *w, uint32_t vis_count, uint32_t prefer_row, uint32_t *out_row) {
    if (!w || vis_count == 0u) return 0;
    uint32_t start = (prefer_row < vis_count) ? prefer_row : (vis_count - 1u);
    for (uint32_t off = 0u; off < vis_count; off++) {
        if (start + off < vis_count) {
            const z52_panel_row_desc_t *rd = panel_map_visible_row(w, start + off, NULL);
            if (rd && !row_is_disabled(rd)) {
                if (out_row) *out_row = start + off;
                return 1;
            }
        }
        if (off > 0u && start >= off) {
            const z52_panel_row_desc_t *rd = panel_map_visible_row(w, start - off, NULL);
            if (rd && !row_is_disabled(rd)) {
                if (out_row) *out_row = start - off;
                return 1;
            }
        }
    }
    return 0;
}

static void sync_panel_instance(
    const z52_view_stack_t *vs, const z52_view_frame_t *frame, const z52_widget_panel_t *w) {
    if (!vs || !frame || !w) return;
    z52_panel_page_inst_t *inst = (z52_panel_page_inst_t *)z52_view_page_get_instance(vs, frame);
    if (!inst || inst->magic != Z52_PANEL_INST_MAGIC) return;
    inst->visible_count  = panel_visible_count(w);
    inst->focused_row_id = frame->selected_item_id;
}

static uint32_t row_cur_val(const z52_panel_row_desc_t *rd) {
    if (!rd || rd->count == 0u) return 0u;
    uint32_t v = rd->get_val ? rd->get_val() : 0u;
    return (v < rd->count) ? v : 0u;
}

static int32_t row_cur_i32(const z52_panel_row_desc_t *rd) {
    if (!rd) return 0;
    int32_t v = rd->get_i32 ? rd->get_i32() : rd->min_val;
    if (v < rd->min_val) v = rd->min_val;
    if (v > rd->max_val) v = rd->max_val;
    return v;
}

static int panel_is_editing_any(const z52_view_stack_t *vs, const z52_view_frame_t *frame) {
    return vs && frame &&
           vs->edit.mode == Z52_VIEW_EDIT_NUMBER &&
           vs->edit.page_gen == frame->page_gen;
}

static int panel_is_editing_row(
    const z52_view_stack_t *vs, const z52_view_frame_t *frame,
    uint32_t vis_row, const z52_panel_row_desc_t *rd, uint32_t abs_idx) {
    if (!panel_is_editing_any(vs, frame) || vs->edit.target_row != vis_row) {
        return 0;
    }
    if (vs->edit.target_item_id != 0u && rd && row_stable_id(rd, abs_idx) != vs->edit.target_item_id) {
        return 0;
    }
    return 1;
}

static uint32_t row_display_val(
    const z52_view_stack_t *vs, const z52_view_frame_t *frame,
    uint32_t vis_row, const z52_panel_row_desc_t *rd, uint32_t abs_idx) {
    if (!rd || rd->count == 0u) return 0u;
    if (panel_is_editing_row(vs, frame, vis_row, rd, abs_idx)) {
        int32_t v = vs->edit.staged_val;
        if (v < 0) v = 0;
        if (v >= (int32_t)rd->count) v = (int32_t)rd->count - 1;
        return (uint32_t)v;
    }
    return row_cur_val(rd);
}

static int32_t row_display_i32(
    const z52_view_stack_t *vs, const z52_view_frame_t *frame,
    uint32_t vis_row, const z52_panel_row_desc_t *rd, uint32_t abs_idx) {
    if (!rd) return 0;
    if (panel_is_editing_row(vs, frame, vis_row, rd, abs_idx)) {
        return vs->edit.staged_val;
    }
    return row_cur_i32(rd);
}

static int panel_on_enter(z52_view_stack_t *vs, z52_view_frame_t *frame, const void *cfg) {
    const z52_widget_panel_t *w = (const z52_widget_panel_t *)cfg;
    if (!frame || !w) return Z52_VIEW_ERR_ARG;

    const z52_page_binding_t *b = z52_view_frame_binding(frame);
    if (b && (b->flags & Z52_BIND_F_USES_UI_POOL) != 0u) {
        z52_panel_page_inst_t *inst = (z52_panel_page_inst_t *)z52_view_page_alloc(
            vs, frame, (uint32_t)sizeof(z52_panel_page_inst_t), 8u);
        if (!inst) {
            return Z52_VIEW_ERR_OOM;
        }
        inst->magic = Z52_PANEL_INST_MAGIC;
        if (z52_view_page_set_instance(vs, frame, inst, (uint32_t)sizeof(*inst)) != Z52_UI_MEM_OK) {
            return Z52_VIEW_ERR_OOM;
        }
    }

    uint32_t vis_cnt = panel_visible_count(w);
    uint32_t focus_row = 0u;
    int has_focus = panel_find_nearest_focusable(w, vis_cnt, 0u, &focus_row);
    uint32_t abs_idx = 0u;
    const z52_panel_row_desc_t *rd = has_focus ? panel_map_visible_row(w, focus_row, &abs_idx) : NULL;
    uint32_t sel_id = rd ? row_stable_id(rd, abs_idx) : 0u;
    z52_view_frame_set_list(frame, (uint16_t)vis_cnt, (uint16_t)focus_row, sel_id, 0u);
    if (!has_focus) {
        frame->flags |= Z52_VIEW_FRAME_F_ALL_DISABLED;
    } else {
        frame->flags &= (uint16_t)~Z52_VIEW_FRAME_F_ALL_DISABLED;
    }
    sync_panel_instance(vs, frame, w);
    return Z52_VIEW_OK;
}

static void panel_on_resume(z52_view_stack_t *vs, z52_view_frame_t *frame, const void *cfg) {
    const z52_widget_panel_t *w = (const z52_widget_panel_t *)cfg;
    if (!frame || !w) return;
    uint32_t vis_cnt = panel_visible_count(w);
    frame->item_count = (uint16_t)vis_cnt;
    uint32_t dummy = 0u;
    if (!panel_find_nearest_focusable(w, vis_cnt, frame->row, &dummy)) {
        frame->flags |= Z52_VIEW_FRAME_F_ALL_DISABLED;
    } else {
        frame->flags &= (uint16_t)~Z52_VIEW_FRAME_F_ALL_DISABLED;
    }
    sync_panel_instance(vs, frame, w);
}

static int panel_resolve_item_row(
    const z52_view_frame_t *frame, uint32_t item_id,
    uint32_t *out_row, uint32_t *out_count, const void *cfg) {
    const z52_widget_panel_t *w = (const z52_widget_panel_t *)cfg;
    if (!w) {
        if (out_count) *out_count = 0u;
        return 0;
    }
    uint32_t vis_cnt = panel_visible_count(w);
    if (out_count) *out_count = vis_cnt;
    if (vis_cnt == 0u) return 0;

    /* 1. Exact match by stable row_id if still visible & focusable */
    if (item_id != 0u) {
        for (uint32_t v = 0u; v < vis_cnt; v++) {
            uint32_t abs_idx = 0u;
            const z52_panel_row_desc_t *rd = panel_map_visible_row(w, v, &abs_idx);
            if (rd && row_stable_id(rd, abs_idx) == item_id && !row_is_disabled(rd)) {
                if (out_row) *out_row = v;
                return 1;
            }
        }
    }
    /* 2. Target disappeared or became disabled -> provide nearest focusable row, return 0 (not exact match) */
    uint32_t nearest = 0u;
    if (panel_find_nearest_focusable(w, vis_cnt, frame ? frame->row : 0u, &nearest)) {
        if (out_row) *out_row = nearest;
    }
    return 0;
}

static z52_view_result_t panel_on_event(
    const z52_view_stack_t *vs, const z52_view_frame_t *frame,
    const z52_ui_action_t *act, const void *cfg) {
    const z52_widget_panel_t *w = (const z52_widget_panel_t *)cfg;
    z52_view_result_t r = {0};
    if (!frame || !act) return r;

    if (act->kind == Z52_UI_ACT_CONFIRM || act->kind == Z52_UI_ACT_MOVE_RIGHT || act->kind == Z52_UI_ACT_ADJUST) {
        uint32_t abs_idx = 0u;
        const z52_panel_row_desc_t *rd = panel_map_visible_row(w, frame->row, &abs_idx);
        if (!rd || row_is_disabled(rd)) {
            r.op = Z52_VIEW_RES_CONSUMED;
            r.dirty_mask = Z52_VIEW_DIRTY_STATUS;
            return r;
        }
        uint32_t sid = row_stable_id(rd, abs_idx);
        ((z52_view_frame_t *)frame)->selected_item_id = sid;

        if (rd->kind == Z52_PANEL_ROW_SUBPAGE) {
            if (rd->sub_binding &&
                (act->kind == Z52_UI_ACT_CONFIRM || act->kind == Z52_UI_ACT_MOVE_RIGHT)) {
                r.op           = Z52_VIEW_RES_PUSH;
                r.next_binding = rd->sub_binding;
                r.dirty_mask   = Z52_VIEW_DIRTY_FULL | Z52_VIEW_DIRTY_TITLE;
                return r;
            }
            r.op = Z52_VIEW_RES_CONSUMED;
            return r;
        }

        if (rd->kind == Z52_PANEL_ROW_ACTION) {
            if (act->kind == Z52_UI_ACT_ADJUST) {
                r.op = Z52_VIEW_RES_CONSUMED;
                return r;
            }
            if (rd->is_busy && rd->is_busy()) {
                /* Block duplicate confirm / execution while busy */
                if (vs) {
                    z52_view_set_status((z52_view_stack_t *)vs, frame->page_gen, Z52_STATUS_WARN, 1);
                }
                r.op = Z52_VIEW_RES_CONSUMED;
                r.dirty_mask = Z52_VIEW_DIRTY_STATUS;
                return r;
            }
            if (rd->confirm_prompt.en && rd->confirm_prompt.en[0] != '\0') {
                uint32_t lang = z52_ui_ram()->active_lang;
                z52_ui_confirm_set_prompt(z52_ui_tr(&rd->confirm_prompt, lang));
                r.op         = Z52_VIEW_RES_BEGIN_CONFIRM;
                r.post_nav   = Z52_NAV_STAY;
                r.param      = abs_idx;
                r.item_id    = sid;
                r.value      = 1;
                r.dirty_mask = Z52_VIEW_DIRTY_ROW | Z52_VIEW_DIRTY_STATUS;
                return r;
            }
            r.op         = Z52_VIEW_RES_COMMIT;
            r.post_nav   = Z52_NAV_STAY;
            r.param      = abs_idx;
            r.item_id    = sid;
            r.value      = 1;
            r.dirty_mask = Z52_VIEW_DIRTY_FULL | Z52_VIEW_DIRTY_STATUS;
            return r;
        }

        if (rd->kind == Z52_PANEL_ROW_TOGGLE) {
            r.op         = Z52_VIEW_RES_COMMIT;
            r.post_nav   = Z52_NAV_STAY;
            r.item_id    = sid;
            r.value      = (act->kind == Z52_UI_ACT_ADJUST) ? (int32_t)act->delta : 1;
            r.dirty_mask = Z52_VIEW_DIRTY_FULL;
            return r;
        }

        if (rd->kind == Z52_PANEL_ROW_NUMBER) {
            r.op            = Z52_VIEW_RES_BEGIN_EDIT;
            r.post_nav      = Z52_NAV_STAY;
            r.edit_flags    = rd->previewable ? Z52_EDIT_F_PREVIEWABLE : Z52_EDIT_F_NONE;
            r.initial_delta = (act->kind == Z52_UI_ACT_ADJUST) ? act->delta : 0;
            r.item_id       = sid;
            r.value         = row_cur_i32(rd);
            r.min_val       = rd->min_val;
            r.max_val       = (rd->max_val >= rd->min_val) ? rd->max_val : rd->min_val;
            r.step          = (rd->step > 0) ? rd->step : 1;
            r.dirty_mask    = Z52_VIEW_DIRTY_FULL;
            return r;
        }

        /* STEPPER / RADIO row: OK/RIGHT enters edit (delta=0), Dial 1st-click enters edit + steps ONCE! */
        if (rd->count >= 2u) {
            uint8_t eflags = rd->previewable ? Z52_EDIT_F_PREVIEWABLE : Z52_EDIT_F_NONE;
            if (rd->kind == Z52_PANEL_ROW_RADIO) {
                eflags |= Z52_EDIT_F_CYCLIC;
            }
            r.op            = Z52_VIEW_RES_BEGIN_EDIT;
            r.post_nav      = Z52_NAV_STAY;
            r.edit_flags    = eflags;
            r.initial_delta = (act->kind == Z52_UI_ACT_ADJUST) ? act->delta : 0;
            r.item_id       = sid;
            r.value         = (int32_t)row_cur_val(rd);
            r.min_val       = 0;
            r.max_val       = (int32_t)rd->count - 1;
            r.step          = 1;
            r.dirty_mask    = Z52_VIEW_DIRTY_FULL;
            return r;
        }
        r.op = Z52_VIEW_RES_CONSUMED;
        return r;
    }

    r.op = Z52_VIEW_RES_DEFAULT;
    return r;
}

static int panel_on_preview(
    const z52_view_frame_t *frame, uint32_t row, uint32_t item_id,
    int32_t draft_val, uint32_t edit_gen, const void *cfg) {
    (void)frame;
    const z52_widget_panel_t *w = (const z52_widget_panel_t *)cfg;
    const z52_panel_row_desc_t *rd = panel_resolve_visible_row_checked(w, row, item_id);
    if (!rd) return -1;
    if (!rd->on_preview) return 0;
    return rd->on_preview(draft_val, edit_gen);
}

static void panel_on_cancel(
    const z52_view_frame_t *frame, uint32_t row, uint32_t item_id,
    uint32_t edit_gen, const void *cfg) {
    (void)frame;
    const z52_widget_panel_t *w = (const z52_widget_panel_t *)cfg;
    /* Look up by stable row_id across all rows so even a newly-hidden row ALWAYS cancels its preview! */
    const z52_panel_row_desc_t *rd = (item_id != 0u)
        ? panel_find_row_by_id(w, item_id)
        : panel_map_visible_row(w, row, NULL);
    if (rd && rd->on_cancel) {
        rd->on_cancel(edit_gen);
    }
}

static int panel_on_commit(
    const z52_view_frame_t *frame, z52_view_commit_t *commit, const void *cfg) {
    (void)frame;
    const z52_widget_panel_t *w = (const z52_widget_panel_t *)cfg;
    if (!w || !commit) return Z52_COMMIT_ERR_REJECTED;
    const z52_panel_row_desc_t *rd = panel_resolve_visible_row_checked(w, commit->row, commit->item_id);
    if (!rd || row_is_disabled(rd)) return Z52_COMMIT_ERR_REJECTED;
    if (rd->kind == Z52_PANEL_ROW_SUBPAGE || rd->kind == Z52_PANEL_ROW_INFO) return Z52_COMMIT_OK;

    int rc = Z52_COMMIT_OK;
    if (rd->kind == Z52_PANEL_ROW_ACTION) {
        if (rd->is_busy && rd->is_busy()) return Z52_COMMIT_ERR_REJECTED;
        rc = rd->on_action ? rd->on_action() : Z52_COMMIT_OK;
    } else if (rd->kind == Z52_PANEL_ROW_NUMBER) {
        int32_t cur = row_cur_i32(rd);
        int32_t nxt = commit->value;
        if (nxt < rd->min_val) nxt = rd->min_val;
        if (nxt > rd->max_val) nxt = rd->max_val;
        if (nxt == cur) return Z52_COMMIT_OK;
        rc = rd->set_i32 ? rd->set_i32(nxt) : Z52_COMMIT_OK;
    } else {
        if (!rd->set_val || rd->count == 0u) return Z52_COMMIT_OK;
        uint32_t cur = row_cur_val(rd);
        uint32_t nxt = cur;
        if (commit->kind == Z52_VIEW_COMMIT_EDIT) {
            int32_t v = commit->value;
            if (v < 0) v = 0;
            if (v >= (int32_t)rd->count) v = (int32_t)rd->count - 1;
            nxt = (uint32_t)v;
        } else if (rd->kind == Z52_PANEL_ROW_TOGGLE) {
            nxt = cur ^ 1u;
        }
        if (nxt == cur) return Z52_COMMIT_OK;
        rc = rd->set_val(nxt);
    }
    if (rc == Z52_COMMIT_APPLIED_PENDING || rc == Z52_COMMIT_ERR_SAVE_FAILED) {
        commit->setting_key = rd->row_id;
        if (rd->get_state_ver) {
            commit->save_ver = rd->get_state_ver();
        }
    }
    return rc;
}

static int panel_on_retry_save(
    const z52_view_frame_t *frame, const z52_view_commit_t *commit, const void *cfg) {
    (void)frame;
    const z52_widget_panel_t *w = (const z52_widget_panel_t *)cfg;
    if (!w || !commit) return Z52_COMMIT_ERR_SAVE_FAILED;
    const z52_panel_row_desc_t *rd = panel_resolve_visible_row_checked(w, commit->row, commit->item_id);
    if (!rd || !rd->on_retry_save) return Z52_COMMIT_ERR_SAVE_FAILED;
    return rd->on_retry_save(commit->value);
}

static uint32_t panel_get_state_ver(
    const z52_view_frame_t *frame, uint32_t row, const void *cfg) {
    (void)frame;
    const z52_widget_panel_t *w = (const z52_widget_panel_t *)cfg;
    const z52_panel_row_desc_t *rd = panel_map_visible_row(w, row, NULL);
    return (rd && rd->get_state_ver) ? rd->get_state_ver() : 0u;
}

static const char *panel_format_row(
    const z52_view_stack_t *vs, const z52_view_frame_t *frame,
    uint32_t row, uint32_t lang, char *buf, uint32_t cap, const void *cfg) {
    (void)vs;
    (void)frame;
    const z52_widget_panel_t *w = (const z52_widget_panel_t *)cfg;
    const z52_panel_row_desc_t *rd = panel_map_visible_row(w, row, NULL);
    if (!rd || !buf || cap == 0u) return "";
    z52_ui_strlcpy(buf, z52_ui_tr(&rd->label, lang), cap);
    return buf;
}

static const char *panel_format_row_value(
    const z52_view_stack_t *vs, const z52_view_frame_t *frame,
    uint32_t row, uint32_t lang, char *buf, uint32_t cap, const void *cfg) {
    const z52_widget_panel_t *w = (const z52_widget_panel_t *)cfg;
    uint32_t abs_idx = 0u;
    const z52_panel_row_desc_t *rd = panel_map_visible_row(w, row, &abs_idx);
    if (!rd || !buf || cap == 0u) return "";
    buf[0] = '\0';

    if (rd->kind == Z52_PANEL_ROW_SUBPAGE || rd->kind == Z52_PANEL_ROW_INFO) {
        if (rd->get_value_label) {
            const char *vl = rd->get_value_label(lang, buf, cap);
            if (vl && vl != buf) z52_ui_strlcpy(buf, vl, cap);
        }
        return buf;
    }
    if (rd->kind == Z52_PANEL_ROW_ACTION) {
        if (rd->is_busy && rd->is_busy()) {
            z52_ui_strlcpy(buf, z52_ui_tr(&k_str_panel_hint_busy, lang), cap);
        } else if (rd->get_value_label) {
            const char *vl = rd->get_value_label(lang, buf, cap);
            if (vl && vl != buf) z52_ui_strlcpy(buf, vl, cap);
        }
        return buf;
    }
    if (rd->kind == Z52_PANEL_ROW_TOGGLE) {
        return "";
    }
    if (rd->kind == Z52_PANEL_ROW_NUMBER) {
        int32_t val = row_display_i32(vs, frame, row, rd, abs_idx);
        if (rd->format_num_val) {
            const char *formatted = rd->format_num_val(val, lang, buf, cap);
            if (formatted && formatted != buf) z52_ui_strlcpy(buf, formatted, cap);
            return buf;
        }
        int force_plus = (rd->min_val < 0 && rd->max_val > 0);
        z52_ui_fmt_i32(buf, cap, val, force_plus);
        if (rd->unit.en && rd->unit.en[0] != '\0') {
            z52_ui_strlcat(buf, z52_ui_tr(&rd->unit, lang), cap);
        }
        return buf;
    }

    uint32_t cur = row_display_val(vs, frame, row, rd, abs_idx);
    if (rd->value_labels && cur < rd->count) {
        z52_ui_strlcpy(buf, z52_ui_tr(&rd->value_labels[cur], lang), cap);
    }
    return buf;
}

static uint8_t panel_is_row_disabled(uint32_t row, const void *cfg) {
    const z52_widget_panel_t *w = (const z52_widget_panel_t *)cfg;
    uint32_t abs_idx = 0u;
    const z52_panel_row_desc_t *rd = panel_map_visible_row(w, row, &abs_idx);
    if (!rd) return 1u;
    const z52_view_stack_t *vs = z52_ui_view_stack();
    const z52_view_frame_t *top = z52_view_current(vs);
    if (panel_is_editing_any(vs, top) && !panel_is_editing_row(vs, top, row, rd, abs_idx)) {
        return 1u;
    }
    return row_is_disabled(rd);
}

static uint8_t panel_get_row_control(uint32_t row, const void *cfg, z52_ui_control_t *out) {
    const z52_widget_panel_t *w = (const z52_widget_panel_t *)cfg;
    uint32_t abs_idx = 0u;
    const z52_panel_row_desc_t *rd = panel_map_visible_row(w, row, &abs_idx);
    if (!rd || !out) return 0u;
    out->kind    = Z52_UI_CTRL_NONE;
    out->flags   = 0u;
    out->count   = 0u;
    out->_pad    = 0u;
    out->value   = 0;
    out->min_val = 0;
    out->max_val = 0;

    const z52_view_stack_t *vs = z52_ui_view_stack();
    const z52_view_frame_t *top = z52_view_current(vs);
    const int editing_any = panel_is_editing_any(vs, top);
    const int editing_row = panel_is_editing_row(vs, top, row, rd, abs_idx);
    const int dimmed      = (row_is_disabled(rd) || (editing_any && !editing_row)) ? 1 : 0;
    uint8_t flags         = dimmed ? Z52_UI_CTRL_F_DISABLED : 0u;
    if (editing_row) flags |= Z52_UI_CTRL_F_EDITING;

    if (rd->kind == Z52_PANEL_ROW_SUBPAGE) {
        out->kind  = Z52_UI_CTRL_SUBPAGE;
        out->flags = flags;
        out->count = 1u;
        return 1u;
    }
    if (rd->kind == Z52_PANEL_ROW_TOGGLE) {
        uint32_t cur = row_cur_val(rd);
        out->kind    = Z52_UI_CTRL_TOGGLE;
        out->flags   = flags;
        out->count   = 2u;
        out->value   = (cur != 0u) ? 1 : 0;
        out->min_val = 0;
        out->max_val = 1;
        return 1u;
    }
    if (rd->kind == Z52_PANEL_ROW_ACTION || rd->kind == Z52_PANEL_ROW_INFO) {
        return 0u;
    }
    if (rd->kind == Z52_PANEL_ROW_NUMBER) {
        int32_t cur = row_display_i32(vs, top, row, rd, abs_idx);
        if (cur <= rd->min_val) flags |= Z52_UI_CTRL_F_AT_MIN;
        if (cur >= rd->max_val) flags |= Z52_UI_CTRL_F_AT_MAX;
        out->kind    = (rd->min_val < 0 && rd->max_val > 0) ? Z52_UI_CTRL_BIDIR : Z52_UI_CTRL_SLIDER;
        out->flags   = flags;
        out->value   = cur;
        out->min_val = rd->min_val;
        out->max_val = rd->max_val;
        return 1u;
    }
    if (rd->count < 2u || rd->count > 8u) return 0u;
    uint32_t cur = row_display_val(vs, top, row, rd, abs_idx);
    if (rd->kind == Z52_PANEL_ROW_RADIO) {
        out->kind    = Z52_UI_CTRL_RADIO;
        out->flags   = flags;
        out->count   = rd->count;
        out->value   = (int32_t)cur;
        out->min_val = 0;
        out->max_val = (int32_t)rd->count - 1;
        return 1u;
    }
    if (cur == 0u) flags |= Z52_UI_CTRL_F_AT_MIN;
    if (cur + 1u >= rd->count) flags |= Z52_UI_CTRL_F_AT_MAX;
    out->kind    = Z52_UI_CTRL_SEGMENTS;
    out->flags   = flags;
    out->count   = rd->count;
    out->value   = (int32_t)(cur + 1u);
    out->min_val = 1;
    out->max_val = (int32_t)rd->count;
    return 1u;
}

static const char *select_panel_footer(
    const z52_view_stack_t *vs, const z52_view_frame_t *frame,
    const z52_widget_panel_t *w, uint32_t vis_cnt, int all_disabled, uint32_t lang) {
    /* Priority 1: Error / conflict / save-failed notice bound to current page_gen */
    if (vs && frame && vs->status_page_gen == frame->page_gen && vs->status_severity != Z52_STATUS_NONE) {
        if (vs->status_code == Z52_VIEW_ERR_OOM) {
            return z52_ui_tr(&k_str_panel_hint_oom, lang);
        }
        if (vs->status_code == Z52_COMMIT_ERR_SAVE_FAILED ||
            (panel_is_editing_any(vs, frame) && vs->edit.save_state == Z52_EDIT_SAVE_FAILED)) {
            return z52_ui_tr(&k_str_panel_hint_save_fail, lang);
        }
        if (vs->status_severity == Z52_STATUS_WARN) {
            return z52_ui_tr(&k_str_panel_hint_busy, lang);
        }
        return z52_ui_tr(&k_str_panel_hint_err, lang);
    }
    if (panel_is_editing_any(vs, frame) && vs->edit.save_state == Z52_EDIT_SAVE_FAILED) {
        return z52_ui_tr(&k_str_panel_hint_save_fail, lang);
    }

    /* Priority 2: Active edit hint (with preview-unavailable fallback) */
    if (panel_is_editing_any(vs, frame)) {
        if ((vs->edit.flags & Z52_EDIT_F_PREVIEW_UNAVAIL) != 0u) {
            return z52_ui_tr(&k_str_panel_hint_val_only, lang);
        }
        return z52_ui_tr(&k_str_panel_hint_edit, lang);
    }

    /* Priority 3: Disabled reason if focused row is disabled */
    if (w && frame && frame->row < vis_cnt) {
        const z52_panel_row_desc_t *rd = panel_map_visible_row(w, frame->row, NULL);
        if (rd && row_is_disabled(rd) && rd->disabled_reason.en && rd->disabled_reason.en[0] != '\0') {
            return z52_ui_tr(&rd->disabled_reason, lang);
        }
        if (all_disabled) {
            return z52_ui_tr(&k_str_panel_hint_back_only, lang);
        }
        if (rd) {
            if (rd->kind == Z52_PANEL_ROW_SUBPAGE) return z52_ui_tr(&k_str_panel_hint_open, lang);
            if (rd->kind == Z52_PANEL_ROW_TOGGLE)  return z52_ui_tr(&k_str_panel_hint_toggle, lang);
            if (rd->kind == Z52_PANEL_ROW_ACTION)  return z52_ui_tr(&k_str_panel_hint_action, lang);
            if (rd->kind == Z52_PANEL_ROW_INFO)    return z52_ui_tr(&k_str_panel_hint_back_only, lang);
        }
    }
    return z52_ui_tr(all_disabled ? &k_str_panel_hint_back_only : &k_str_panel_hint_browse, lang);
}

static void panel_build_snapshot(
    const z52_view_stack_t *vs, const z52_view_frame_t *frame,
    uint32_t lang, const void *cfg, z52_ui_view_snapshot_t *out) {
    const z52_widget_panel_t *w = (const z52_widget_panel_t *)cfg;
    uint32_t vis_cnt = panel_visible_count(w);
    uint32_t dummy = 0u;
    int all_dis = (vis_cnt == 0u || !panel_find_nearest_focusable(w, vis_cnt, 0u, &dummy));

    uint8_t caps = Z52_UI_CAP_STAY_ON_PICK | Z52_UI_CAP_DIAL | Z52_UI_CAP_EDIT;
    if (vs && vs->depth > 1u) {
        caps |= Z52_UI_CAP_BACK;
    }
    if (all_dis) {
        caps |= Z52_UI_CAP_READONLY;
    }

    out->title           = w ? z52_ui_tr(&w->title, lang) : "";
    out->subtitle        = select_panel_footer(vs, frame, w, vis_cnt, all_dis, lang);
    out->row_count       = (uint16_t)vis_cnt;
    out->cursor          = (frame && frame->row < vis_cnt) ? frame->row : 0u;
    out->checked_row     = -1;
    out->input_caps      = caps;
    out->show_chevrons   = 0u;
    out->all_disabled    = (uint8_t)(all_dis ? 1u : 0u);
    out->format_row       = panel_format_row;
    out->format_row_value = panel_format_row_value;
    out->is_row_disabled  = panel_is_row_disabled;
    out->get_row_control  = panel_get_row_control;
    out->row_cfg          = cfg;
}

const char *z52_widget_panel_parent_value(const void *cfg, uint32_t lang, char *buf, uint32_t cap) {
    (void)buf;
    (void)cap;
    const z52_widget_panel_t *w = (const z52_widget_panel_t *)cfg;
    if (!w) return "";
    uint32_t val = w->get_value ? w->get_value() : 0u;
    if (w->get_short_label) {
        const char *dyn = w->get_short_label(val);
        if (dyn && dyn[0] != '\0') return dyn;
    }
    if (w->short_options && val < w->short_count) {
        return z52_ui_tr(&w->short_options[val], lang);
    }
    return "";
}

static uint32_t panel_on_refresh(
    const z52_view_frame_t *frame, uint32_t dirty_mask, const void *cfg) {
    const z52_widget_panel_t *w = (const z52_widget_panel_t *)cfg;
    if (!frame || !w) return dirty_mask;
    uint32_t vis_cnt = panel_visible_count(w);
    uint16_t cur = frame->row;
    if (vis_cnt == 0u) {
        cur = 0u;
    } else if (cur >= vis_cnt) {
        cur = (uint16_t)(vis_cnt - 1u);
    }
    if (vis_cnt != frame->item_count || cur != frame->row) {
        uint32_t abs_idx = 0u;
        const z52_panel_row_desc_t *rd = panel_map_visible_row(w, cur, &abs_idx);
        uint32_t sid = rd ? row_stable_id(rd, abs_idx) : 0u;
        z52_view_frame_set_list((z52_view_frame_t *)frame, (uint16_t)vis_cnt, cur, sid, frame->scroll_top);
        dirty_mask |= Z52_VIEW_DIRTY_FULL | Z52_VIEW_DIRTY_ROW;
    }
    return dirty_mask;
}

static void panel_on_exit(
    struct z52_view_stack *vs, z52_view_frame_t *frame, const void *cfg) {
    (void)vs;
    (void)frame;
    const z52_widget_panel_t *w = (const z52_widget_panel_t *)cfg;
    if (w && w->on_exit) w->on_exit();
}

const z52_widget_page_t k_z52_widget_panel_page = {
    .base = {
        .flags            = Z52_VIEW_PAGE_F_IMMEDIATE,
        .viewport_rows    = 6u,
        .on_enter         = panel_on_enter,
        .on_pause         = NULL,
        .on_resume        = panel_on_resume,
        .on_exit          = panel_on_exit,
        .on_refresh       = panel_on_refresh,
        .on_event         = panel_on_event,
        .on_preview       = panel_on_preview,
        .on_cancel        = panel_on_cancel,
        .on_commit        = panel_on_commit,
        .on_retry_save    = panel_on_retry_save,
        .get_state_ver    = panel_get_state_ver,
        .resolve_item_row = panel_resolve_item_row,
    },
    .build_snapshot = panel_build_snapshot,
};
