#include "z52_widgets.h"

/*
 * Pure read-only reusable SD FilePicker Widget (UI v4 Phase 3A-1).
 * Supports optional fixed_first_item, declarative next_binding push, and per-frame
 * PageBinding config. Full subdirectory pagination & FileRef land in C5.
 * ZERO writable .data/.bss, ZERO heap, ZERO libc, ZERO firmware window offsets.
 */

static const z52_bilingual_text_t k_fp_select_file = { "选择文件", "Select file" };
static const z52_bilingual_text_t k_fp_unnamed     = { "(未命名)", "(Unnamed)" };

static int fp_has_fixed_first(const z52_widget_file_picker_t *fp) {
    return (fp && fp->fixed_first_item.en && fp->fixed_first_item.en[0] != '\0');
}

uint32_t z52_ui_file_picker_scan(const char *dir, const char *ext_filter) {
    z52_ui_shared_ram_t *ram = z52_ui_ram();
    ram->am_file_count = 0u;
    ram->am_drive = '\0';
    if (!dir) return 0u;
    uint32_t cnt = 0u;
    char drv = '\0';
    int32_t rc = z52_fs_list_dir(
        dir, ext_filter,
        ram->dir_items, Z52_UI_MAX_DIR_FILES, &cnt, &drv);
    if (rc == Z52_FS_OK) {
        ram->am_file_count = cnt;
        ram->am_drive = drv;
        /* Lock ViewStack to the scanned volume & its live mount_gen */
        z52_view_stack_t *vs = z52_ui_view_stack();
        if (drv != '\0' && vs->magic == Z52_VIEW_STACK_MAGIC) {
            vs->bound_drive     = (uint8_t)drv;
            vs->bound_mount_gen = z52_fs_mount_gen(drv);
        }
    }
    return ram->am_file_count;
}

void z52_ui_file_picker_format_name(const char *name, char *buf, uint32_t cap) {
    uint32_t limit = 38u;
    if (cap > 1u && limit >= cap) limit = cap - 1u;
    do {
        z52_ui_format_name(name, buf, cap, limit, 1);
        if (z52_ui_utf8_px_width(buf) <= 980u && z52_ui_utf8_u16_len(buf) <= 38u) {
            break;
        }
        uint32_t cp_len = z52_ui_utf8_u16_len(buf);
        if (cp_len <= 1u) break;
        limit = cp_len - 1u;
    } while (limit > 0u);
}

void z52_ui_file_picker_format_dir(const char *dir, char *buf, uint32_t cap) {
    z52_ui_strlcpy(buf, "SD:/", cap);
    if (dir) {
        z52_ui_strlcat(buf, dir, cap);
    }
    for (char *p = buf; *p; ++p) {
        if (*p == '\\') *p = '/';
    }
}

#define Z52_FP_INST_MAGIC 0x5A354650u /* "Z5FP" */

typedef struct z52_fp_page_inst {
    uint32_t magic;
    uint32_t selected_row;
    uint32_t item_count;
} z52_fp_page_inst_t;

/* ---- Reusable FilePicker ViewStack Page ---- */

static int fp_on_enter(z52_view_stack_t *vs, z52_view_frame_t *frame, const void *cfg) {
    const z52_widget_file_picker_t *fp = (const z52_widget_file_picker_t *)cfg;
    z52_ui_shared_ram_t *r = z52_ui_ram();
    if (!frame) return Z52_VIEW_ERR_ARG;

    const z52_page_binding_t *b = z52_view_frame_binding(frame);
    z52_fp_page_inst_t *inst = NULL;
    if (b && (b->flags & Z52_BIND_F_USES_UI_POOL) != 0u) {
        inst = (z52_fp_page_inst_t *)z52_view_page_alloc(
            vs, frame, (uint32_t)sizeof(z52_fp_page_inst_t), 8u);
        if (!inst) return Z52_VIEW_ERR_OOM;
        inst->magic = Z52_FP_INST_MAGIC;
        if (z52_view_page_set_instance(vs, frame, inst, (uint32_t)sizeof(*inst)) != Z52_UI_MEM_OK) {
            return Z52_VIEW_ERR_OOM;
        }
    }

    if (fp && fp->dir) {
        (void)z52_ui_file_picker_scan(fp->dir, fp->ext_filter);
    }
    uint32_t extra = fp_has_fixed_first(fp) ? 1u : 0u;
    uint16_t cnt = (uint16_t)(r->am_file_count + extra);
    uint16_t cur = 0u;
    if (inst) {
        inst->item_count   = cnt;
        inst->selected_row = cur;
    }
    z52_view_frame_set_list(frame, cnt, cur, (cnt > 0u) ? ((uint32_t)cur + 1u) : 0u, 0u);
    return Z52_VIEW_OK;
}

