#include "z52_widgets.h"
#include "z52_asset_svc.h"

/*
 * Pure-RO Multi-Layer Asset Manager Widget (UI v4 Phase 3A-3).
 *
 * - Explicit managed volume (Card A / Card B / VFS Q) with same-card-only import/replace/delete.
 * - Reuses file_picker.c page_arena subdirectory browser (zero duplicated directory logic).
 * - Copies independent FileRef + SlotRef into Home frame's page_arena instance.
 * - Enforces in-use protection in UI (disabled/greyed + hint) AND in z52_asset_svc.
 * - Maps structured Z52_ASSET_ERR_* codes to EN/ZH banners (all ZH glyphs verified in face[2]).
 * - ZERO writable .data/.bss, ZERO heap, ZERO libc.
 */

/* Internal file_picker.c shared subdirectory engine */
extern int z52_fp_enter_locked(
    z52_view_stack_t *vs, z52_view_frame_t *frame, const z52_widget_file_picker_t *fp,
    char locked_drive, uint32_t locked_gen, const uint8_t locked_cid[16], uint8_t locked_has_cid);
extern void z52_fp_resume_with_cfg(
    z52_view_stack_t *vs, z52_view_frame_t *frame, const z52_widget_file_picker_t *fp);
extern int z52_fp_resolve_row_with_cfg(
    const z52_view_stack_t *vs, const z52_view_frame_t *frame,
    uint32_t item_id, uint32_t *out_row, uint32_t *out_count);
extern z52_view_result_t z52_fp_event_with_cfg(
    const z52_view_stack_t *vs, const z52_view_frame_t *frame,
    const z52_ui_action_t *act, const z52_widget_file_picker_t *fp);
extern const char *z52_fp_format_row_with_cfg(
    const z52_view_stack_t *vs, const z52_view_frame_t *frame,
    uint32_t row, uint32_t lang, char *buf, uint32_t cap, const z52_widget_file_picker_t *fp);
extern void z52_fp_build_snapshot_with_cfg(
    const z52_view_stack_t *vs, const z52_view_frame_t *frame,
    uint32_t lang, const z52_widget_file_picker_t *fp, z52_ui_view_snapshot_t *out,
    const char *(*row_fmt)(const z52_view_stack_t *, const z52_view_frame_t *, uint32_t, uint32_t, char *, uint32_t, const void *),
    const void *row_cfg);
extern void z52_fp_set_error(z52_view_stack_t *vs, z52_view_frame_t *frame, int32_t err);

/* ---- Bilingual Asset Manager UI strings (all ZH glyphs verified in C1.20 face[2]) ---- */

static const z52_bilingual_text_t k_str_import_sd    = { "从 SD 导入",       "Import from SD" };
static const z52_bilingual_text_t k_str_delete       = { "删除",             "Delete" };
static const z52_bilingual_text_t k_str_card_pfx     = { "管理卡: ",         "Card: " };
static const z52_bilingual_text_t k_str_select_file  = { "选择文件",         "Select file" };
static const z52_bilingual_text_t k_str_save_slot    = { "保存到槽位",       "Save to slot" };
static const z52_bilingual_text_t k_str_del_library  = { "删除槽位",         "Delete from library" };
static const z52_bilingual_text_t k_str_saved_s      = { "已保存 ",          "Saved " };
static const z52_bilingual_text_t k_str_deleted_s    = { "已删除 ",          "Deleted " };
static const z52_bilingual_text_t k_str_cfm_del      = { "确认删除 ",        "Confirm delete " };
static const z52_bilingual_text_t k_str_cfm_rep      = { "确认覆盖 ",        "Confirm replace " };
static const z52_bilingual_text_t k_str_new_slot     = { "    + 新建",       "    + New" };
static const z52_bilingual_text_t k_str_in_use_tag   = { "使用中",           "In use" };
static const z52_bilingual_text_t k_str_no_card      = { "未插入存储卡",     "No card mounted" };

static const z52_widget_page_t k_am_files_page;
static const z52_widget_page_t k_am_options_page;
static const z52_widget_page_t k_am_import_slots_page;
static const z52_widget_page_t k_am_delete_slots_page;

/* Pure-RO internal PageBindings for AssetManager child layers */
static const z52_page_binding_t k_am_files_binding = {
    .page         = &k_am_files_page.base,
    .config       = NULL,
    .feature_id   = 0u,
    .page_id      = 11u,
    .commit_nav   = Z52_NAV_STAY,
    .flags        = Z52_BIND_F_CARD_BOUND | Z52_BIND_F_USES_UI_POOL,
    .arena_budget = 0u,
};
static const z52_page_binding_t k_am_options_binding = {
    .page         = &k_am_options_page.base,
    .config       = NULL,
    .feature_id   = 0u,
    .page_id      = 12u,
    .commit_nav   = Z52_NAV_STAY,
    .flags        = Z52_BIND_F_CARD_BOUND,
    .arena_budget = 0u,
};
static const z52_page_binding_t k_am_import_slots_binding = {
    .page         = &k_am_import_slots_page.base,
    .config       = NULL,
    .feature_id   = 0u,
    .page_id      = 13u,
    .commit_nav   = Z52_NAV_POP_TO,
    .flags        = Z52_BIND_F_CARD_BOUND,
    .arena_budget = 0u,
};
static const z52_page_binding_t k_am_delete_slots_binding = {
    .page         = &k_am_delete_slots_page.base,
    .config       = NULL,
    .feature_id   = 0u,
    .page_id      = 14u,
    .commit_nav   = Z52_NAV_POP_TO,
    .flags        = Z52_BIND_F_CARD_BOUND,
    .arena_budget = 0u,
};

#define Z52_AM_HOME_INST_MAGIC 0x5A35414Du /* "Z5AM" */

typedef struct z52_am_home_inst {
    uint32_t                    magic;
    uint32_t                    home_page_gen;
    const z52_asset_mgr_desc_t *desc;
    const z52_browse_io_t      *browse_io;
    const z52_page_binding_t   *home_binding;
    char                        drives[4];
    uint32_t                    drive_gens[4];
    uint32_t                    drive_count;
    uint32_t                    drive_idx;
    char                        managed_drive;
    uint8_t                     managed_has_cid;
    uint8_t                     has_picked_file;
    uint8_t                     has_occupied;
    uint32_t                    managed_mount_gen;
    uint8_t                     managed_cid[16];
    z52_widget_file_picker_t    fp_cfg;
    z52_file_ref_t              picked_file;
    z52_slot_ref_t              slot_refs[17];
} z52_am_home_inst_t;

/* Find the active Home ancestor instance from ViewStack (zero global raw pointers!) */
static z52_am_home_inst_t *amw_find_home_inst(const z52_view_stack_t *vs) {
    if (!vs || vs->magic != Z52_VIEW_STACK_MAGIC) return NULL;
    for (uint32_t d = vs->depth; d > 0u; d--) {
        const z52_view_frame_t *f = &vs->frames[d - 1u];
        z52_am_home_inst_t *inst = (z52_am_home_inst_t *)z52_view_page_get_instance(vs, f);
        if (inst && inst->magic == Z52_AM_HOME_INST_MAGIC) {
            return inst;
        }
    }
    return NULL;
}

