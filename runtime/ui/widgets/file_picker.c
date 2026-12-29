#include "z52_widgets.h"
#include "z52_arena.h"

/*
 * Pure-RO Reusable SD Subdirectory FilePicker Widget (UI v4 Phase 3A-3).
 *
 * - Owns its directory page table, path stack, pagination state, and copied FileRef
 *   inside the 64 KiB `ui_pool` page_arena (NEVER touches fixed shared RAM tables or
 *   resident 0x0A165DFFC0!).
 * - Directory navigation (enter subdir / ".." / BACK) happens strictly inside a SINGLE
 *   ViewStack layer while staying locked to the initial (drive, mount_gen, CID).
 * - Borrows temporary sort scratch from page_arena during scan and immediately rewinds.
 * - ZERO writable .data/.bss, ZERO heap, ZERO libc, ZERO firmware window offsets.
 */

static const z52_bilingual_text_t k_fp_select_file = { "选择文件", "Select file" };
static const z52_bilingual_text_t k_fp_unnamed     = { "(未命名)", "(Unnamed)" };
static const z52_bilingual_text_t k_fp_parent_dir  = { ".. (上级目录)", ".. (Parent)" };
static const z52_bilingual_text_t k_fp_prev_page   = { "上一页", "< Prev page" };
static const z52_bilingual_text_t k_fp_next_page   = { "下一页 >", "Next page >" };
static const z52_bilingual_text_t k_fp_truncated   = { " (列表已截断)", " (truncated)" };

#define Z52_FP_INST_MAGIC    0x5A354650u /* "Z5FP" */
#define Z52_FP_MAX_DEPTH     6u
#define Z52_FP_PAGE_ITEMS    56u
#define Z52_FP_SORT_CAP      128u

/* Special row markers */
#define Z52_FP_ROW_FIXED_FIRST 0u
#define Z52_FP_ROW_UP_DIR      1u
#define Z52_FP_ROW_PREV_PAGE   2u
#define Z52_FP_ROW_ENTRY       3u
#define Z52_FP_ROW_NEXT_PAGE   4u
#define Z52_FP_ROW_INVALID     0xFFu

typedef struct z52_fp_page_inst {
    uint32_t        magic;
    char            bound_drive;
    uint8_t         has_cid;
    uint8_t         depth;
    uint8_t         browse_flags;
    uint32_t        bound_mount_gen;
    uint8_t         bound_cid[16];
    uint16_t        page_offset;
    uint16_t        total_entries;
    uint16_t        page_count;
    uint8_t         has_fixed_first;
    uint8_t         has_picked_ref;
    int32_t         last_err;
    uint32_t        parent_id_hash[Z52_FP_MAX_DEPTH];
    uint16_t        parent_page_off[Z52_FP_MAX_DEPTH];
    char            root_dir[Z52_FILE_REF_ROOT_MAX];
    char            sub_path[Z52_FILE_REF_PATH_MAX];
    char            short_sub_path[Z52_FILE_REF_PATH_MAX];
    z52_file_ref_t  picked_ref;
    z52_dir_entry_t entries[Z52_FP_PAGE_ITEMS];
} z52_fp_page_inst_t;