static void fp_on_resume(z52_view_stack_t *vs, z52_view_frame_t *frame, const void *cfg) {
    const z52_widget_file_picker_t *fp = (const z52_widget_file_picker_t *)cfg;
    z52_ui_shared_ram_t *r = z52_ui_ram();
    if (!frame) return;
    if (fp && fp->dir) {
        (void)z52_ui_file_picker_scan(fp->dir, fp->ext_filter);
    }
    uint32_t extra = fp_has_fixed_first(fp) ? 1u : 0u;
    uint16_t cnt = (uint16_t)(r->am_file_count + extra);
    frame->item_count = cnt;
    z52_fp_page_inst_t *inst = (z52_fp_page_inst_t *)z52_view_page_get_instance(vs, frame);
    if (inst && inst->magic == Z52_FP_INST_MAGIC) {
        inst->item_count   = cnt;
        inst->selected_row = (frame->row < cnt) ? frame->row : 0u;
    }
}

static int fp_resolve_row(
    const z52_view_frame_t *frame, uint32_t item_id,
    uint32_t *out_row, uint32_t *out_count, const void *cfg) {
    (void)frame;
    const z52_widget_file_picker_t *fp = (const z52_widget_file_picker_t *)cfg;
    z52_ui_shared_ram_t *r = z52_ui_ram();
    uint32_t total = r->am_file_count + (fp_has_fixed_first(fp) ? 1u : 0u);
    if (out_count) *out_count = total;
    if (item_id > 0u && (item_id - 1u) < total) {
        if (out_row) *out_row = item_id - 1u;
        return 1;
    }
    return 0;
}

static z52_view_result_t fp_on_event(
    const z52_view_stack_t *vs, const z52_view_frame_t *frame,
    const z52_ui_action_t *act, const void *cfg) {
    (void)vs;
    const z52_widget_file_picker_t *fp = (const z52_widget_file_picker_t *)cfg;
    z52_ui_shared_ram_t *r = z52_ui_ram();
    z52_view_result_t res = {0};
    if (!frame || !act) return res;
    uint32_t extra = fp_has_fixed_first(fp) ? 1u : 0u;
    uint32_t total = r->am_file_count + extra;

    if (act->kind == Z52_UI_ACT_CONFIRM || act->kind == Z52_UI_ACT_MOVE_RIGHT) {
        if (frame->row >= total) {
            res.op = Z52_VIEW_RES_CONSUMED;
            return res;
        }
        r->am_selected_file = frame->row;
        ((z52_view_frame_t *)frame)->selected_item_id = (uint32_t)frame->row + 1u;
        const z52_fs_dir_item_t *item = (extra && frame->row == 0u)
            ? NULL
            : &r->dir_items[frame->row - extra];
        if (fp && fp->on_file_picked) {
            return fp->on_file_picked(frame->row, item, r->am_drive, fp->user_ctx);
        }
        if (fp && fp->next_binding) {
            res.op           = Z52_VIEW_RES_PUSH;
            res.next_binding = fp->next_binding;
            res.dirty_mask   = Z52_VIEW_DIRTY_FULL | Z52_VIEW_DIRTY_TITLE;
            return res;
        }
        res.op = Z52_VIEW_RES_CONSUMED;
        return res;
    }
    if (act->kind == Z52_UI_ACT_BACK || act->kind == Z52_UI_ACT_MOVE_LEFT) {
        r->am_selected_file = frame->row;
        res.op = Z52_VIEW_RES_POP;
        res.dirty_mask = Z52_VIEW_DIRTY_FULL | Z52_VIEW_DIRTY_TITLE;
        return res;
    }
    res.op = Z52_VIEW_RES_DEFAULT;
    return res;
}