static const z52_asset_mgr_desc_t *amw_active_desc(const z52_view_stack_t *vs, const void *cfg) {
    const z52_am_home_inst_t *am = amw_find_home_inst(vs);
    if (am && am->desc) return am->desc;
    if (cfg) {
        const z52_widget_asset_mgr_t *w = (const z52_widget_asset_mgr_t *)cfg;
        if (w->desc) return w->desc;
    }
    return z52_ui_ram()->am_owner;
}

static uint32_t amw_slot_count(const z52_asset_mgr_desc_t *desc) {
    if (!desc || desc->slot_max < desc->slot_min) return 0u;
    return (desc->slot_max - desc->slot_min) + 1u;
}

static uint32_t amw_count_occupied_on_drive(const z52_asset_mgr_desc_t *desc, char drive) {
    uint32_t occ = 0u;
    if (!desc || !desc->get_slot_info || drive == '\0') return 0u;
    for (uint32_t s = desc->slot_min; s <= desc->slot_max; s++) {
        if (desc->get_slot_info(s, drive, NULL, 0u, NULL, NULL)) occ++;
    }
    return occ;
}

static void amw_read_managed_cid(z52_am_home_inst_t *am) {
    if (!am) return;
    for (uint32_t i = 0u; i < 16u; i++) am->managed_cid[i] = 0u;
    am->managed_has_cid = 0u;
    if (am->managed_drive == '\0') return;
    am->managed_has_cid = (uint8_t)z52_browse_read_cid(am->browse_io, am->managed_drive, am->managed_cid);
}

static void amw_format_drive_slot(char drive, uint32_t slot, uint32_t lang, char *out, uint32_t cap) {
    char dtag[24], num[8];
    z52_ui_format_drive_tag(drive, lang, dtag, sizeof(dtag));
    z52_ui_strlcpy(out, dtag, cap);
    z52_ui_strlcat(out, " - S", cap);
    z52_ui_fmt_u32(num, sizeof(num), slot, 2u);
    z52_ui_strlcat(out, num, cap);
}

static void amw_set_confirm_drive_slot_prompt(
    const z52_bilingual_text_t *prefix, char drive, uint32_t slot, uint32_t lang) {
    char prompt[Z52_UI_ROW_TEXT_CAP];
    char ds[36];
    z52_ui_strlcpy(prompt, z52_ui_tr(prefix, lang), sizeof(prompt));
    amw_format_drive_slot(drive, slot, lang, ds, sizeof(ds));
    z52_ui_strlcat(prompt, ds, sizeof(prompt));
    z52_ui_strlcat(prompt, "?", sizeof(prompt));
    z52_ui_confirm_set_prompt(prompt);
}

static void amw_refresh_drives_and_prepare(z52_view_stack_t *vs, z52_am_home_inst_t *am) {
    if (!am || !am->desc) return;
    char prev_drv = am->managed_drive;
    am->drive_count = 0u;
    (void)z52_browse_detect_drives(am->browse_io, am->drives, am->drive_gens, &am->drive_count);

    if (am->drive_count == 0u) {
        am->managed_drive     = '\0';
        am->managed_mount_gen = 0u;
        am->managed_has_cid   = 0u;
        am->has_occupied      = 0u;
        return;
    }

    uint32_t pick = 0u;
    if (prev_drv != '\0') {
        for (uint32_t i = 0u; i < am->drive_count; i++) {
            if (am->drives[i] == prev_drv) {
                pick = i;
                break;
            }
        }
    }
    am->drive_idx         = pick;
    am->managed_drive     = am->drives[pick];
    am->managed_mount_gen = am->drive_gens[pick];
    amw_read_managed_cid(am);

    if (vs && vs->magic == Z52_VIEW_STACK_MAGIC) {
        vs->bound_drive     = (uint8_t)am->managed_drive;
        vs->bound_mount_gen = am->managed_mount_gen;
    }
    z52_ui_ram()->am_drive = am->managed_drive;

    if (am->desc->import_dir) {
        z52_asset_ensure_dirs(
            1u << (uint32_t)(am->desc->asset_class & 31u),
            am->desc->import_dir,
            NULL,
            NULL);
    }
    if (am->desc->on_prepare_drive) {
        am->desc->on_prepare_drive(am->managed_drive, am->managed_mount_gen);
    }
    am->has_occupied = (amw_count_occupied_on_drive(am->desc, am->managed_drive) > 0u) ? 1u : 0u;
}

static uint32_t amw_home_row_count(const z52_am_home_inst_t *am) {
    if (!am || am->managed_drive == '\0') return 0u;
    uint32_t n = 1u; /* Import from SD */
    if (am->has_occupied) n++; /* Delete */
    if (am->drive_count > 1u) n++; /* Switch managed card */
    return n;
}

/* Home row role decoding: 0=Import, 1=Delete (if occupied), last=SwitchCard (if dual cards) */
#define Z52_AM_HROW_IMPORT 0u
#define Z52_AM_HROW_DELETE 1u
#define Z52_AM_HROW_CARD   2u
#define Z52_AM_HROW_NONE   0xFFu

static uint8_t amw_home_row_role(const z52_am_home_inst_t *am, uint32_t row) {
    if (!am || am->managed_drive == '\0') return Z52_AM_HROW_NONE;
    uint32_t pos = 0u;
    if (row == pos) return Z52_AM_HROW_IMPORT;
    pos++;
    if (am->has_occupied) {
        if (row == pos) return Z52_AM_HROW_DELETE;
        pos++;
    }
    if (am->drive_count > 1u) {
        if (row == pos) return Z52_AM_HROW_CARD;
    }
    return Z52_AM_HROW_NONE;
}

static uint32_t amw_populate_slots(z52_am_home_inst_t *am, int for_import) {
    z52_ui_shared_ram_t *r = z52_ui_ram();
    r->count    = 0u;
    r->new_slot = 0u;
    if (!am || !am->desc || am->managed_drive == '\0') return 0u;
    const z52_asset_mgr_desc_t *d = am->desc;
    for (uint32_t s = d->slot_min; s <= d->slot_max && s <= 16u; ++s) {
        uint32_t crc = 0u, fsz = 0u;
        int occ = d->get_slot_info ? d->get_slot_info(s, am->managed_drive, NULL, 0u, &crc, &fsz) : 0;
        z52_slot_ref_t *sr = &am->slot_refs[s];
        for (uint32_t k = 0u; k < sizeof(*sr); k++) ((uint8_t *)sr)[k] = 0u;
        sr->asset_class = d->asset_class;
        sr->slot        = (uint8_t)s;
        sr->drive       = am->managed_drive;
        sr->occupied    = occ ? 1u : 0u;
        sr->mount_gen   = am->managed_mount_gen;
        sr->full_crc32  = crc;
        sr->file_size   = fsz;
        sr->has_cid     = am->managed_has_cid;
        if (am->managed_has_cid) {
            for (uint32_t k = 0u; k < 16u; k++) sr->cid[k] = am->managed_cid[k];
        }
        if (occ) {
            r->slots[r->count++] = (uint8_t)s;
        } else if (for_import && r->new_slot == 0u) {
            r->new_slot = s;
        }
    }
    if (for_import && r->new_slot != 0u) {
        for (uint32_t i = r->count; i > 0u; --i) {
            r->slots[i] = r->slots[i - 1u];
        }
        r->slots[0] = (uint8_t)r->new_slot;
        r->count++;
    }
    return r->count;
}

