#include "z52_widgets.h"

/*
 * Pure read-only InfoViewer Widget (UI v4 Phase 3A-1).
 * Wraps long bilingual UTF-8 text by BOTH pixel width (z52_ui_utf8_px_width) and
 * UTF-16 code unit capacity, allocating line spans inside ui_pool page_arena and
 * paginating smoothly when wrapped lines exceed the 6-row viewport.
 * ZERO writable .data/.bss, ZERO heap, ZERO libc, ZERO firmware window offsets.
 */

#define Z52_INFO_MAX_LINES       64u
#define Z52_INFO_DEFAULT_PX      980u
#define Z52_INFO_DEFAULT_U16     38u
#define Z52_INFO_VIEWPORT_ROWS   6u
#define Z52_INFO_INST_MAGIC      0x5A35494Eu /* "Z5IN" */

typedef struct z52_info_line_span {
    uint16_t byte_off;
    uint16_t byte_len;
} z52_info_line_span_t;

typedef struct z52_info_viewer_inst {
    uint32_t             magic;
    uint32_t             lang;
    uint32_t             line_count;
    uint32_t             page_idx;
    uint32_t             page_count;
    const char          *src_text;
    char                 dyn_text[512];
    z52_info_line_span_t lines[Z52_INFO_MAX_LINES];
} z52_info_viewer_inst_t;

static uint32_t wrap_utf8_lines(
    const char *text, uint32_t max_px, uint32_t max_u16,
    z52_info_line_span_t *out_lines, uint32_t max_lines) {
    if (!text || !out_lines || max_lines == 0u) return 0u;
    if (max_px == 0u) max_px = Z52_INFO_DEFAULT_PX;
    if (max_u16 == 0u) max_u16 = Z52_INFO_DEFAULT_U16;

    uint32_t count = 0u;
    const char *p = text;
    while (*p != '\0' && count < max_lines) {
        const char *line_start = p;
        if ((size_t)(line_start - text) > 0xFFFFu) {
            break;
        }
        const char *last_space = NULL;
        const char *cur = p;
        uint32_t px = 0u;
        uint32_t u16 = 0u;

        while (*cur != '\0') {
            if (*cur == '\r' || *cur == '\n') {
                break;
            }
            const char *before = cur;
            uint32_t cp = z52_ui_utf8_next(&cur);
            uint32_t cw = z52_ui_cp_px_width(cp);
            uint32_t cu = (cp > 0xFFFFu) ? 2u : 1u;

            if (u16 > 0u && (px + cw > max_px || u16 + cu > max_u16)) {
                if (last_space && last_space > line_start) {
                    cur = last_space;
                } else {
                    cur = before;
                }
                break;
            }
            px += cw;
            u16 += cu;
            if (cp == ' ') {
                last_space = cur;
            }
        }

        const char *line_end = cur;
        /* Trim trailing spaces / CR on wrapped line */
        while (line_end > line_start && (line_end[-1] == ' ' || line_end[-1] == '\r')) {
            line_end--;
        }
        size_t span_len = (size_t)(line_end - line_start);
        out_lines[count].byte_off = (uint16_t)(line_start - text);
        out_lines[count].byte_len = (uint16_t)((span_len > 0xFFFFu) ? 0xFFFFu : span_len);
        count++;

        p = cur;
        if (*p == '\r') {
            p++;
        }
        if (*p == '\n') {
            p++;
        } else {
            while (*p == ' ') p++;
        }
    }
    return count;
}

static void info_reflow(
    z52_info_viewer_inst_t *inst, const z52_widget_info_viewer_t *w, uint32_t lang) {
    if (!inst || !w) return;
    const char *src = NULL;
    if (w->get_text) {
        inst->dyn_text[0] = '\0';
        src = w->get_text(lang, inst->dyn_text, (uint32_t)sizeof(inst->dyn_text));
    }
    if (!src) {
        src = (lang == FW_LANG_ZH && w->body_zh && w->body_zh[0] != '\0')
            ? w->body_zh
            : (w->body_en ? w->body_en : "");
    }
    inst->lang       = lang;
    inst->src_text   = src;
    inst->line_count = wrap_utf8_lines(
        src, w->max_line_px, w->max_line_u16, inst->lines, Z52_INFO_MAX_LINES);
    inst->page_count = (inst->line_count == 0u)
        ? 1u
        : ((inst->line_count + Z52_INFO_VIEWPORT_ROWS - 1u) / Z52_INFO_VIEWPORT_ROWS);
    if (inst->page_idx >= inst->page_count) {
        inst->page_idx = inst->page_count - 1u;
    }
}