static const char *fp_format_row(
    const z52_view_stack_t *vs, const z52_view_frame_t *frame,
    uint32_t row, uint32_t lang, char *buf, uint32_t cap, const void *cfg) {
    (void)vs;
    (void)frame;
    const z52_widget_file_picker_t *fp = (const z52_widget_file_picker_t *)cfg;
    z52_ui_shared_ram_t *r = z52_ui_ram();
    uint32_t extra = fp_has_fixed_first(fp) ? 1u : 0u;
    if (extra && row == 0u) {
        return z52_ui_tr(&fp->fixed_first_item, lang);
    }
    uint32_t fidx = row - extra;
    if (fidx >= r->am_file_count) return "";
    z52_ui_file_picker_format_name(r->dir_items[fidx].name, buf, cap);
    return buf[0] ? buf : z52_ui_tr(&k_fp_unnamed, lang);
}

static void fp_build_snapshot(
    const z52_view_stack_t *vs, const z52_view_frame_t *frame,
    uint32_t lang, const void *cfg, z52_ui_view_snapshot_t *out) {
    const z52_widget_file_picker_t *fp = (const z52_widget_file_picker_t *)cfg;
    z52_ui_shared_ram_t *r = z52_ui_ram();
    uint16_t cnt = frame ? frame->item_count : 0u;
    uint8_t caps = Z52_UI_CAP_STAY_ON_PICK | Z52_UI_CAP_BACK;
    if (cnt == 0u) caps |= Z52_UI_CAP_READONLY;
    (void)vs;
    out->title = (fp && fp->title.en && fp->title.en[0] != '\0')
        ? z52_ui_tr(&fp->title, lang)
        : z52_ui_tr(&k_fp_select_file, lang);
    if (frame && frame->item_count <= 6u && fp && fp->dir) {
        z52_ui_file_picker_format_dir(fp->dir, r->subtitle_buf, sizeof(r->subtitle_buf));
        out->subtitle = r->subtitle_buf;
    } else {
        out->subtitle = NULL;
    }
    out->row_count       = cnt;
    out->cursor          = frame ? frame->row : 0u;
    out->checked_row     = -1;
    out->input_caps      = caps;
    out->show_chevrons   = 1u;
    out->all_disabled    = (cnt == 0u) ? 1u : 0u;
    out->format_row      = fp_format_row;
    out->is_row_disabled = NULL;
    out->format_row_value = NULL;
    out->get_row_control  = NULL;
    out->row_cfg         = cfg;
}

const char *z52_widget_file_picker_parent_value(const void *cfg, uint32_t lang, char *buf, uint32_t cap) {
    (void)cfg;
    (void)lang;
    (void)buf;
    (void)cap;
    return "";
}

const z52_widget_page_t k_z52_widget_file_picker_page = {
    .base = {
        .flags            = Z52_VIEW_PAGE_F_CARD_BOUND,
        .viewport_rows    = 6u,
        .on_enter         = fp_on_enter,
        .on_pause         = NULL,
        .on_resume        = fp_on_resume,
        .on_exit          = NULL,
        .on_refresh       = NULL,
        .on_event         = fp_on_event,
        .on_preview       = NULL,
        .on_cancel        = NULL,
        .on_commit        = NULL,
        .on_retry_save    = NULL,
        .get_state_ver    = NULL,
        .resolve_item_row = fp_resolve_row,
    },
    .build_snapshot = fp_build_snapshot,
};