/* FilePicker callback when user selects a file inside AssetManager's Files layer */
static z52_view_result_t amw_on_file_picked(
    uint32_t idx, const z52_file_ref_t *ref, const void *user_ctx) {
    (void)idx;
    z52_am_home_inst_t *am = (z52_am_home_inst_t *)user_ctx;
    z52_ui_shared_ram_t *r = z52_ui_ram();
    z52_view_result_t res = {0};
    if (!am || !am->desc || !ref) {
        res.op = Z52_VIEW_RES_CONSUMED;
        return res;
    }
    /* Strict same-volume check: picked file MUST match Home's locked managed drive & mount_gen */
    if (ref->drive != am->managed_drive || ref->mount_gen != am->managed_mount_gen) {
        z52_ui_strlcpy(r->am_status, z52_ui_asset_error_text(Z52_ASSET_ERR_STALE_MOUNT, r->active_lang), sizeof(r->am_status));
        z52_view_stack_t *vs = z52_ui_view_stack();
        z52_fp_set_error(vs, (z52_view_frame_t *)z52_view_current(vs), Z52_ASSET_ERR_STALE_MOUNT);
        res.op = Z52_VIEW_RES_CONSUMED;
        res.dirty_mask = Z52_VIEW_DIRTY_TITLE | Z52_VIEW_DIRTY_STATUS;
        return res;
    }
    {
        volatile uint8_t *dst = (volatile uint8_t *)&am->picked_file;
        const uint8_t *src = (const uint8_t *)ref;
        for (uint32_t ci = 0u; ci < sizeof(*ref); ci++) dst[ci] = src[ci];
    }
    am->has_picked_file = 1u;
    r->option_row       = 0u;

    res.op           = Z52_VIEW_RES_PUSH;
    res.next_binding = (am->desc->option_count > 0u)
        ? &k_am_options_binding
        : &k_am_import_slots_binding;
    res.dirty_mask   = Z52_VIEW_DIRTY_FULL | Z52_VIEW_DIRTY_TITLE;
    return res;
}

static void amw_prepare_fp_cfg(z52_am_home_inst_t *am) {
    for (uint32_t i = 0u; i < sizeof(am->fp_cfg); i++) ((uint8_t *)&am->fp_cfg)[i] = 0u;
    am->fp_cfg.title          = k_str_select_file;
    am->fp_cfg.dir            = am->desc ? am->desc->import_dir : "";
    am->fp_cfg.ext_filter     = am->desc ? am->desc->ext_filter : NULL;
    am->fp_cfg.on_file_picked = amw_on_file_picked;
    am->fp_cfg.user_ctx       = am;
    am->fp_cfg.browse_io      = am->browse_io;
}

/* ---- Home Layer (Depth 1 standalone or Depth 2 nested inside Panel) ---- */

static int amw_home_on_enter(z52_view_stack_t *vs, z52_view_frame_t *frame, const void *cfg) {
    const z52_widget_asset_mgr_t *w = (const z52_widget_asset_mgr_t *)cfg;
    z52_ui_shared_ram_t *r = z52_ui_ram();
    if (!vs || !frame || !w || !w->desc) return Z52_VIEW_ERR_ARG;

    z52_am_home_inst_t *inst = (z52_am_home_inst_t *)z52_view_page_alloc(
        vs, frame, (uint32_t)sizeof(z52_am_home_inst_t), 8u);
    if (!inst) return Z52_VIEW_ERR_OOM;

    for (uint32_t i = 0u; i < sizeof(*inst); i++) ((uint8_t *)inst)[i] = 0u;
    const z52_page_binding_t *b = z52_view_frame_binding(frame);
    inst->magic         = Z52_AM_HOME_INST_MAGIC;
    inst->home_page_gen = frame->page_gen;
    inst->desc          = w->desc;
    inst->browse_io     = w->browse_io;
    inst->home_binding  = b;
    if (z52_view_page_set_instance(vs, frame, inst, (uint32_t)sizeof(*inst)) != Z52_UI_MEM_OK) {
        return Z52_VIEW_ERR_OOM;
    }

    if (r->am_owner != w->desc) {
        r->am_owner = w->desc;
        r->home_row = 0u;
    }
    r->am_home_binding  = b;
    r->am_home_page_gen = frame->page_gen;
    r->option_row       = 0u;
    r->pager_owner      = NULL;
    r->am_status[0]     = '\0';

    amw_refresh_drives_and_prepare(vs, inst);
    amw_prepare_fp_cfg(inst);

    uint16_t cnt = (uint16_t)amw_home_row_count(inst);
    uint16_t cur = (cnt > 0u && r->home_row < cnt) ? (uint16_t)r->home_row : 0u;
    z52_view_frame_set_list(frame, cnt, cur, (cnt > 0u) ? ((uint32_t)cur + 1u) : 0u, 0u);
    return Z52_VIEW_OK;
}

static void amw_home_on_resume(z52_view_stack_t *vs, z52_view_frame_t *frame, const void *cfg) {
    (void)cfg;
    if (!vs || !frame) return;
    z52_ui_shared_ram_t *r = z52_ui_ram();
    z52_am_home_inst_t *inst = (z52_am_home_inst_t *)z52_view_page_get_instance(vs, frame);
    if (!inst || inst->magic != Z52_AM_HOME_INST_MAGIC) return;

    r->am_owner         = inst->desc;
    r->am_home_binding  = inst->home_binding;
    r->am_home_page_gen = inst->home_page_gen;

    amw_refresh_drives_and_prepare(vs, inst);
    amw_prepare_fp_cfg(inst);

    uint16_t cnt = (uint16_t)amw_home_row_count(inst);
    uint16_t cur = (cnt > 0u && frame->row < cnt) ? frame->row : 0u;
    z52_view_frame_set_list(frame, cnt, cur, (cnt > 0u) ? ((uint32_t)cur + 1u) : 0u, 0u);
}