static uint16_t info_visible_rows_for_page(const z52_info_viewer_inst_t *inst) {
    if (!inst || inst->line_count == 0u) return 0u;
    uint32_t start = inst->page_idx * Z52_INFO_VIEWPORT_ROWS;
    if (start >= inst->line_count) return 0u;
    uint32_t rem = inst->line_count - start;
    return (uint16_t)((rem > Z52_INFO_VIEWPORT_ROWS) ? Z52_INFO_VIEWPORT_ROWS : rem);
}

static int info_on_enter(z52_view_stack_t *vs, z52_view_frame_t *frame, const void *cfg) {
    const z52_widget_info_viewer_t *w = (const z52_widget_info_viewer_t *)cfg;
    if (!frame || !w) return Z52_VIEW_ERR_ARG;

    z52_info_viewer_inst_t *inst = (z52_info_viewer_inst_t *)z52_view_page_alloc(
        vs, frame, (uint32_t)sizeof(z52_info_viewer_inst_t), 8u);
    if (!inst) {
        return Z52_VIEW_ERR_OOM;
    }
    inst->magic = Z52_INFO_INST_MAGIC;
    if (z52_view_page_set_instance(vs, frame, inst, (uint32_t)sizeof(*inst)) != Z52_UI_MEM_OK) {
        return Z52_VIEW_ERR_OOM;
    }
    info_reflow(inst, w, vs ? vs->language : FW_LANG_EN);
    z52_view_frame_set_list(frame, info_visible_rows_for_page(inst), 0u, 0u, 0u);
    return Z52_VIEW_OK;
}

static uint32_t info_on_refresh(const z52_view_frame_t *frame, uint32_t dirty_mask, const void *cfg) {
    const z52_widget_info_viewer_t *w = (const z52_widget_info_viewer_t *)cfg;
    const z52_view_stack_t *vs = z52_ui_view_stack();
    if (vs && frame && w && (dirty_mask & Z52_VIEW_DIRTY_LANGUAGE) != 0u) {
        z52_info_viewer_inst_t *inst = (z52_info_viewer_inst_t *)z52_view_page_get_instance(vs, frame);
        if (inst && inst->magic == Z52_INFO_INST_MAGIC && inst->lang != vs->language) {
            info_reflow(inst, w, vs->language);
            ((z52_view_frame_t *)frame)->item_count = info_visible_rows_for_page(inst);
            ((z52_view_frame_t *)frame)->row = 0u;
        }
    }
    return dirty_mask;
}

static z52_view_result_t info_on_event(
    const z52_view_stack_t *vs, const z52_view_frame_t *frame,
    const z52_ui_action_t *act, const void *cfg) {
    (void)cfg;
    z52_view_result_t res = {0};
    if (!vs || !frame || !act) return res;
    z52_info_viewer_inst_t *inst = (z52_info_viewer_inst_t *)z52_view_page_get_instance(vs, frame);

    if (act->kind == Z52_UI_ACT_BACK || act->kind == Z52_UI_ACT_MOVE_LEFT) {
        res.op = (vs->depth > 1u) ? Z52_VIEW_RES_POP : Z52_VIEW_RES_CLOSE;
        res.dirty_mask = Z52_VIEW_DIRTY_FULL | Z52_VIEW_DIRTY_TITLE;
        return res;
    }
    if (inst && inst->magic == Z52_INFO_INST_MAGIC && inst->page_count > 1u) {
        if (act->kind == Z52_UI_ACT_MOVE_DOWN || act->kind == Z52_UI_ACT_MOVE_RIGHT ||
            (act->kind == Z52_UI_ACT_ADJUST && act->delta > 0)) {
            if (inst->page_idx + 1u < inst->page_count) {
                inst->page_idx++;
                ((z52_view_frame_t *)frame)->item_count = info_visible_rows_for_page(inst);
                ((z52_view_frame_t *)frame)->row = 0u;
                res.dirty_mask = Z52_VIEW_DIRTY_FULL | Z52_VIEW_DIRTY_STATUS;
            }
            res.op = Z52_VIEW_RES_CONSUMED;
            return res;
        }
        if (act->kind == Z52_UI_ACT_MOVE_UP ||
            (act->kind == Z52_UI_ACT_ADJUST && act->delta < 0)) {
            if (inst->page_idx > 0u) {
                inst->page_idx--;
                ((z52_view_frame_t *)frame)->item_count = info_visible_rows_for_page(inst);
                ((z52_view_frame_t *)frame)->row = 0u;
                res.dirty_mask = Z52_VIEW_DIRTY_FULL | Z52_VIEW_DIRTY_STATUS;
            }
            res.op = Z52_VIEW_RES_CONSUMED;
            return res;
        }
    }
    /* Read-only: OK does nothing */
    res.op = Z52_VIEW_RES_CONSUMED;
    return res;
}