static int fp_has_fixed_first(const z52_widget_file_picker_t *fp) {
    return (fp && fp->fixed_first_item.en && fp->fixed_first_item.en[0] != '\0');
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

void z52_ui_file_picker_format_dir(
    char drive, const char *root_dir, const char *sub_dir, char *buf, uint32_t cap) {
    if (!buf || cap == 0u) return;
    buf[0] = '\0';
    if (drive == 'A' || drive == 'B' || drive == 'Q') {
        char pfx[4] = { drive, ':', '/', '\0' };
        z52_ui_strlcpy(buf, pfx, cap);
    } else {
        z52_ui_strlcpy(buf, "SD:/", cap);
    }
    if (root_dir && root_dir[0] != '\0') {
        z52_ui_strlcat(buf, root_dir, cap);
    }
    if (sub_dir && sub_dir[0] != '\0') {
        z52_ui_strlcat(buf, "/", cap);
        z52_ui_strlcat(buf, sub_dir, cap);
    }
    for (char *p = buf; *p; ++p) {
        if (*p == '\\') *p = '/';
    }
}

/* ---- Row Mapping Helpers (all special rows consume row budget, total <= 64) ---- */

static uint8_t fp_decode_row(const z52_fp_page_inst_t *inst, uint32_t row, uint32_t *out_entry_idx) {
    if (!inst) return Z52_FP_ROW_INVALID;
    uint32_t pos = 0u;
    if (inst->depth == 0u && inst->has_fixed_first) {
        if (row == pos) return Z52_FP_ROW_FIXED_FIRST;
        pos++;
    }
    if (inst->depth > 0u) {
        if (row == pos) return Z52_FP_ROW_UP_DIR;
        pos++;
    }
    if ((inst->browse_flags & Z52_BROWSE_F_HAS_PREV) != 0u) {
        if (row == pos) return Z52_FP_ROW_PREV_PAGE;
        pos++;
    }
    if (row >= pos && row < pos + (uint32_t)inst->page_count) {
        if (out_entry_idx) *out_entry_idx = row - pos;
        return Z52_FP_ROW_ENTRY;
    }
    pos += (uint32_t)inst->page_count;
    if ((inst->browse_flags & Z52_BROWSE_F_HAS_NEXT) != 0u) {
        if (row == pos) return Z52_FP_ROW_NEXT_PAGE;
    }
    return Z52_FP_ROW_INVALID;
}

static uint16_t fp_total_rows(const z52_fp_page_inst_t *inst) {
    if (!inst) return 0u;
    uint32_t n = (uint32_t)inst->page_count;
    if (inst->depth == 0u && inst->has_fixed_first) n++;
    if (inst->depth > 0u) n++;
    if ((inst->browse_flags & Z52_BROWSE_F_HAS_PREV) != 0u) n++;
    if ((inst->browse_flags & Z52_BROWSE_F_HAS_NEXT) != 0u) n++;
    return (uint16_t)((n <= Z52_UI_MAX_ROWS) ? n : Z52_UI_MAX_ROWS);
}

static uint16_t fp_find_row_by_identity(const z52_fp_page_inst_t *inst, uint32_t id_hash) {
    if (!inst || id_hash == 0u) return 0u;
    uint32_t base = 0u;
    if (inst->depth == 0u && inst->has_fixed_first) base++;
    if (inst->depth > 0u) base++;
    if ((inst->browse_flags & Z52_BROWSE_F_HAS_PREV) != 0u) base++;
    for (uint32_t i = 0u; i < (uint32_t)inst->page_count; i++) {
        if (inst->entries[i].identity_hash == id_hash) {
            return (uint16_t)(base + i);
        }
    }
    return 0u;
}

/* ---- Bounded Scan Using Temporary page_arena Scratch (rewound before return!) ---- */

static int32_t fp_scan_current_dir(
    z52_view_stack_t               *vs,
    z52_fp_page_inst_t             *inst,
    const z52_widget_file_picker_t *fp,
    uint16_t                        page_offset) {
    if (!inst || !fp || !fp->dir) return Z52_ASSET_ERR_ARG;

    z52_browse_req_t req;
    for (uint32_t i = 0u; i < sizeof(req); i++) ((uint8_t *)&req)[i] = 0u;
    req.drive        = inst->bound_drive;
    req.lock_strict  = (inst->bound_drive != '\0' && (inst->bound_mount_gen & 1u) != 0u) ? 1u : 0u;
    req.expected_gen = inst->bound_mount_gen;
    req.page_offset  = page_offset;
    req.root_dir     = inst->root_dir;
    req.sub_dir      = inst->sub_path;
    req.ext_filter   = fp->ext_filter;

    /* Temporarily borrow sort buffer from ui_pool page_arena and rewind immediately after scan */
    z52_dir_entry_t *scratch = NULL;
    uint32_t scratch_cap = 0u;
    z52_arena_mark_t tmp_mark = {0};
    int has_tmp_mark = 0;
    if (vs && vs->ui_mem && vs->ui_mem->magic == Z52_UI_MEM_MAGIC &&
        z52_arena_mark(&vs->ui_mem->page_arena, &tmp_mark) == Z52_ARENA_OK) {
        has_tmp_mark = 1;
        uint32_t try_caps[2] = { Z52_FP_SORT_CAP, Z52_FP_PAGE_ITEMS };
        for (uint32_t k = 0u; k < 2u; k++) {
            scratch = (z52_dir_entry_t *)z52_arena_alloc(
                &vs->ui_mem->page_arena, try_caps[k] * (uint32_t)sizeof(z52_dir_entry_t), 8u);
            if (scratch) {
                scratch_cap = try_caps[k];
                break;
            }
        }
    }

    z52_browse_result_t bres;
    int32_t rc = z52_file_browse_list(
        &req, fp->browse_io,
        scratch, scratch_cap,
        inst->entries, Z52_FP_PAGE_ITEMS,
        &bres);

    if (has_tmp_mark) {
        (void)z52_arena_rewind(&vs->ui_mem->page_arena, &tmp_mark);
    }

    inst->last_err = rc;
    if (rc != Z52_ASSET_OK) {
        inst->page_count    = 0u;
        inst->total_entries = 0u;
        inst->browse_flags  = 0u;
        return rc;
    }

    inst->bound_drive     = bres.drive;
    inst->bound_mount_gen = bres.mount_gen;
    inst->has_cid         = bres.has_cid;
    for (uint32_t i = 0u; i < 16u; i++) inst->bound_cid[i] = bres.cid[i];
    inst->browse_flags    = bres.flags;
    inst->total_entries   = (uint16_t)bres.total_entries;
    inst->page_offset     = (uint16_t)bres.page_offset;
    inst->page_count      = (uint16_t)bres.page_count;

    if (vs && vs->magic == Z52_VIEW_STACK_MAGIC && bres.drive != '\0') {
        vs->bound_drive     = (uint8_t)bres.drive;
        vs->bound_mount_gen = bres.mount_gen;
    }
    return Z52_ASSET_OK;
}

void z52_fp_set_error(z52_view_stack_t *vs, z52_view_frame_t *frame, int32_t err) {
    z52_fp_page_inst_t *inst = (z52_fp_page_inst_t *)z52_view_page_get_instance(vs, frame);
    if (!inst || inst->magic != Z52_FP_INST_MAGIC) return;
    inst->last_err = err;
}

const z52_file_ref_t *z52_ui_file_picker_last_ref(
    const z52_view_stack_t *vs, const z52_view_frame_t *frame) {
    const z52_fp_page_inst_t *inst =
        (const z52_fp_page_inst_t *)z52_view_page_get_instance(vs, frame);
    if (!inst || inst->magic != Z52_FP_INST_MAGIC || !inst->has_picked_ref) {
        return NULL;
    }
    return &inst->picked_ref;
}

/* ---- Internal Shared Engine (used by both FilePickerWidget and AssetManager Files layer) ---- */

int z52_fp_enter_locked(
    z52_view_stack_t               *vs,
    z52_view_frame_t               *frame,
    const z52_widget_file_picker_t *fp,
    char                            locked_drive,
    uint32_t                        locked_gen,
    const uint8_t                   locked_cid[16],
    uint8_t                         locked_has_cid) {
    if (!vs || !frame || !fp || !fp->dir) return Z52_VIEW_ERR_ARG;

    z52_fp_page_inst_t *inst = (z52_fp_page_inst_t *)z52_view_page_alloc(
        vs, frame, (uint32_t)sizeof(z52_fp_page_inst_t), 8u);
    if (!inst) return Z52_VIEW_ERR_OOM;

    for (uint32_t i = 0u; i < sizeof(*inst); i++) ((uint8_t *)inst)[i] = 0u;
    inst->magic           = Z52_FP_INST_MAGIC;
    inst->has_fixed_first = fp_has_fixed_first(fp) ? 1u : 0u;
    if (!z52_path_validate_rel(fp->dir, inst->root_dir, sizeof(inst->root_dir))) {
        return Z52_VIEW_ERR_ARG;
    }
    if (locked_drive != '\0' && (locked_gen & 1u) != 0u) {
        inst->bound_drive     = z52_browse_norm_drive(locked_drive);
        inst->bound_mount_gen = locked_gen;
        inst->has_cid         = locked_has_cid;
        if (locked_has_cid && locked_cid) {
            for (uint32_t i = 0u; i < 16u; i++) inst->bound_cid[i] = locked_cid[i];
        }
    }

    if (z52_view_page_set_instance(vs, frame, inst, (uint32_t)sizeof(*inst)) != Z52_UI_MEM_OK) {
        return Z52_VIEW_ERR_OOM;
    }

    (void)fp_scan_current_dir(vs, inst, fp, 0u);
    uint16_t cnt = fp_total_rows(inst);
    uint32_t sel_id = 0u;
    uint32_t eidx = 0u;
    if (cnt > 0u && fp_decode_row(inst, 0u, &eidx) == Z52_FP_ROW_ENTRY) {
        sel_id = inst->entries[eidx].identity_hash;
    }
    z52_view_frame_set_list(frame, cnt, 0u, sel_id, 0u);
    return Z52_VIEW_OK;
}

void z52_fp_resume_with_cfg(
    z52_view_stack_t *vs, z52_view_frame_t *frame, const z52_widget_file_picker_t *fp) {
    if (!vs || !frame || !fp) return;
    z52_fp_page_inst_t *inst = (z52_fp_page_inst_t *)z52_view_page_get_instance(vs, frame);
    if (!inst || inst->magic != Z52_FP_INST_MAGIC) return;

    uint32_t want_id = frame->selected_item_id;
    (void)fp_scan_current_dir(vs, inst, fp, inst->page_offset);
    uint16_t cnt = fp_total_rows(inst);
    uint16_t cur = (want_id != 0u) ? fp_find_row_by_identity(inst, want_id) : frame->row;
    if (cur >= cnt) cur = (cnt > 0u) ? (uint16_t)(cnt - 1u) : 0u;
    z52_view_frame_set_list(frame, cnt, cur, want_id, 0u);
}

int z52_fp_resolve_row_with_cfg(
    const z52_view_stack_t *vs,
    const z52_view_frame_t *frame,
    uint32_t                item_id,
    uint32_t               *out_row,
    uint32_t               *out_count) {
    const z52_fp_page_inst_t *inst =
        (const z52_fp_page_inst_t *)z52_view_page_get_instance(vs, frame);
    if (!inst || inst->magic != Z52_FP_INST_MAGIC) {
        if (out_count) *out_count = 0u;
        return 0;
    }
    uint32_t total = fp_total_rows(inst);
    if (out_count) *out_count = total;
    if (item_id == 0u || total == 0u) return 0;
    uint32_t base = 0u;
    if (inst->depth == 0u && inst->has_fixed_first) base++;
    if (inst->depth > 0u) base++;
    if ((inst->browse_flags & Z52_BROWSE_F_HAS_PREV) != 0u) base++;
    for (uint32_t i = 0u; i < (uint32_t)inst->page_count; i++) {
        if (inst->entries[i].identity_hash == item_id) {
            if (out_row) *out_row = base + i;
            return 1;
        }
    }
    return 0;
}

static z52_view_result_t fp_go_up_dir(
    z52_view_stack_t *vs, z52_view_frame_t *frame, z52_fp_page_inst_t *inst,
    const z52_widget_file_picker_t *fp) {
    z52_view_result_t res = {0};
    if (inst->depth == 0u) {
        res.op = Z52_VIEW_RES_POP;
        res.dirty_mask = Z52_VIEW_DIRTY_FULL | Z52_VIEW_DIRTY_TITLE;
        return res;
    }
    inst->depth--;
    uint32_t restore_hash = inst->parent_id_hash[inst->depth];
    uint16_t restore_off  = inst->parent_page_off[inst->depth];
    (void)z52_path_pop_segment(inst->sub_path);
    (void)z52_path_pop_segment(inst->short_sub_path);

    (void)fp_scan_current_dir(vs, inst, fp, restore_off);
    uint16_t cnt = fp_total_rows(inst);
    uint16_t cur = fp_find_row_by_identity(inst, restore_hash);
    if (cur >= cnt) cur = 0u;
    z52_view_frame_set_list(frame, cnt, cur, restore_hash, 0u);
    res.op = Z52_VIEW_RES_CONSUMED;
    res.dirty_mask = Z52_VIEW_DIRTY_FULL | Z52_VIEW_DIRTY_TITLE | Z52_VIEW_DIRTY_STATUS;
    return res;
}

z52_view_result_t z52_fp_event_with_cfg(
    const z52_view_stack_t         *vs_c,
    const z52_view_frame_t         *frame_c,
    const z52_ui_action_t          *act,
    const z52_widget_file_picker_t *fp) {
    z52_view_stack_t *vs = (z52_view_stack_t *)vs_c;
    z52_view_frame_t *frame = (z52_view_frame_t *)frame_c;
    z52_view_result_t res = {0};
    if (!vs || !frame || !act || !fp) return res;

    z52_fp_page_inst_t *inst = (z52_fp_page_inst_t *)z52_view_page_get_instance(vs, frame);
    if (!inst || inst->magic != Z52_FP_INST_MAGIC) {
        res.op = Z52_VIEW_RES_POP;
        return res;
    }

    if (act->kind == Z52_UI_ACT_BACK || act->kind == Z52_UI_ACT_MOVE_LEFT) {
        return fp_go_up_dir(vs, frame, inst, fp);
    }

    if (act->kind == Z52_UI_ACT_CONFIRM || act->kind == Z52_UI_ACT_MOVE_RIGHT) {
        uint32_t eidx = 0u;
        uint8_t rkind = fp_decode_row(inst, frame->row, &eidx);

        if (rkind == Z52_FP_ROW_FIXED_FIRST) {
            inst->has_picked_ref = 0u;
            frame->selected_item_id = 0u;
            if (fp->on_file_picked) {
                return fp->on_file_picked(0u, NULL, fp->user_ctx);
            }
            res.op = Z52_VIEW_RES_CONSUMED;
            return res;
        }
        if (rkind == Z52_FP_ROW_UP_DIR) {
            return fp_go_up_dir(vs, frame, inst, fp);
        }
        if (rkind == Z52_FP_ROW_PREV_PAGE) {
            uint16_t prev_off = (inst->page_offset > Z52_FP_PAGE_ITEMS)
                ? (uint16_t)(inst->page_offset - Z52_FP_PAGE_ITEMS)
                : 0u;
            (void)fp_scan_current_dir(vs, inst, fp, prev_off);
            z52_view_frame_set_list(frame, fp_total_rows(inst), 0u, 0u, 0u);
            res.op = Z52_VIEW_RES_CONSUMED;
            res.dirty_mask = Z52_VIEW_DIRTY_FULL | Z52_VIEW_DIRTY_STATUS;
            return res;
        }
        if (rkind == Z52_FP_ROW_NEXT_PAGE) {
            uint16_t next_off = (uint16_t)(inst->page_offset + inst->page_count);
            (void)fp_scan_current_dir(vs, inst, fp, next_off);
            z52_view_frame_set_list(frame, fp_total_rows(inst), 0u, 0u, 0u);
            res.op = Z52_VIEW_RES_CONSUMED;
            res.dirty_mask = Z52_VIEW_DIRTY_FULL | Z52_VIEW_DIRTY_STATUS;
            return res;
        }
        if (rkind != Z52_FP_ROW_ENTRY || eidx >= (uint32_t)inst->page_count) {
            res.op = Z52_VIEW_RES_CONSUMED;
            return res;
        }

        const z52_dir_entry_t *ent = &inst->entries[eidx];
        frame->selected_item_id = ent->identity_hash;

        /* Subdirectory: push on internal path stack within the SAME ViewStack layer! */
        if ((ent->flags & Z52_FREF_F_DIR) != 0u) {
            if (inst->depth >= Z52_FP_MAX_DEPTH) {
                inst->last_err = Z52_ASSET_ERR_PATH_TOO_LONG;
                res.op = Z52_VIEW_RES_CONSUMED;
                res.dirty_mask = Z52_VIEW_DIRTY_STATUS;
                return res;
            }
            const char *dir_seg = ent->name;
            if ((ent->flags & Z52_FREF_F_UNOPENABLE_LFN) != 0u) {
                if ((ent->flags & Z52_FREF_F_HAS_SHORT) == 0u || ent->short_name[0] == '\0') {
                    inst->last_err = Z52_ASSET_ERR_PATH_TOO_LONG;
                    res.op = Z52_VIEW_RES_CONSUMED;
                    res.dirty_mask = Z52_VIEW_DIRTY_TITLE | Z52_VIEW_DIRTY_STATUS;
                    return res;
                }
                dir_seg = ent->short_name;
            }
            char next_sub[Z52_FILE_REF_PATH_MAX];
            char check_full[Z52_FILE_REF_PATH_MAX];
            if (!z52_path_join_bounded(inst->sub_path, dir_seg, next_sub, sizeof(next_sub)) ||
                !z52_path_join_bounded(inst->root_dir, next_sub, check_full, sizeof(check_full))) {
                inst->last_err = Z52_ASSET_ERR_PATH_TOO_LONG;
                res.op = Z52_VIEW_RES_CONSUMED;
                res.dirty_mask = Z52_VIEW_DIRTY_TITLE | Z52_VIEW_DIRTY_STATUS;
                return res;
            }
            char next_short[Z52_FILE_REF_PATH_MAX];
            const char *sseg = (ent->short_name[0] != '\0') ? ent->short_name : ent->name;
            if (!z52_path_join_bounded(inst->short_sub_path, sseg, next_short, sizeof(next_short))) {
                next_short[0] = '\0';
            }
            inst->parent_id_hash[inst->depth]  = ent->identity_hash;
            inst->parent_page_off[inst->depth] = inst->page_offset;
            inst->depth++;
            z52_strlcpy(inst->sub_path, next_sub, sizeof(inst->sub_path));
            z52_strlcpy(inst->short_sub_path, next_short, sizeof(inst->short_sub_path));

            int32_t src = fp_scan_current_dir(vs, inst, fp, 0u);
            if (src != Z52_ASSET_OK) {
                /* Roll back path stack cleanly on stale mount / I/O error */
                inst->depth--;
                (void)z52_path_pop_segment(inst->sub_path);
                (void)z52_path_pop_segment(inst->short_sub_path);
            }
            z52_view_frame_set_list(frame, fp_total_rows(inst), 0u, 0u, 0u);
            res.op = Z52_VIEW_RES_CONSUMED;
            res.dirty_mask = Z52_VIEW_DIRTY_FULL | Z52_VIEW_DIRTY_TITLE | Z52_VIEW_DIRTY_STATUS;
            return res;
        }

        /* Regular file: build independent verified FileRef copy! */
        z52_file_ref_t ref;
        int32_t brc = z52_file_ref_build(
            inst->bound_drive, inst->bound_mount_gen,
            inst->bound_cid, inst->has_cid,
            inst->root_dir, inst->sub_path, inst->short_sub_path,
            inst->depth, ent, &ref);
        if (brc != Z52_ASSET_OK) {
            inst->last_err = brc;
            res.op = Z52_VIEW_RES_CONSUMED;
            res.dirty_mask = Z52_VIEW_DIRTY_STATUS;
            return res;
        }
        {
            volatile uint8_t *dst = (volatile uint8_t *)&inst->picked_ref;
            const uint8_t *src = (const uint8_t *)&ref;
            for (uint32_t ci = 0u; ci < sizeof(ref); ci++) dst[ci] = src[ci];
        }
        inst->has_picked_ref = 1u;
        inst->last_err       = Z52_ASSET_OK;

        if (fp->on_file_picked) {
            z52_view_result_t pres = fp->on_file_picked(frame->row, &inst->picked_ref, fp->user_ctx);
            if (pres.op == Z52_VIEW_RES_BEGIN_CONFIRM && pres.item_id == 0u) {
                pres.item_id = ent->identity_hash;
            } else if (pres.op == Z52_VIEW_RES_PUSH && !pres.next_binding && fp->next_binding) {
                pres.next_binding = fp->next_binding;
            }
            return pres;
        }
        if (fp->next_binding) {
            res.op           = Z52_VIEW_RES_PUSH;
            res.next_binding = fp->next_binding;
            res.dirty_mask   = Z52_VIEW_DIRTY_FULL | Z52_VIEW_DIRTY_TITLE;
            return res;
        }
        res.op = Z52_VIEW_RES_CONSUMED;
        return res;
    }

    res.op = Z52_VIEW_RES_DEFAULT;
    return res;
}

const char *z52_fp_format_row_with_cfg(
    const z52_view_stack_t         *vs,
    const z52_view_frame_t         *frame,
    uint32_t                        row,
    uint32_t                        lang,
    char                           *buf,
    uint32_t                        cap,
    const z52_widget_file_picker_t *fp) {
    const z52_fp_page_inst_t *inst =
        (const z52_fp_page_inst_t *)z52_view_page_get_instance(vs, frame);
    if (!inst || inst->magic != Z52_FP_INST_MAGIC) return "";

    uint32_t eidx = 0u;
    uint8_t rkind = fp_decode_row(inst, row, &eidx);
    if (rkind == Z52_FP_ROW_FIXED_FIRST) {
        return fp ? z52_ui_tr(&fp->fixed_first_item, lang) : "";
    }
    if (rkind == Z52_FP_ROW_UP_DIR) {
        return z52_ui_tr(&k_fp_parent_dir, lang);
    }
    if (rkind == Z52_FP_ROW_PREV_PAGE) {
        return z52_ui_tr(&k_fp_prev_page, lang);
    }
    if (rkind == Z52_FP_ROW_NEXT_PAGE) {
        return z52_ui_tr(&k_fp_next_page, lang);
    }
    if (rkind != Z52_FP_ROW_ENTRY || eidx >= (uint32_t)inst->page_count) {
        return "";
    }
    const z52_dir_entry_t *ent = &inst->entries[eidx];
    if ((ent->flags & Z52_FREF_F_DIR) != 0u) {
        z52_ui_format_name(ent->name, buf, cap, 35u, 0);
        z52_ui_strlcat(buf, "/", cap);
        return buf[0] ? buf : z52_ui_tr(&k_fp_unnamed, lang);
    }
    z52_ui_file_picker_format_name(ent->name, buf, cap);
    return buf[0] ? buf : z52_ui_tr(&k_fp_unnamed, lang);
}

void z52_fp_build_snapshot_with_cfg(
    const z52_view_stack_t         *vs,
    const z52_view_frame_t         *frame,
    uint32_t                        lang,
    const z52_widget_file_picker_t *fp,
    z52_ui_view_snapshot_t         *out,
    const char *(*row_fmt)(const z52_view_stack_t *, const z52_view_frame_t *, uint32_t, uint32_t, char *, uint32_t, const void *),
    const void *row_cfg) {
    const z52_fp_page_inst_t *inst =
        (const z52_fp_page_inst_t *)z52_view_page_get_instance(vs, frame);
    z52_ui_shared_ram_t *r = z52_ui_ram();
    uint16_t cnt = frame ? frame->item_count : 0u;
    uint8_t caps = Z52_UI_CAP_STAY_ON_PICK | Z52_UI_CAP_BACK;
    if (cnt == 0u) caps |= Z52_UI_CAP_READONLY;

    if (inst && inst->magic == Z52_FP_INST_MAGIC && inst->last_err != Z52_ASSET_OK) {
        out->title = z52_ui_asset_error_text(inst->last_err, lang);
    } else if (fp && fp->title.en && fp->title.en[0] != '\0') {
        out->title = z52_ui_tr(&fp->title, lang);
    } else {
        out->title = z52_ui_tr(&k_fp_select_file, lang);
    }

    if (frame && inst && inst->magic == Z52_FP_INST_MAGIC) {
        z52_ui_file_picker_format_dir(
            inst->bound_drive, inst->root_dir, inst->sub_path,
            r->subtitle_buf, sizeof(r->subtitle_buf));
        if ((inst->browse_flags & Z52_BROWSE_F_TRUNCATED) != 0u) {
            z52_ui_strlcat(r->subtitle_buf, z52_ui_tr(&k_fp_truncated, lang), sizeof(r->subtitle_buf));
        }
        out->subtitle = r->subtitle_buf;
    } else {
        out->subtitle = NULL;
    }
    out->row_count        = cnt;
    out->cursor           = frame ? frame->row : 0u;
    out->checked_row      = -1;
    out->input_caps       = caps;
    out->show_chevrons    = 1u;
    out->all_disabled     = (cnt == 0u) ? 1u : 0u;
    out->format_row       = row_fmt;
    out->is_row_disabled  = NULL;
    out->format_row_value = NULL;
    out->get_row_control  = NULL;
    out->row_cfg          = row_cfg;
}

/* ---- Standalone Reusable FilePicker ViewStack Page ---- */

static int fp_on_enter(z52_view_stack_t *vs, z52_view_frame_t *frame, const void *cfg) {
    const z52_widget_file_picker_t *fp = (const z52_widget_file_picker_t *)cfg;
    return z52_fp_enter_locked(vs, frame, fp, '\0', 0u, NULL, 0u);
}

static void fp_on_resume(z52_view_stack_t *vs, z52_view_frame_t *frame, const void *cfg) {
    z52_fp_resume_with_cfg(vs, frame, (const z52_widget_file_picker_t *)cfg);
}

static int fp_resolve_row(
    const z52_view_frame_t *frame, uint32_t item_id,
    uint32_t *out_row, uint32_t *out_count, const void *cfg) {
    (void)cfg;
    return z52_fp_resolve_row_with_cfg(z52_ui_view_stack(), frame, item_id, out_row, out_count);
}

static z52_view_result_t fp_on_event(
    const z52_view_stack_t *vs, const z52_view_frame_t *frame,
    const z52_ui_action_t *act, const void *cfg) {
    return z52_fp_event_with_cfg(vs, frame, act, (const z52_widget_file_picker_t *)cfg);
}

static const char *fp_format_row(
    const z52_view_stack_t *vs, const z52_view_frame_t *frame,
    uint32_t row, uint32_t lang, char *buf, uint32_t cap, const void *cfg) {
    return z52_fp_format_row_with_cfg(vs, frame, row, lang, buf, cap, (const z52_widget_file_picker_t *)cfg);
}

static void fp_build_snapshot(
    const z52_view_stack_t *vs, const z52_view_frame_t *frame,
    uint32_t lang, const void *cfg, z52_ui_view_snapshot_t *out) {
    z52_fp_build_snapshot_with_cfg(
        vs, frame, lang, (const z52_widget_file_picker_t *)cfg,
        out, fp_format_row, cfg);
}

const char *z52_widget_file_picker_parent_value(const void *cfg, uint32_t lang, char *buf, uint32_t cap) {
    (void)cfg; (void)lang; (void)buf; (void)cap;
    return "";
}

static int fp_on_commit(
    const z52_view_frame_t *frame, z52_view_commit_t *commit, const void *cfg) {
    const z52_widget_file_picker_t *fp = (const z52_widget_file_picker_t *)cfg;
    if (!frame || !commit || !fp || !fp->on_file_picked) return Z52_COMMIT_ERR_REJECTED;
    z52_view_stack_t *vs = z52_ui_view_stack();
    z52_fp_page_inst_t *inst =
        (z52_fp_page_inst_t *)z52_view_page_get_instance(vs, frame);
    if (!inst || inst->magic != Z52_FP_INST_MAGIC || inst->has_picked_ref == 0u) {
        return Z52_COMMIT_ERR_REJECTED;
    }
    z52_view_result_t pres = fp->on_file_picked(commit->row, &inst->picked_ref, Z52_FP_PICK_CONFIRMED);
    if (pres.op == Z52_VIEW_RES_PUSH && (pres.next_binding || fp->next_binding)) {
        /* Defer push to apply_post_commit_nav() after dispatch_lock is released (zero recursion). */
        commit->post_nav           = Z52_NAV_PUSH;
        commit->pop_target_binding = pres.next_binding ? pres.next_binding : fp->next_binding;
    }
    return Z52_COMMIT_OK;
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
        .on_commit        = fp_on_commit,
        .on_retry_save    = NULL,
        .get_state_ver    = NULL,
        .resolve_item_row = fp_resolve_row,
    },
    .build_snapshot = fp_build_snapshot,
};