static z52_view_result_t amw_home_on_event(
    const z52_view_stack_t *vs_c, const z52_view_frame_t *frame_c,
    const z52_ui_action_t *act, const void *cfg) {
    (void)cfg;
    z52_view_stack_t *vs = (z52_view_stack_t *)vs_c;
    z52_view_frame_t *frame = (z52_view_frame_t *)frame_c;
    z52_ui_shared_ram_t *r = z52_ui_ram();
    z52_view_result_t res = {0};
    if (!vs || !frame || !act) return res;
    z52_am_home_inst_t *am = (z52_am_home_inst_t *)z52_view_page_get_instance(vs, frame);
    if (!am || am->magic != Z52_AM_HOME_INST_MAGIC || !am->desc) return res;

    if (act->kind == Z52_UI_ACT_CONFIRM || act->kind == Z52_UI_ACT_MOVE_RIGHT) {
        r->am_status[0] = '\0';
        r->home_row = frame->row;
        uint8_t role = amw_home_row_role(am, frame->row);

        if (role == Z52_AM_HROW_CARD && am->drive_count > 1u) {
            /* Switch managed volume: invalidates picked_file, rescans new volume, NEVER changes active asset! */
            am->drive_idx         = (am->drive_idx + 1u) % am->drive_count;
            am->managed_drive     = am->drives[am->drive_idx];
            am->managed_mount_gen = am->drive_gens[am->drive_idx];
            am->has_picked_file   = 0u;
            amw_read_managed_cid(am);
            vs->bound_drive       = (uint8_t)am->managed_drive;
            vs->bound_mount_gen   = am->managed_mount_gen;
            r->am_drive           = am->managed_drive;
            if (am->desc->import_dir) {
                z52_asset_ensure_dirs(
                    1u << (uint32_t)(am->desc->asset_class & 31u),
                    am->desc->import_dir,
                    NULL,
                    NULL);
            }
            if (am->desc->on_prepare_drive) {
                am->desc->on_prepare_drive(am->managed_drive, am->managed_mount_gen);
            }
            am->has_occupied = (amw_count_occupied_on_drive(am->desc, am->managed_drive) > 0u) ? 1u : 0u;
            uint16_t cnt = (uint16_t)amw_home_row_count(am);
            uint16_t cur = (cnt > 0u) ? (uint16_t)(cnt - 1u) : 0u;
            z52_view_frame_set_list(frame, cnt, cur, (uint32_t)cur + 1u, 0u);
            res.op = Z52_VIEW_RES_CONSUMED;
            res.dirty_mask = Z52_VIEW_DIRTY_FULL | Z52_VIEW_DIRTY_TITLE | Z52_VIEW_DIRTY_STATUS;
            return res;
        }
        if (role == Z52_AM_HROW_DELETE) {
            if (amw_populate_slots(am, 0) > 0u) {
                res.op           = Z52_VIEW_RES_PUSH;
                res.next_binding = &k_am_delete_slots_binding;
                res.dirty_mask   = Z52_VIEW_DIRTY_FULL | Z52_VIEW_DIRTY_TITLE;
                return res;
            }
            res.op = Z52_VIEW_RES_CONSUMED;
            res.dirty_mask = Z52_VIEW_DIRTY_FULL;
            return res;
        }
        if (role == Z52_AM_HROW_IMPORT) {
            am->has_picked_file = 0u;
            amw_prepare_fp_cfg(am);
            res.op           = Z52_VIEW_RES_PUSH;
            res.next_binding = &k_am_files_binding;
            res.dirty_mask   = Z52_VIEW_DIRTY_FULL | Z52_VIEW_DIRTY_TITLE;
            return res;
        }
        res.op = Z52_VIEW_RES_CONSUMED;
        return res;
    }
    res.op = Z52_VIEW_RES_DEFAULT;
    return res;
}

static const char *amw_home_format_row(
    const z52_view_stack_t *vs, const z52_view_frame_t *frame,
    uint32_t row, uint32_t lang, char *buf, uint32_t cap, const void *cfg) {
    (void)cfg;
    const z52_am_home_inst_t *am = (const z52_am_home_inst_t *)z52_view_page_get_instance(vs, frame);
    uint8_t role = amw_home_row_role(am, row);
    if (role == Z52_AM_HROW_IMPORT) return z52_ui_tr(&k_str_import_sd, lang);
    if (role == Z52_AM_HROW_DELETE) return z52_ui_tr(&k_str_delete, lang);
    if (role == Z52_AM_HROW_CARD && am) {
        char dtag[24];
        z52_ui_format_drive_tag(am->managed_drive, lang, dtag, sizeof(dtag));
        z52_ui_strlcpy(buf, z52_ui_tr(&k_str_card_pfx, lang), cap);
        z52_ui_strlcat(buf, dtag, cap);
        return buf;
    }
    return "";
}

static void amw_home_build_snapshot(
    const z52_view_stack_t *vs, const z52_view_frame_t *frame,
    uint32_t lang, const void *cfg, z52_ui_view_snapshot_t *out) {
    const z52_widget_asset_mgr_t *w = (const z52_widget_asset_mgr_t *)cfg;
    const z52_am_home_inst_t *am = (const z52_am_home_inst_t *)z52_view_page_get_instance(vs, frame);
    z52_ui_shared_ram_t *r = z52_ui_ram();
    uint16_t cnt = frame ? frame->item_count : 0u;
    uint8_t caps = Z52_UI_CAP_STAY_ON_PICK;
    if (vs && vs->depth > 1u) caps |= Z52_UI_CAP_BACK;
    if (cnt == 0u) caps |= Z52_UI_CAP_READONLY;

    if (r->am_status[0] != '\0') {
        out->title = r->am_status;
    } else if (am && am->managed_drive == '\0') {
        out->title = z52_ui_tr(&k_str_no_card, lang);
    } else {
        out->title = w ? z52_ui_tr(&w->title, lang) : "";
    }

    if (am && am->managed_drive != '\0' && am->desc) {
        char dtag[24], dirbuf[64];
        z52_ui_format_drive_tag(am->managed_drive, lang, dtag, sizeof(dtag));
        z52_ui_file_picker_format_dir(am->managed_drive, am->desc->import_dir, NULL, dirbuf, sizeof(dirbuf));
        z52_ui_strlcpy(r->subtitle_buf, dtag, sizeof(r->subtitle_buf));
        z52_ui_strlcat(r->subtitle_buf, " - ", sizeof(r->subtitle_buf));
        z52_ui_strlcat(r->subtitle_buf, dirbuf, sizeof(r->subtitle_buf));
        out->subtitle = r->subtitle_buf;
    } else {
        out->subtitle = z52_ui_tr(&k_str_no_card, lang);
    }

    out->row_count        = cnt;
    out->cursor           = frame ? frame->row : 0u;
    out->checked_row      = -1;
    out->input_caps       = caps;
    out->show_chevrons    = 1u;
    out->all_disabled     = (cnt == 0u) ? 1u : 0u;
    out->format_row       = amw_home_format_row;
    out->is_row_disabled  = NULL;
    out->format_row_value = NULL;
    out->get_row_control  = NULL;
    out->row_cfg          = cfg;
}

const z52_widget_page_t k_z52_widget_am_home_page = {
    .base = {
        .flags            = 0u,
        .viewport_rows    = 6u,
        .on_enter         = amw_home_on_enter,
        .on_pause         = NULL,
        .on_resume        = amw_home_on_resume,
        .on_exit          = NULL,
        .on_refresh       = NULL,
        .on_event         = amw_home_on_event,
        .on_preview       = NULL,
        .on_cancel        = NULL,
        .on_commit        = NULL,
        .on_retry_save    = NULL,
        .get_state_ver    = NULL,
        .resolve_item_row = NULL,
    },
    .build_snapshot = amw_home_build_snapshot,
};

/* ---- FileBrowser Layer (delegates 100% to file_picker.c locked to Home's managed_drive!) ---- */

static int amw_files_on_enter(z52_view_stack_t *vs, z52_view_frame_t *frame, const void *cfg) {
    (void)cfg;
    z52_am_home_inst_t *am = amw_find_home_inst(vs);
    if (!am || am->managed_drive == '\0') return Z52_VIEW_ERR_ARG;
    return z52_fp_enter_locked(
        vs, frame, &am->fp_cfg,
        am->managed_drive, am->managed_mount_gen,
        am->managed_cid, am->managed_has_cid);
}