static const char *info_format_row(
    const z52_view_stack_t *vs, const z52_view_frame_t *frame,
    uint32_t row, uint32_t lang, char *buf, uint32_t cap, const void *cfg) {
    (void)lang;
    (void)cfg;
    if (!buf || cap == 0u) return "";
    buf[0] = '\0';
    const z52_info_viewer_inst_t *inst = (const z52_info_viewer_inst_t *)z52_view_page_get_instance(vs, frame);
    if (!inst || inst->magic != Z52_INFO_INST_MAGIC || !inst->src_text) return "";
    uint32_t idx = inst->page_idx * Z52_INFO_VIEWPORT_ROWS + row;
    if (idx >= inst->line_count) return "";
    uint32_t off = inst->lines[idx].byte_off;
    uint32_t len = inst->lines[idx].byte_len;
    if (len >= cap) len = cap - 1u;
    for (uint32_t i = 0u; i < len; i++) {
        buf[i] = inst->src_text[off + i];
    }
    buf[len] = '\0';
    return buf;
}

static uint8_t info_is_row_disabled(uint32_t row, const void *cfg) {
    (void)row;
    (void)cfg;
    return 1u; /* Read-only text lines */
}

static void info_build_snapshot(
    const z52_view_stack_t *vs, const z52_view_frame_t *frame,
    uint32_t lang, const void *cfg, z52_ui_view_snapshot_t *out) {
    const z52_widget_info_viewer_t *w = (const z52_widget_info_viewer_t *)cfg;
    z52_info_viewer_inst_t *inst = (z52_info_viewer_inst_t *)z52_view_page_get_instance(vs, frame);
    if (inst && inst->magic == Z52_INFO_INST_MAGIC && inst->lang != lang) {
        info_reflow(inst, w, lang);
        if (frame) {
            ((z52_view_frame_t *)frame)->item_count = info_visible_rows_for_page(inst);
        }
    }
    z52_ui_shared_ram_t *r = z52_ui_ram();
    out->title = w ? z52_ui_tr(&w->title, lang) : "";
    if (inst && inst->magic == Z52_INFO_INST_MAGIC && inst->page_count > 1u) {
        char num[12];
        z52_ui_strlcpy(r->subtitle_buf, (lang == FW_LANG_ZH) ? "页 " : "Page ", sizeof(r->subtitle_buf));
        z52_ui_fmt_u32(num, sizeof(num), inst->page_idx + 1u, 1u);
        z52_ui_strlcat(r->subtitle_buf, num, sizeof(r->subtitle_buf));
        z52_ui_strlcat(r->subtitle_buf, "/", sizeof(r->subtitle_buf));
        z52_ui_fmt_u32(num, sizeof(num), inst->page_count, 1u);
        z52_ui_strlcat(r->subtitle_buf, num, sizeof(r->subtitle_buf));
        out->subtitle = r->subtitle_buf;
    } else {
        out->subtitle = (lang == FW_LANG_ZH) ? "← 返回" : "L Back";
    }
    out->row_count       = inst ? info_visible_rows_for_page(inst) : 0u;
    out->cursor          = 0u;
    out->checked_row     = -1;
    out->input_caps      = Z52_UI_CAP_STAY_ON_PICK | Z52_UI_CAP_BACK | Z52_UI_CAP_DIAL | Z52_UI_CAP_READONLY;
    out->show_chevrons   = 0u;
    out->all_disabled    = 1u;
    out->format_row      = info_format_row;
    out->is_row_disabled = info_is_row_disabled;
    out->format_row_value = NULL;
    out->get_row_control  = NULL;
    out->row_cfg         = cfg;
}

const char *z52_widget_info_viewer_parent_value(const void *cfg, uint32_t lang, char *buf, uint32_t cap) {
    (void)cfg;
    (void)lang;
    (void)buf;
    (void)cap;
    return "";
}

const z52_widget_page_t k_z52_widget_info_viewer_page = {
    .base = {
        .flags            = 0u,
        .viewport_rows    = Z52_INFO_VIEWPORT_ROWS,
        .on_enter         = info_on_enter,
        .on_pause         = NULL,
        .on_resume        = NULL,
        .on_exit          = NULL,
        .on_refresh       = info_on_refresh,
        .on_event         = info_on_event,
        .on_preview       = NULL,
        .on_cancel        = NULL,
        .on_commit        = NULL,
        .on_retry_save    = NULL,
        .get_state_ver    = NULL,
        .resolve_item_row = NULL,
    },
    .build_snapshot = info_build_snapshot,
};