static void amw_files_on_resume(z52_view_stack_t *vs, z52_view_frame_t *frame, const void *cfg) {
    (void)cfg;
    z52_am_home_inst_t *am = amw_find_home_inst(vs);
    if (!am) return;
    z52_fp_resume_with_cfg(vs, frame, &am->fp_cfg);
}

static int amw_files_resolve_row(
    const z52_view_frame_t *frame, uint32_t item_id,
    uint32_t *out_row, uint32_t *out_count, const void *cfg) {
    (void)cfg;
    return z52_fp_resolve_row_with_cfg(z52_ui_view_stack(), frame, item_id, out_row, out_count);
}

static z52_view_result_t amw_files_on_event(
    const z52_view_stack_t *vs, const z52_view_frame_t *frame,
    const z52_ui_action_t *act, const void *cfg) {
    (void)cfg;
    z52_am_home_inst_t *am = amw_find_home_inst(vs);
    if (!am) {
        z52_view_result_t r = { .op = Z52_VIEW_RES_POP };
        return r;
    }
    return z52_fp_event_with_cfg(vs, frame, act, &am->fp_cfg);
}

static const char *amw_files_format_row(
    const z52_view_stack_t *vs, const z52_view_frame_t *frame,
    uint32_t row, uint32_t lang, char *buf, uint32_t cap, const void *cfg) {
    (void)cfg;
    const z52_am_home_inst_t *am = amw_find_home_inst(vs);
    if (!am) return "";
    return z52_fp_format_row_with_cfg(vs, frame, row, lang, buf, cap, &am->fp_cfg);
}

static void amw_files_build_snapshot(
    const z52_view_stack_t *vs, const z52_view_frame_t *frame,
    uint32_t lang, const void *cfg, z52_ui_view_snapshot_t *out) {
    const z52_am_home_inst_t *am = amw_find_home_inst(vs);
    if (!am) {
        out->row_count = 0u;
        return;
    }
    z52_fp_build_snapshot_with_cfg(vs, frame, lang, &am->fp_cfg, out, amw_files_format_row, cfg);
}

static const z52_widget_page_t k_am_files_page = {
    .base = {
        .flags            = Z52_VIEW_PAGE_F_CARD_BOUND,
        .viewport_rows    = 6u,
        .on_enter         = amw_files_on_enter,
        .on_pause         = NULL,
        .on_resume        = amw_files_on_resume,
        .on_exit          = NULL,
        .on_refresh       = NULL,
        .on_event         = amw_files_on_event,
        .on_preview       = NULL,
        .on_cancel        = NULL,
        .on_commit        = NULL,
        .on_retry_save    = NULL,
        .get_state_ver    = NULL,
        .resolve_item_row = amw_files_resolve_row,
    },
    .build_snapshot = amw_files_build_snapshot,
};

/* ---- Optional Import Options Layer (uses independent copied am->picked_file!) ---- */

static int amw_options_on_enter(z52_view_stack_t *vs, z52_view_frame_t *frame, const void *cfg) {
    const z52_asset_mgr_desc_t *desc = amw_active_desc(vs, cfg);
    z52_ui_shared_ram_t *r = z52_ui_ram();
    if (!frame || !desc) return Z52_VIEW_ERR_ARG;
    uint16_t cnt = (uint16_t)desc->option_count;
    uint16_t cur = (cnt > 0u && r->option_row < cnt) ? (uint16_t)r->option_row : 0u;
    z52_view_frame_set_list(frame, cnt, cur, (uint32_t)cur + 1u, 0u);
    return Z52_VIEW_OK;
}

static z52_view_result_t amw_options_on_event(
    const z52_view_stack_t *vs, const z52_view_frame_t *frame,
    const z52_ui_action_t *act, const void *cfg) {
    (void)vs; (void)cfg;
    z52_ui_shared_ram_t *r = z52_ui_ram();
    z52_view_result_t res = {0};
    if (!frame || !act) return res;
    if (act->kind == Z52_UI_ACT_CONFIRM || act->kind == Z52_UI_ACT_MOVE_RIGHT) {
        r->option_row = frame->row;
        ((z52_view_frame_t *)frame)->selected_item_id = (uint32_t)frame->row + 1u;
        res.op           = Z52_VIEW_RES_PUSH;
        res.next_binding = &k_am_import_slots_binding;
        res.dirty_mask   = Z52_VIEW_DIRTY_FULL | Z52_VIEW_DIRTY_TITLE;
        return res;
    }
    if (act->kind == Z52_UI_ACT_BACK || act->kind == Z52_UI_ACT_MOVE_LEFT) {
        res.op = Z52_VIEW_RES_POP;
        res.dirty_mask = Z52_VIEW_DIRTY_FULL | Z52_VIEW_DIRTY_TITLE;
        return res;
    }
    res.op = Z52_VIEW_RES_DEFAULT;
    return res;
}

static const char *amw_options_format_row(
    const z52_view_stack_t *vs, const z52_view_frame_t *frame,
    uint32_t row, uint32_t lang, char *buf, uint32_t cap, const void *cfg) {
    (void)frame; (void)buf; (void)cap;
    const z52_asset_mgr_desc_t *desc = amw_active_desc(vs, cfg);
    if (!desc || !desc->options || row >= desc->option_count) return "";
    const z52_import_option_t *opt = &desc->options[row];
    if (lang == FW_LANG_ZH && opt->label_zh && opt->label_zh[0] != '\0') return opt->label_zh;
    return opt->label ? opt->label : "";
}

static void amw_options_build_snapshot(
    const z52_view_stack_t *vs, const z52_view_frame_t *frame,
    uint32_t lang, const void *cfg, z52_ui_view_snapshot_t *out) {
    const z52_asset_mgr_desc_t *desc = amw_active_desc(vs, cfg);
    const z52_am_home_inst_t *am = amw_find_home_inst(vs);
    z52_ui_shared_ram_t *r = z52_ui_ram();
    if (desc && lang == FW_LANG_ZH && desc->option_title_zh && desc->option_title_zh[0] != '\0') {
        out->title = desc->option_title_zh;
    } else if (desc && desc->option_title) {
        out->title = desc->option_title;
    } else {
        out->title = z52_ui_tr(&k_str_select_file, lang);
    }
    if (frame && am && am->has_picked_file) {
        z52_ui_file_picker_format_name(am->picked_file.display_name, r->subtitle_buf, sizeof(r->subtitle_buf));
        out->subtitle = r->subtitle_buf;
    } else {
        out->subtitle = NULL;
    }
    out->row_count        = frame ? frame->item_count : 0u;
    out->cursor           = frame ? frame->row : 0u;
    out->checked_row      = -1;
    out->input_caps       = Z52_UI_CAP_STAY_ON_PICK | Z52_UI_CAP_BACK;
    out->show_chevrons    = 1u;
    out->all_disabled     = 0u;
    out->format_row       = amw_options_format_row;
    out->is_row_disabled  = NULL;
    out->format_row_value = NULL;
    out->get_row_control  = NULL;
    out->row_cfg          = cfg;
}

static const z52_widget_page_t k_am_options_page = {
    .base = {
        .flags            = Z52_VIEW_PAGE_F_CARD_BOUND,
        .viewport_rows    = 6u,
        .on_enter         = amw_options_on_enter,
        .on_pause         = NULL,
        .on_resume        = NULL,
        .on_exit          = NULL,
        .on_refresh       = NULL,
        .on_event         = amw_options_on_event,
        .on_preview       = NULL,
        .on_cancel        = NULL,
        .on_commit        = NULL,
        .on_retry_save    = NULL,
        .get_state_ver    = NULL,
        .resolve_item_row = NULL,
    },
    .build_snapshot = amw_options_build_snapshot,
};

/* ---- Target Import Slots & Delete Slots (in-use protection + verified POP_TO) ---- */

static int amw_slot_is_in_use(const z52_am_home_inst_t *am, uint32_t slot) {
    if (!am || !am->desc || !am->desc->is_slot_in_use || am->managed_drive == '\0') return 0;
    return am->desc->is_slot_in_use(slot, am->managed_drive) ? 1 : 0;
}

static uint8_t amw_slots_row_disabled(uint32_t row, const void *cfg) {
    (void)cfg;
    const z52_view_stack_t *vs = z52_ui_view_stack();
    const z52_am_home_inst_t *am = amw_find_home_inst(vs);
    z52_ui_shared_ram_t *r = z52_ui_ram();
    if (!am || row >= r->count) return 1u;
    uint32_t slot = r->slots[row];
    if (slot == r->new_slot && r->new_slot != 0u) return 0u;
    return amw_slot_is_in_use(am, slot) ? 1u : 0u;
}

static int amw_import_slots_on_enter(z52_view_stack_t *vs, z52_view_frame_t *frame, const void *cfg) {
    (void)cfg;
    z52_am_home_inst_t *am = amw_find_home_inst(vs);
    if (!frame || !am || !am->desc) return Z52_VIEW_ERR_ARG;
    uint32_t cnt = amw_populate_slots(am, 1);
    uint16_t cur = 0u;
    for (uint32_t i = 0u; i < cnt; i++) {
        if (!amw_slots_row_disabled(i, NULL)) { cur = (uint16_t)i; break; }
    }
    z52_view_frame_set_list(frame, (uint16_t)cnt, cur, (cnt > 0u) ? (uint32_t)z52_ui_ram()->slots[cur] : 0u, 0u);
    return Z52_VIEW_OK;
}

static int amw_delete_slots_on_enter(z52_view_stack_t *vs, z52_view_frame_t *frame, const void *cfg) {
    (void)cfg;
    z52_am_home_inst_t *am = amw_find_home_inst(vs);
    if (!frame || !am || !am->desc) return Z52_VIEW_ERR_ARG;
    uint32_t cnt = amw_populate_slots(am, 0);
    uint16_t cur = 0u;
    for (uint32_t i = 0u; i < cnt; i++) {
        if (!amw_slots_row_disabled(i, NULL)) { cur = (uint16_t)i; break; }
    }
    z52_view_frame_set_list(frame, (uint16_t)cnt, cur, (cnt > 0u) ? (uint32_t)z52_ui_ram()->slots[cur] : 0u, 0u);
    return Z52_VIEW_OK;
}

static z52_view_result_t amw_slots_on_event_common(
    const z52_view_stack_t *vs, const z52_view_frame_t *frame, const z52_ui_action_t *act, int deleting) {
    z52_ui_shared_ram_t *r = z52_ui_ram();
    const z52_am_home_inst_t *am = amw_find_home_inst(vs);
    z52_view_result_t res = {0};
    if (!frame || !act || !am) return res;

    if (act->kind == Z52_UI_ACT_CONFIRM || act->kind == Z52_UI_ACT_MOVE_RIGHT) {
        if (frame->row >= r->count) {
            res.op = Z52_VIEW_RES_CONSUMED;
            return res;
        }
        uint32_t slot = r->slots[frame->row];
        /* Hard in-use protection: NEVER bypass via confirm or auto-disable! */
        if ((deleting || slot != r->new_slot) && amw_slot_is_in_use(am, slot)) {
            z52_ui_strlcpy(r->am_status, z52_ui_asset_error_text(Z52_ASSET_ERR_IN_USE, r->active_lang), sizeof(r->am_status));
            z52_view_set_status((z52_view_stack_t *)vs, frame->page_gen, Z52_STATUS_WARN, Z52_ASSET_ERR_IN_USE);
            res.op = Z52_VIEW_RES_CONSUMED;
            res.dirty_mask = Z52_VIEW_DIRTY_TITLE | Z52_VIEW_DIRTY_STATUS;
            return res;
        }
        if (!deleting && slot == r->new_slot) {
            res.op              = Z52_VIEW_RES_COMMIT;
            res.post_nav        = Z52_NAV_POP_TO;
            res.next_binding    = r->am_home_binding;
            res.target_page_gen = r->am_home_page_gen;
            res.param           = slot;
            res.item_id         = slot;
            res.value           = 0;
            res.dirty_mask      = Z52_VIEW_DIRTY_FULL | Z52_VIEW_DIRTY_STATUS;
            return res;
        }
        amw_set_confirm_drive_slot_prompt(
            deleting ? &k_str_cfm_del : &k_str_cfm_rep,
            am->managed_drive, slot, r->active_lang);
        res.op              = Z52_VIEW_RES_BEGIN_CONFIRM;
        res.post_nav        = Z52_NAV_POP_TO;
        res.next_binding    = r->am_home_binding;
        res.target_page_gen = r->am_home_page_gen;
        res.param           = slot;
        res.item_id         = slot;
        res.value           = deleting ? 1 : 0;
        res.dirty_mask      = Z52_VIEW_DIRTY_ROW | Z52_VIEW_DIRTY_STATUS;
        return res;
    }
    if (act->kind == Z52_UI_ACT_BACK || act->kind == Z52_UI_ACT_MOVE_LEFT) {
        res.op = Z52_VIEW_RES_POP;
        res.dirty_mask = Z52_VIEW_DIRTY_FULL | Z52_VIEW_DIRTY_TITLE;
        return res;
    }
    res.op = Z52_VIEW_RES_DEFAULT;
    return res;
}

static z52_view_result_t amw_import_slots_on_event(
    const z52_view_stack_t *vs, const z52_view_frame_t *frame,
    const z52_ui_action_t *act, const void *cfg) {
    (void)cfg;
    return amw_slots_on_event_common(vs, frame, act, 0);
}

static z52_view_result_t amw_delete_slots_on_event(
    const z52_view_stack_t *vs, const z52_view_frame_t *frame,
    const z52_ui_action_t *act, const void *cfg) {
    (void)cfg;
    return amw_slots_on_event_common(vs, frame, act, 1);
}

static int amw_slots_on_commit_common(
    const z52_view_frame_t *frame, z52_view_commit_t *commit, const void *cfg, int deleting) {
    (void)frame; (void)cfg;
    z52_view_stack_t *vs = z52_ui_view_stack();
    z52_am_home_inst_t *am = amw_find_home_inst(vs);
    z52_ui_shared_ram_t *r = z52_ui_ram();
    if (!am || !am->desc || !commit) return Z52_COMMIT_ERR_REJECTED;

    uint32_t slot = commit->target_slot;
    if (slot < am->desc->slot_min || slot > am->desc->slot_max || slot > 16u) {
        return Z52_COMMIT_ERR_REJECTED;
    }

    int32_t rc = Z52_ASSET_ERR_ARG;
    if (deleting) {
        if (!am->desc->delete_slot) return Z52_COMMIT_ERR_REJECTED;
        rc = am->desc->delete_slot(&am->slot_refs[slot]);
    } else {
        if (!am->desc->import_file || !am->has_picked_file) return Z52_COMMIT_ERR_REJECTED;
        if (am->desc->option_count > 0u && (!am->desc->options || r->option_row >= am->desc->option_count)) {
            return Z52_COMMIT_ERR_REJECTED;
        }
        rc = am->desc->import_file(
            &am->picked_file,
            &am->slot_refs[slot],
            am->desc->option_count ? am->desc->options[r->option_row].value : 0u);
    }

    if (rc == Z52_ASSET_OK) {
        char ds[36];
        amw_format_drive_slot(am->managed_drive, slot, r->active_lang, ds, sizeof(ds));
        z52_ui_strlcpy(r->am_status, z52_ui_tr(deleting ? &k_str_deleted_s : &k_str_saved_s, r->active_lang), sizeof(r->am_status));
        z52_ui_strlcat(r->am_status, ds, sizeof(r->am_status));
        commit->post_nav           = Z52_NAV_POP_TO;
        commit->pop_target_binding = r->am_home_binding;
        commit->pop_target_gen     = r->am_home_page_gen;
        return Z52_COMMIT_OK;
    }
    if (rc == Z52_ASSET_ERR_COMMITTED_STALE) {
        /* Committed on disk, cache refresh failed -> show rescan banner & exit slots (NEVER re-submit!) */
        z52_ui_strlcpy(r->am_status, z52_ui_asset_error_text(rc, r->active_lang), sizeof(r->am_status));
        commit->post_nav           = Z52_NAV_POP_TO;
        commit->pop_target_binding = r->am_home_binding;
        commit->pop_target_gen     = r->am_home_page_gen;
        return Z52_COMMIT_OK;
    }

    /* Uncommitted failure -> map structured error to EN/ZH and stay on Slots page */
    z52_ui_strlcpy(r->am_status, z52_ui_asset_error_text(rc, r->active_lang), sizeof(r->am_status));
    return Z52_COMMIT_ERR_REJECTED;
}

static int amw_import_slots_on_commit(
    const z52_view_frame_t *frame, z52_view_commit_t *commit, const void *cfg) {
    return amw_slots_on_commit_common(frame, commit, cfg, 0);
}

static int amw_delete_slots_on_commit(
    const z52_view_frame_t *frame, z52_view_commit_t *commit, const void *cfg) {
    return amw_slots_on_commit_common(frame, commit, cfg, 1);
}

static void amw_clamp_utf8_units(char *dst, uint32_t cap, const char *src, uint32_t max_units) {
    if (!dst || cap == 0u) return;
    if (!src) { dst[0] = '\0'; return; }
    uint32_t total = 0u;
    const char *p = src;
    while (*p != '\0') {
        uint32_t cp = z52_ui_utf8_next(&p);
        total += (cp >= 0x80u) ? 2u : 1u;
    }
    if (total <= max_units) {
        z52_ui_strlcpy(dst, src, cap);
        return;
    }
    uint32_t lim = (max_units > 3u) ? (max_units - 3u) : max_units;
    uint32_t units = 0u, out = 0u;
    p = src;
    while (*p != '\0') {
        const char *prev = p;
        uint32_t cp = z52_ui_utf8_next(&p);
        uint32_t w = (cp >= 0x80u) ? 2u : 1u;
        uint32_t blen = (uint32_t)(p - prev);
        if (units + w > lim || out + blen + 4u >= cap) break;
        for (uint32_t k = 0u; k < blen; k++) dst[out++] = prev[k];
        units += w;
    }
    if (max_units > 3u && out + 3u < cap) {
        dst[out++] = '.'; dst[out++] = '.'; dst[out++] = '.';
    }
    dst[out] = '\0';
}

static const char *amw_slots_format_row_common(
    const z52_view_stack_t *vs, const z52_view_frame_t *frame,
    uint32_t row, uint32_t lang, char *buf, uint32_t cap, const void *cfg, int deleting) {
    (void)frame; (void)cfg;
    const z52_am_home_inst_t *am = amw_find_home_inst(vs);
    z52_ui_shared_ram_t *r = z52_ui_ram();
    if (!am || !am->desc || row >= r->count) return "";
    uint32_t slot = r->slots[row];
    int confirm = (vs && vs->edit.mode == Z52_VIEW_EDIT_CONFIRM && vs->edit.target_slot == slot);
    if (confirm) {
        char ds[36];
        amw_format_drive_slot(am->managed_drive, slot, lang, ds, sizeof(ds));
        z52_ui_strlcpy(buf, z52_ui_tr(deleting ? &k_str_cfm_del : &k_str_cfm_rep, lang), cap);
        z52_ui_strlcat(buf, ds, cap);
        z52_ui_strlcat(buf, "?", cap);
        return buf;
    }
    char num[8];
    z52_ui_strlcpy(buf, "S", cap);
    z52_ui_fmt_u32(num, sizeof(num), slot, 2u);
    z52_ui_strlcat(buf, num, cap);
    if (!deleting && slot == r->new_slot) {
        z52_ui_strlcat(buf, z52_ui_tr(&k_str_new_slot, lang), cap);
    } else {
        char name[32] = {0};
        char short_name[32] = {0};
        if (am->desc->get_slot_info) {
            am->desc->get_slot_info(slot, am->managed_drive, name, sizeof(name), NULL, NULL);
        }
        amw_clamp_utf8_units(short_name, sizeof(short_name), name, 24u);
        z52_ui_strlcat(buf, "  ", cap);
        z52_ui_strlcat(buf, short_name, cap);
    }
    return buf;
}

static const char *amw_slots_format_row_value(
    const z52_view_stack_t *vs, const z52_view_frame_t *frame,
    uint32_t row, uint32_t lang, char *buf, uint32_t cap, const void *cfg) {
    (void)frame;
    (void)cfg;
    if (!buf || cap == 0u) return "";
    buf[0] = '\0';
    const z52_am_home_inst_t *am = amw_find_home_inst(vs);
    z52_ui_shared_ram_t *r = z52_ui_ram();
    if (!am || row >= r->count) return "";
    uint32_t slot = (uint32_t)r->slots[row];
    if (amw_slot_is_in_use(am, slot)) {
        z52_ui_strlcpy(buf, z52_ui_tr(&k_str_in_use_tag, lang), cap);
    }
    return buf;
}

static const char *amw_import_slots_format_row(
    const z52_view_stack_t *vs, const z52_view_frame_t *frame,
    uint32_t row, uint32_t lang, char *buf, uint32_t cap, const void *cfg) {
    return amw_slots_format_row_common(vs, frame, row, lang, buf, cap, cfg, 0);
}

static const char *amw_delete_slots_format_row(
    const z52_view_stack_t *vs, const z52_view_frame_t *frame,
    uint32_t row, uint32_t lang, char *buf, uint32_t cap, const void *cfg) {
    return amw_slots_format_row_common(vs, frame, row, lang, buf, cap, cfg, 1);
}

static int amw_all_rows_disabled(uint16_t cnt) {
    if (cnt == 0u) return 1;
    for (uint32_t i = 0u; i < (uint32_t)cnt; i++) {
        if (!amw_slots_row_disabled(i, NULL)) return 0;
    }
    return 1;
}

static void amw_import_slots_build_snapshot(
    const z52_view_stack_t *vs, const z52_view_frame_t *frame,
    uint32_t lang, const void *cfg, z52_ui_view_snapshot_t *out) {
    const z52_am_home_inst_t *am = amw_find_home_inst(vs);
    z52_ui_shared_ram_t *r = z52_ui_ram();
    uint16_t cnt = frame ? frame->item_count : 0u;
    int all_dis = amw_all_rows_disabled(cnt);

    out->title = (vs && frame && vs->status_page_gen == frame->page_gen && r->am_status[0])
        ? r->am_status
        : z52_ui_tr(&k_str_save_slot, lang);

    if (frame && am && am->has_picked_file) {
        char dtag[24], fname[48];
        z52_ui_format_drive_tag(am->managed_drive, lang, dtag, sizeof(dtag));
        z52_ui_file_picker_format_name(am->picked_file.display_name, fname, sizeof(fname));
        z52_ui_strlcpy(r->subtitle_buf, dtag, sizeof(r->subtitle_buf));
        z52_ui_strlcat(r->subtitle_buf, " - ", sizeof(r->subtitle_buf));
        z52_ui_strlcat(r->subtitle_buf, fname, sizeof(r->subtitle_buf));
        out->subtitle = r->subtitle_buf;
    } else if (frame && frame->row < r->count && amw_slots_row_disabled(frame->row, NULL)) {
        out->subtitle = z52_ui_asset_error_text(Z52_ASSET_ERR_IN_USE, lang);
    } else {
        out->subtitle = NULL;
    }

    out->row_count        = cnt;
    out->cursor           = frame ? frame->row : 0u;
    out->checked_row      = -1;
    out->input_caps       = Z52_UI_CAP_STAY_ON_PICK | Z52_UI_CAP_BACK | (all_dis ? Z52_UI_CAP_READONLY : 0u);
    out->show_chevrons    = 0u;
    out->all_disabled     = all_dis ? 1u : 0u;
    out->format_row       = amw_import_slots_format_row;
    out->is_row_disabled  = amw_slots_row_disabled;
    out->format_row_value = amw_slots_format_row_value;
    out->get_row_control  = NULL;
    out->row_cfg          = cfg;
}

static void amw_delete_slots_build_snapshot(
    const z52_view_stack_t *vs, const z52_view_frame_t *frame,
    uint32_t lang, const void *cfg, z52_ui_view_snapshot_t *out) {
    const z52_am_home_inst_t *am = amw_find_home_inst(vs);
    z52_ui_shared_ram_t *r = z52_ui_ram();
    uint16_t cnt = frame ? frame->item_count : 0u;
    int all_dis = amw_all_rows_disabled(cnt);

    out->title = (vs && frame && vs->status_page_gen == frame->page_gen && r->am_status[0])
        ? r->am_status
        : z52_ui_tr(&k_str_del_library, lang);

    if (all_dis && cnt > 0u) {
        out->subtitle = z52_ui_asset_error_text(Z52_ASSET_ERR_IN_USE, lang);
    } else if (frame && am && am->managed_drive != '\0') {
        z52_ui_format_drive_tag(am->managed_drive, lang, r->subtitle_buf, sizeof(r->subtitle_buf));
        out->subtitle = r->subtitle_buf;
    } else {
        out->subtitle = NULL;
    }

    out->row_count        = cnt;
    out->cursor           = frame ? frame->row : 0u;
    out->checked_row      = -1;
    out->input_caps       = Z52_UI_CAP_STAY_ON_PICK | Z52_UI_CAP_BACK | (all_dis ? Z52_UI_CAP_READONLY : 0u);
    out->show_chevrons    = 0u;
    out->all_disabled     = all_dis ? 1u : 0u;
    out->format_row       = amw_delete_slots_format_row;
    out->is_row_disabled  = amw_slots_row_disabled;
    out->format_row_value = amw_slots_format_row_value;
    out->get_row_control  = NULL;
    out->row_cfg          = cfg;
}

static const z52_widget_page_t k_am_import_slots_page = {
    .base = {
        .flags            = Z52_VIEW_PAGE_F_CARD_BOUND,
        .viewport_rows    = 6u,
        .on_enter         = amw_import_slots_on_enter,
        .on_pause         = NULL,
        .on_resume        = NULL,
        .on_exit          = NULL,
        .on_refresh       = NULL,
        .on_event         = amw_import_slots_on_event,
        .on_preview       = NULL,
        .on_cancel        = NULL,
        .on_commit        = amw_import_slots_on_commit,
        .on_retry_save    = NULL,
        .get_state_ver    = NULL,
        .resolve_item_row = NULL,
    },
    .build_snapshot = amw_import_slots_build_snapshot,
};

static const z52_widget_page_t k_am_delete_slots_page = {
    .base = {
        .flags            = Z52_VIEW_PAGE_F_CARD_BOUND,
        .viewport_rows    = 6u,
        .on_enter         = amw_delete_slots_on_enter,
        .on_pause         = NULL,
        .on_resume        = NULL,
        .on_exit          = NULL,
        .on_refresh       = NULL,
        .on_event         = amw_delete_slots_on_event,
        .on_preview       = NULL,
        .on_cancel        = NULL,
        .on_commit        = amw_delete_slots_on_commit,
        .on_retry_save    = NULL,
        .get_state_ver    = NULL,
        .resolve_item_row = NULL,
    },
    .build_snapshot = amw_delete_slots_build_snapshot,
};

const char *z52_widget_am_parent_value(const void *cfg, uint32_t lang, char *buf, uint32_t cap) {
    (void)lang;
    const z52_widget_asset_mgr_t *w = (const z52_widget_asset_mgr_t *)cfg;
    if (!w || !w->desc || !buf || cap == 0u) return "";
    char drv = z52_ui_ram()->am_drive;
    if (drv == '\0') {
        char drives[4];
        uint32_t gens[4];
        uint32_t dcnt = 0u;
        (void)z52_browse_detect_drives(w->browse_io, drives, gens, &dcnt);
        drv = (dcnt > 0u) ? drives[0] : '\0';
    }
    char num[8];
    z52_ui_fmt_u32(num, sizeof(num), amw_count_occupied_on_drive(w->desc, drv), 1u);
    z52_ui_strlcpy(buf, num, cap);
    z52_ui_strlcat(buf, "/", cap);
    z52_ui_fmt_u32(num, sizeof(num), amw_slot_count(w->desc), 1u);
    z52_ui_strlcat(buf, num, cap);
    return buf;
}
