#include "z52_menu_kit.h"
#include "z52_mem.h"
#include "fw_platform_backend.h"

#define Z52_FN(f) ((uint64_t)(uintptr_t)(f))

/* Internal generic dispatchers invoked by generated trampolines in z52_menu_gen.h */
static uint64_t z52_menu_parent_entry(
    void *window, uint32_t target, uint64_t (*stock_entry)(void *), uint32_t unhide_custom);
static uint64_t z52_menu_parent_refresh(
    void *window, uint32_t target, uint64_t (*stock_refresh)(void *));
static uint64_t z52_menu_sub_entry_domain(
    void *window, uint32_t sub_domain, uint64_t (*stock_entry)(void *));
static uint64_t z52_menu_sub_exit_domain(
    void *window, uint32_t sub_domain, uint64_t (*stock_exit)(void *));
static void     z52_menu_open_custom(uint32_t item_idx);
void            z52_menu_restore_stock_sub(struct z52_nav *n);
uint32_t        z52_menu_guard_custom(void);
uint32_t        z52_menu_guard_parent(void);
void            z52_menu_pick_custom(struct z52_nav *n);
void            z52_menu_back_custom(struct z52_nav *n);
void            z52_menu_dial_dec_custom(struct z52_nav *n);
void            z52_menu_dial_inc_custom(struct z52_nav *n);
void            z52_menu_panel_up_custom(struct z52_nav *n);
void            z52_menu_panel_down_custom(struct z52_nav *n);
void            z52_menu_panel_left_custom(struct z52_nav *n);
void            z52_menu_panel_right_custom(struct z52_nav *n);
void            z52_menu_panel_ok_custom(struct z52_nav *n);
void            z52_menu_panel_menu_custom(struct z52_nav *n);
void            z52_menu_panel_back_custom(struct z52_nav *n);
uint64_t        z52_menu_confirm_entry(void *window);
void            z52_menu_confirm_yes(struct z52_nav *n);
void            z52_menu_confirm_no(struct z52_nav *n);

#include "z52_menu_gen.h"

static const uint64_t k_sub_page_va[Z52_SUB_DOMAIN_COUNT] = {
    FW_SUB_PHOTO_PAGE_VA,   /* Z52_SUB_DOMAIN_PHOTO  (0x0BC) */
    FW_SUB_PAGE_VA,         /* Z52_SUB_DOMAIN_VIDEO  (0x114) */
    FW_SUB_CUSTOM_PAGE_VA,  /* Z52_SUB_DOMAIN_CUSTOM (0x23F) */
    FW_SUB_SETUP_PAGE_VA,   /* Z52_SUB_DOMAIN_SETUP  (0x2D7) */
};

static const uint32_t k_sub_page_id[Z52_SUB_DOMAIN_COUNT] = {
    0x0BCu,
    0x114u,
    0x23Fu,
    0x2D7u,
};

/* ---- Dedicated 64 KiB GUI Pool Initialization (SSOT from layout.toml + z52_ram_slots.h) ---- */

static void ensure_ui_pool_initialized(void) {
    z52_ui_mem_t *mem = z52_ui_mem();
    if (z52_ui_mem_is_valid(mem)) {
        return;
    }
#if defined(Z52_UI_MENU_USES_POOL) && (Z52_UI_MENU_USES_POOL != 0u)
#  ifndef Z52_RAM_UI_POOL_VA
#    error "Z52_RAM_UI_POOL_VA must be provided by generated z52_ram_slots.h"
#  endif
    _Static_assert(
        Z52_MM_UI_POOL_PAGE_ARENA_SIZE + Z52_MM_UI_POOL_OBJ_BLOCK_SIZE + Z52_MM_UI_POOL_DRAW_BATCH_SIZE ==
            Z52_MM_UI_POOL_SIZE,
        "UI pool partition sizes must equal Z52_MM_UI_POOL_SIZE");
    _Static_assert(Z52_RAM_UI_POOL_SIZE == Z52_MM_UI_POOL_SIZE, "Z52_RAM_UI_POOL_SIZE mismatch");
    (void)z52_ui_mem_init(
        mem,
        (void *)(uintptr_t)Z52_RAM_UI_POOL_VA,
        Z52_MM_UI_POOL_PAGE_ARENA_SIZE,
        Z52_MM_UI_POOL_OBJ_BLOCK_SIZE,
        Z52_MM_UI_POOL_DRAW_BATCH_SIZE);
#else
    (void)z52_ui_mem_init(mem, NULL, 0u, 0u, 0u);
#endif
}

/* ---- Bilingual UTF-8 (mode=4) Text Storage & Per-Script Font Binding ---- */

static int is_allowed_font_slot(uint32_t slot) {
    if (slot >= Z52_MENU_SLOT_FONT_FIRST && slot <= Z52_MENU_SLOT_FONT_LAST) {
        return 1;
    }
    if (slot >= Z52_MM_TEXT_SLOT_LEAF_VAL_BASE && slot <= Z52_MM_TEXT_SLOT_LEAF_VAL_MAX) {
        return 1;
    }
    return 0;
}

static void apply_font_record(uint32_t slot, uint32_t rec_idx, uint32_t base_style, uint32_t lang, int keep_size_align) {
    if (!is_allowed_font_slot(slot) || rec_idx >= 6u) {
        return;
    }
    uint64_t cache = fw_font_cache();
    uint64_t record = (uint64_t)(uintptr_t)&z52_ui_ram()->font_recs[rec_idx][0];
    if (cache != FW_FONT_CACHE_VA || record < cache ||
        ((record - cache) & 15u) != 0u || ((record - cache) >> 4) > 0x7FFFFFFFull) {
        return;
    }
    uint32_t face = fw_font_face(lang, FW_MENU_REF_LABEL_ID);
    if (face >= 24u) {
        return;
    }
    const volatile uint64_t *from = (const volatile uint64_t *)(uintptr_t)(cache + (uint64_t)base_style * 16u);
    uint64_t lo = from[0];
    uint64_t hi = from[1];
    if (lo == 0ULL && hi == 0ULL) {
        return;
    }
    if (keep_size_align) {
        lo = (lo & ~0xFFull) | (uint64_t)face;
    } else {
        uint32_t size = fw_font_size(lang, FW_MENU_REF_LABEL_ID);
        uint8_t horiz = 0u, vert = 0u;
        fw_font_align(lang, FW_MENU_REF_LABEL_ID, &horiz, &vert);
        if (!size || size > 64u || !horiz || vert != 100u) {
            return;
        }
        lo = (lo & ~0xFFFFFFull) | (uint64_t)face | ((uint64_t)size << 8) | ((uint64_t)horiz << 16);
    }
    volatile uint64_t *to = (volatile uint64_t *)(uintptr_t)record;
    to[0] = lo;
    to[1] = hi;
    z52_mem_wmb();
    *(volatile uint32_t *)(uintptr_t)(FW_STYLE_WORDS_VA + (uint64_t)slot * 24u + 16u) =
        (uint32_t)((record - cache) >> 4);
}

void z52_menu_bind_utf8(void *w, uint32_t slot) {
    if (!w) return;
    if (*(volatile const uint32_t *)((const uint8_t *)w + 0x0Cu) != 4u) {
        fw_widget_clear_text(w);
        fw_widget_init_dyn_text(w);
        fw_widget_set_text_mode(w, 4u, slot);
    } else {
        fw_widget_set_text_mode(w, 4u, 0u);
        fw_widget_set_text_mode(w, 4u, slot);
    }
}

static void store_utf8_sanitized_short(const char *s, uint32_t slot, uint32_t style, int is_zh) {
    if (!is_zh) {
        fw_text_store_utf8(s, slot, style);
        return;
    }
    char tmp[Z52_UI_ROW_TEXT_CAP];
    uint32_t n = 0u;
    for (const char *p = s; *p != '\0' && n + 1u < sizeof(tmp); ++p) {
        unsigned char c = (unsigned char)*p;
        tmp[n++] = (c < 0x80u) ? (char)z52_ui_sanitize_zh_ascii_cp((uint32_t)c) : (char)c;
    }
    tmp[n] = '\0';
    fw_text_store_utf8(tmp, slot, style);
}

static void menu_store_utf8_ext(const char *s, uint32_t slot, uint32_t style, int is_zh) {
    if (slot >= Z52_LIST_SUBTITLE && slot < Z52_LIST_SUBTITLE + Z52_UI_EXT_TEXT_SLOTS) {
        fw_text_store_utf8("", slot, style);
        uint16_t *dst = z52_ui_ram()->ext_u16_buf[slot - Z52_LIST_SUBTITLE];
        uint32_t n = 0u;
        const char *p = s;
        while (*p != '\0' && n < Z52_UI_EXT_TEXT_MAX_U16) {
            uint32_t cp = z52_ui_utf8_next(&p);
            if (is_zh && cp < 0x80u) {
                cp = z52_ui_sanitize_zh_ascii_cp(cp);
            }
            dst[n++] = (cp <= 0xFFFFu) ? (uint16_t)cp : (uint16_t)'?';
        }
        dst[n] = 0u;
        z52_mem_wmb();
        uint64_t desc = FW_STYLE_WORDS_VA + (uint64_t)slot * 24u;
        *(volatile uint64_t *)(uintptr_t)(desc + 8u) = (uint64_t)(uintptr_t)dst;
        *(volatile uint32_t *)(uintptr_t)(desc + 0u) = n;
        z52_mem_wmb();
    } else {
        store_utf8_sanitized_short(s, slot, style, is_zh);
    }
}

void z52_menu_set_label(const char *text, uint32_t slot) {
    const char *s = text ? text : "";
    int is_zh = z52_ui_has_non_ascii(s);
    menu_store_utf8_ext(s, slot, FW_TEXT_STYLE_LABEL, is_zh);
    if (is_zh) {
        apply_font_record(slot, 1u, FW_TEXT_STYLE_LABEL, FW_LANG_ZH, 0);
    } else {
        apply_font_record(slot, 0u, FW_TEXT_STYLE_LABEL, FW_LANG_EN, 0);
    }
}

void z52_menu_set_title(const char *text, uint32_t slot) {
    const char *s = text ? text : "";
    int is_zh = z52_ui_has_non_ascii(s);
    menu_store_utf8_ext(s, slot, FW_TEXT_STYLE_TITLE, is_zh);
    if (is_zh) {
        apply_font_record(slot, 3u, FW_TEXT_STYLE_TITLE, FW_LANG_ZH, 1);
    } else {
        apply_font_record(slot, 2u, FW_TEXT_STYLE_TITLE, FW_LANG_EN, 1);
    }
}

void z52_menu_set_value(const char *short_text, uint32_t slot) {
    const char *s = short_text ? short_text : "";
    int is_zh = z52_ui_has_non_ascii(s);
    if (slot == Z52_LIST_SUBTITLE) {
        menu_store_utf8_ext(s, slot, FW_TEXT_STYLE_VALUE, is_zh);
    } else {
        store_utf8_sanitized_short(s, slot, FW_TEXT_STYLE_VALUE, is_zh);
    }
    if (is_zh) {
        apply_font_record(slot, 4u, FW_TEXT_STYLE_VALUE, FW_LANG_ZH, 1);
    }
}

void z52_menu_refresh_all_texts(void) {
    uint32_t lang = z52_ui_effective_lang();
    z52_ui_shared_ram_t *r = z52_ui_ram();
    r->active_lang = lang;
    for (uint32_t i = 0u; i < Z52_MENU_ITEM_COUNT; i++) {
        const z52_menu_entry_t *entry = &k_z52_menu_entries[i];
        const char *title_txt = z52_ui_tr(&entry->title, lang);
        const void *root_cfg = entry->root_binding ? entry->root_binding->config : NULL;
        const char *val_txt = entry->format_parent_value
            ? entry->format_parent_value(root_cfg, lang, r->value_buf, sizeof(r->value_buf))
            : "";
        z52_menu_set_label(title_txt, entry->label_slot);
        z52_menu_set_value(val_txt, entry->value_slot);
    }
}

static uint32_t utf8_display_units(const char *src) {
    if (!src) return 0u;
    uint32_t total = 0u;
    const char *p = src;
    while (*p != '\0') {
        uint32_t cp = z52_ui_utf8_next(&p);
        total += (cp >= 0x80u) ? 2u : 1u;
    }
    return total;
}

static void clamp_leaf_value_utf8(char *dst, uint32_t cap, const char *src, uint32_t max_units) {
    if (!dst || cap == 0u) return;
    if (!src) { dst[0] = '\0'; return; }
    if (utf8_display_units(src) <= max_units) {
        z52_ui_strlcpy(dst, src, cap);
        return;
    }
    uint32_t lim = (max_units > 3u) ? (max_units - 3u) : max_units;
    uint32_t units = 0u, out = 0u;
    const char *p = src;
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

static void mark_list_container_dirty(void *window) {
    void *container = fw_be_win_list_container(window);
    if (container) {
        (void)fw_gui_container_mark_dirty(container, 1u);
    }
}

/* ---- Native GUI Overlay Object & Vector Draw Batch Lifecycle (Phase 3A-2, on-demand linked) ---- */

#if defined(Z52_UI_MENU_USES_VG) && (Z52_UI_MENU_USES_VG != 0u)
#  if !defined(Z52_UI_MENU_USES_POOL) || (Z52_UI_MENU_USES_POOL == 0u)
#    error "Z52_UI_MENU_USES_VG requires Z52_UI_MENU_USES_POOL (ui_pool obj_block + draw_batch)"
#  endif

#include "z52_gui_object.h"
#include "z52_ui_draw.h"

_Static_assert(sizeof(z52_gui_mount_t) <= sizeof(((z52_ui_shared_ram_t *)0)->gui_mount_storage),
               "gui_mount_storage must fit z52_gui_mount_t");

static inline z52_gui_mount_t *z52_ui_gui_mount(void) {
    return (z52_gui_mount_t *)(void *)&z52_ui_ram()->gui_mount_storage[0];
}

static int menu_vg_batch_acquire(void *ctx, uint64_t *out_token, const void **out_ptr, uint32_t *out_len) {
    z52_ui_mem_t *mem = (z52_ui_mem_t *)ctx;
    z52_ui_batch_handle_t bh = {0u, 0u};
    if (z52_ui_mem_batch_acquire_read(mem, &bh, out_ptr, out_len, NULL) != Z52_UI_MEM_OK) {
        return 0;
    }
    *out_token = ((uint64_t)bh.gen << 32u) | (uint64_t)bh.slot;
    return 1;
}

static void menu_vg_batch_release(void *ctx, uint64_t token) {
    z52_ui_mem_t *mem = (z52_ui_mem_t *)ctx;
    z52_ui_batch_handle_t bh;
    bh.slot = (uint32_t)(token & 0xFFFFFFFFULL);
    bh.gen  = (uint32_t)(token >> 32u);
    (void)z52_ui_mem_batch_release_read(mem, bh);
}

/* Lock-free native container->draw_v2 wrapper:
 * Ensures any native partial repaint (e.g. touchscreen focus move, EVF/LCD switch)
 * always re-composites our VG overlay on top of sibling row widgets, and rebuilds the
 * VG draw batch using cached row rects if touch changed the native highlight cursor. */
static uint32_t z52_menu_container_draw_wrap(
    void *container, const int16_t *clip_xyxy, uint32_t (*pred)(void)) {
    z52_ui_shared_ram_t *r = z52_ui_ram();
    z52_gui_mount_t *gm = z52_ui_gui_mount();
    z52_gui_draw_fn_t orig = z52_gui_obj_saved_container_draw(gm);

    if (gm->magic == Z52_GUI_MOUNT_MAGIC &&
        gm->state == Z52_GUI_ST_MOUNTED &&
        gm->container == container &&
        gm->draw_enabled &&
        !gm->fault_latched &&
        gm->native_obj) {
        if (gm->window && r->gui_row_count > 0u) {
            const uint8_t *w = (const uint8_t *)gm->window;
            uint32_t native_cur = (uint32_t)*(const volatile uint16_t *)(w + 0x32u) +
                                  (uint32_t)*(const volatile uint16_t *)(w + 0x58u);
            if (native_cur != r->gui_last_cursor) {
                z52_view_stack_t *vs = z52_ui_view_stack();
                const z52_view_frame_t *top = z52_view_current(vs);
                z52_ui_mem_t *mem = z52_ui_mem();
                z52_ui_view_snapshot_t snap;
                if (top && z52_ui_mem_is_valid(mem) &&
                    z52_widget_build_top_snapshot(vs, r->active_lang, &snap) &&
                    snap.get_row_control != NULL) {
                    if (vs->edit.mode != Z52_VIEW_EDIT_NUMBER && native_cur < (uint32_t)snap.row_count) {
                        vs->frames[vs->depth - 1u].row = (uint16_t)native_cur;
                    }
                    z52_ui_batch_handle_t bh = {0u, 0u};
                    void *bptr = NULL;
                    uint32_t bcap = 0u;
                    if (z52_ui_mem_batch_begin_write(mem, &bh, &bptr, &bcap) == Z52_UI_MEM_OK) {
                        r->gui_batch_seq++;
                        if (r->gui_batch_seq == 0u) r->gui_batch_seq = 1u;
                        z52_vg_builder_t builder;
                        if (z52_vg_builder_begin(&builder, bptr, bcap, r->gui_batch_seq, r->gui_handle_gen, top->page_gen, NULL) == Z52_VG_OK) {
                            z52_vg_rect_t union_bounds = { 0, 0, 0, 0 };
                            int has_bounds = 0;
                            uint32_t n = (uint32_t)r->gui_row_count;
                            if (n > 9u) n = 9u;
                            for (uint32_t i = 0u; i < n; i++) {
                                z52_vg_rect_t rr = {
                                    r->gui_row_rects[i][0], r->gui_row_rects[i][1],
                                    r->gui_row_rects[i][2], r->gui_row_rects[i][3]
                                };
                                if (z52_vg_rect_is_empty(&rr)) continue;
                                z52_ui_control_t ctrl;
                                z52_mem_zero(&ctrl, sizeof(ctrl));
                                if (snap.get_row_control(i, snap.row_cfg, &ctrl) && ctrl.kind != Z52_UI_CTRL_NONE) {
                                    z52_ui_row_layout_t lay;
                                    z52_ui_draw_compute_row_layout(&rr, ctrl.kind, snap.format_row_value != NULL, &lay);
                                    if (!snap.all_disabled && i == native_cur) {
                                        ctrl.flags |= Z52_UI_CTRL_F_FOCUSED;
                                    }
                                    (void)z52_ui_draw_emit_control(&builder, &lay.ctrl_rect, &ctrl);
                                    z52_vg_rect_union(&union_bounds, &has_bounds, &lay.ctrl_rect);
                                }
                            }
                            uint32_t used_b = 0u, needed_b = 0u;
                            if (z52_vg_builder_finish(&builder, &used_b, &needed_b) == Z52_VG_OK) {
                                if (z52_ui_mem_batch_publish(mem, bh, used_b, r->gui_batch_seq) == Z52_UI_MEM_OK) {
                                    z52_gui_handle_t gh = { r->gui_handle_gen };
                                    (void)z52_gui_obj_notify_batch(gm, gh, has_bounds ? &union_bounds : NULL);
                                    r->gui_last_cursor = native_cur;
                                }
                            } else {
                                (void)z52_ui_mem_batch_discard(mem, bh, needed_b);
                            }
                        } else {
                            (void)z52_ui_mem_batch_discard(mem, bh, bcap + 1u);
                        }
                    }
                }
            }
        }
        /* Always mark overlay dirty so sibling row repaints never erase our VG controls */
        fw_be_gui_obj_mark_dirty(gm->native_obj, 1u);
        z52_mem_wmb();
    }

    return orig ? orig(container, clip_xyxy, pred) : 0u;
}

static void teardown_gui_overlay(int target_valid) {
    z52_ui_shared_ram_t *r = z52_ui_ram();
    z52_ui_mem_t *mem = z52_ui_mem();
    z52_gui_mount_t *gm = z52_ui_gui_mount();
    if (z52_ui_mem_is_valid(mem)) {
        (void)z52_ui_mem_batch_unpublish(mem);
    }
    if (gm->magic != Z52_GUI_MOUNT_MAGIC || r->gui_handle_gen == 0u) {
        return;
    }
    z52_gui_handle_t gh = { r->gui_handle_gen };
    (void)z52_gui_obj_revoke(gm, gh);
    int rc = z52_gui_obj_remove_and_reclaim(gm, gh, target_valid);
    if (rc == Z52_GUI_OK) {
        if (r->gui_obj_handle.gen != 0u && z52_ui_mem_is_valid(mem)) {
            (void)z52_ui_mem_obj_release(mem, r->gui_obj_handle);
        }
        r->gui_obj_handle.slot = 0u;
        r->gui_obj_handle.gen  = 0u;
        r->gui_handle_gen      = 0u;
    } else if (rc == Z52_GUI_ERR_QUARANTINED) {
        if (r->gui_obj_handle.gen != 0u && z52_ui_mem_is_valid(mem)) {
            (void)z52_ui_mem_obj_quarantine(mem, r->gui_obj_handle);
        }
        r->gui_obj_handle.slot = 0u;
        r->gui_obj_handle.gen  = 0u;
        r->gui_handle_gen      = 0u;
    } else if (rc == Z52_GUI_ERR_BUSY) {
        if (r->gui_obj_handle.gen != 0u && z52_ui_mem_is_valid(mem)) {
            (void)z52_ui_mem_obj_retire(mem, r->gui_obj_handle);
        }
    }
}

static int ensure_gui_overlay_mounted(void *window, uint32_t page_id) {
    z52_ui_shared_ram_t *r = z52_ui_ram();
    z52_ui_mem_t *mem = z52_ui_mem();
    z52_gui_mount_t *gm = z52_ui_gui_mount();
    void *container = fw_be_win_list_container(window);
    if (!window || !container || !z52_ui_mem_is_valid(mem)) {
        return 0;
    }
    z52_gui_mount_init(gm);
    if (gm->state == Z52_GUI_ST_MOUNTED &&
        gm->window == window &&
        gm->container == container &&
        r->gui_handle_gen != 0u) {
        return 1;
    }
    if (gm->state != Z52_GUI_ST_UNMOUNTED) {
        teardown_gui_overlay(gm->window == window ? 1 : 0);
        if (gm->state != Z52_GUI_ST_UNMOUNTED) {
            return 0;
        }
    }

    z52_ui_obj_handle_t obj_h = {0u, 0u};
    void *obj_ptr = NULL;
    uint32_t obj_sz = 0u;
    if (z52_ui_mem_obj_acquire(mem, &obj_h, &obj_ptr, &obj_sz) != Z52_UI_MEM_OK) {
        return 0;
    }
    z52_gui_batch_consumer_t consumer;
    consumer.ctx     = mem;
    consumer.acquire = menu_vg_batch_acquire;
    consumer.release = menu_vg_batch_release;

    z52_gui_handle_t gh = {0u};
    int prc = z52_gui_obj_prepare(
        gm, window, container, page_id, obj_ptr, obj_sz, NULL, &consumer, NULL, NULL, &gh);
    if (prc != Z52_GUI_OK) {
        (void)z52_ui_mem_obj_release(mem, obj_h);
        return 0;
    }

    int mrc = z52_gui_obj_mount(gm, gh);
    if (mrc != Z52_GUI_OK) {
        if (gm->state == Z52_GUI_ST_UNMOUNTED) {
            (void)z52_ui_mem_obj_release(mem, obj_h);
        } else {
            r->gui_obj_handle = obj_h;
            r->gui_handle_gen = gh.mount_gen;
            teardown_gui_overlay(1);
        }
        return 0;
    }
    r->gui_obj_handle = obj_h;
    r->gui_handle_gen = gh.mount_gen;
    z52_gui_obj_install_container_draw_wrap(gm, gh, z52_menu_container_draw_wrap);
    return 1;
}

static void teardown_gui_overlay_for_window(void *window) {
    z52_gui_mount_t *gm = z52_ui_gui_mount();
    if (gm->magic == Z52_GUI_MOUNT_MAGIC && gm->window == window && window != NULL) {
        teardown_gui_overlay(1);
    }
}

static void reset_gui_fault_for_new_page(void) {
    z52_gui_mount_t *gm = z52_ui_gui_mount();
    if (gm->magic == Z52_GUI_MOUNT_MAGIC && gm->state == Z52_GUI_ST_UNMOUNTED) {
        gm->fault_latched = 0u;
    }
}

static uint32_t menu_glyph_px(uint32_t cp) {
    if (cp >= 0x80u) return 36u;
    if (cp == 'W' || cp == 'M' || cp == 'w' || cp == 'm') return 24u;
    if (cp >= 'A' && cp <= 'Z') return 22u;
    if (cp == 'i' || cp == 'l' || cp == 'I' || cp == '1' || cp == ' ') return 12u;
    if (cp == '(' || cp == ')' || cp == '[' || cp == ']' ||
        cp == '/' || cp == '.' || cp == ',' || cp == ':' || cp == '-' || cp == 't' || cp == 'f') {
        return 14u;
    }
    return 18u;
}

static uint32_t estimate_menu_text_px(const char *src) {
    if (!src) return 0u;
    uint32_t px = 0u;
    const char *p = src;
    while (*p != '\0') {
        px += menu_glyph_px(z52_ui_utf8_next(&p));
    }
    return px;
}

static void clamp_leaf_value_px(
    char *dst, uint32_t cap, const char *src, uint32_t max_px, uint32_t max_u16) {
    if (!dst || cap == 0u) return;
    if (!src) { dst[0] = '\0'; return; }
    uint32_t total_px = 0u, total_u16 = 0u;
    {
        const char *p = src;
        while (*p != '\0') {
            total_px += menu_glyph_px(z52_ui_utf8_next(&p));
            total_u16++;
        }
    }
    if (total_px <= max_px && total_u16 <= max_u16) {
        z52_ui_strlcpy(dst, src, cap);
        return;
    }
    const uint32_t ell_px = 39u; /* "..." = 3 * ~13px */
    uint32_t lim_px  = (max_px > ell_px) ? (max_px - ell_px) : max_px;
    uint32_t lim_u16 = (max_u16 > 3u) ? (max_u16 - 3u) : max_u16;
    uint32_t px = 0u, u16 = 0u, out = 0u;
    const char *p = src;
    while (*p != '\0') {
        const char *prev = p;
        uint32_t cp = z52_ui_utf8_next(&p);
        uint32_t w = menu_glyph_px(cp);
        uint32_t blen = (uint32_t)(p - prev);
        if (px + w > lim_px || u16 + 1u > lim_u16 || out + blen + 4u >= cap) break;
        for (uint32_t k = 0u; k < blen; k++) dst[out++] = prev[k];
        px += w;
        u16++;
    }
    if (max_px > ell_px && max_u16 > 3u && out + 3u < cap) {
        dst[out++] = '.'; dst[out++] = '.'; dst[out++] = '.';
    }
    dst[out] = '\0';
}

static void sync_leaf_layout_and_vg(
    void *window, const z52_menu_entry_t *entry, const z52_ui_view_snapshot_t *snap, uint32_t cursor) {
    if (!window || !entry || !snap) return;
    z52_ui_shared_ram_t *r = z52_ui_ram();
    z52_ui_mem_t *mem = z52_ui_mem();
    z52_gui_mount_t *gm = z52_ui_gui_mount();
    uint32_t visible = (snap->row_count <= entry->capacity) ? (uint32_t)snap->row_count : entry->capacity;

    if (!snap->get_row_control && !snap->format_row_value) {
        int had_vg = (gm->magic == Z52_GUI_MOUNT_MAGIC && gm->state == Z52_GUI_ST_MOUNTED);
        if (z52_ui_mem_is_valid(mem)) {
            (void)z52_ui_mem_batch_unpublish(mem);
        }
        if (had_vg && gm->native_obj) {
            fw_be_gui_obj_mark_dirty(gm->native_obj, 0u);
            mark_list_container_dirty(window);
        }
        /* Hide any inherited 0x4B19 right-value widgets and restore full row label text width
         * when a non-VG child page (e.g. List/FilePicker) shares the native sub-page window. */
        for (uint32_t i = 0u; i < visible; i++) {
            void *val_w = fw_row_value(window, entry->opt_item_base + i, FW_MENU_VALUE_WIDGET);
            if (val_w) {
                fw_widget_show(val_w, 0u);
            }
            void *row_w = fw_widget_find(entry->opt_item_base + i, (uint8_t *)window + 0x18);
            if (row_w) {
                int16_t raw_rr[4] = {0, 0, 0, 0};
                int16_t lbl_r[4]  = {0, 0, 0, 0};
                fw_be_widget_get_rect(row_w, raw_rr);
                fw_be_widget_get_text_rect(row_w, lbl_r);
                int16_t full_x1 = (int16_t)(raw_rr[2] - 16);
                if (raw_rr[2] > raw_rr[0] + 48 && full_x1 > lbl_r[0] + 32 && lbl_r[2] < full_x1) {
                    lbl_r[2] = full_x1;
                    fw_be_widget_set_text_rect(row_w, lbl_r);
                }
            }
        }
        return;
    }

    /* Fault-latch recovery (03a2_graphics.md): if a previous draw latched a VG error,
     * revoke & remove the faulted overlay on this GUI dispatch and refresh the affected
     * container background while keeping text, values, layout, and input 100% intact. */
    int fault_stopped = (gm->magic == Z52_GUI_MOUNT_MAGIC && gm->fault_latched != 0u);
    if (fault_stopped && gm->state != Z52_GUI_ST_UNMOUNTED) {
        teardown_gui_overlay(gm->window == window ? 1 : 0);
    }

    int mounted = 0;
    if (!fault_stopped && snap->get_row_control) {
        mounted = ensure_gui_overlay_mounted(window, k_sub_page_id[entry->sub_domain]);
    } else {
        int had_vg = (gm->magic == Z52_GUI_MOUNT_MAGIC && gm->state == Z52_GUI_ST_MOUNTED);
        if (z52_ui_mem_is_valid(mem)) {
            (void)z52_ui_mem_batch_unpublish(mem);
        }
        if (had_vg && gm->native_obj) {
            fw_be_gui_obj_mark_dirty(gm->native_obj, 0u);
            mark_list_container_dirty(window);
        }
    }

    const z52_view_stack_t *vs = z52_ui_view_stack();
    const z52_view_frame_t *top = z52_view_current(vs);
    uint32_t page_gen = top ? top->page_gen : 0u;

    z52_ui_batch_handle_t bh = {0u, 0u};
    void *bptr = NULL;
    uint32_t bcap = 0u;
    int has_batch = 0;
    z52_vg_builder_t builder;
    if (mounted && snap->get_row_control && z52_ui_mem_is_valid(mem)) {
        int brc = z52_ui_mem_batch_begin_write(mem, &bh, &bptr, &bcap);
        if (brc == Z52_UI_MEM_OK) {
            r->gui_batch_seq++;
            if (r->gui_batch_seq == 0u) r->gui_batch_seq = 1u;
            if (z52_vg_builder_begin(&builder, bptr, bcap, r->gui_batch_seq, r->gui_handle_gen, page_gen, NULL) == Z52_VG_OK) {
                has_batch = 1;
            } else {
                (void)z52_ui_mem_batch_discard(mem, bh, bcap + 1u);
                (void)z52_ui_mem_batch_unpublish(mem);
                mark_list_container_dirty(window);
            }
        } else {
            /* All draw batches busy (fast dial turn): withdraw stale graphics & refresh native rows */
            (void)z52_ui_mem_batch_unpublish(mem);
            mark_list_container_dirty(window);
        }
    }

    z52_vg_rect_t union_bounds = { 0, 0, 0, 0 };
    int has_bounds = 0;
    uint32_t lang = r->active_lang;
    r->gui_row_count = (visible <= 9u) ? (uint8_t)visible : 9u;
    r->gui_last_cursor = cursor;

    for (uint32_t i = 0u; i < visible; i++) {
        void *row_w = fw_widget_find(entry->opt_item_base + i, (uint8_t *)window + 0x18);
        if (!row_w) {
            if (i < 9u) {
                r->gui_row_rects[i][0] = r->gui_row_rects[i][1] = 0;
                r->gui_row_rects[i][2] = r->gui_row_rects[i][3] = 0;
            }
            continue;
        }

        int16_t raw_rr[4] = {0, 0, 0, 0};
        fw_be_widget_get_rect(row_w, raw_rr);
        if (i < 9u) {
            for (uint32_t k = 0u; k < 4u; k++) r->gui_row_rects[i][k] = raw_rr[k];
        }
        z52_vg_rect_t row_rect = { raw_rr[0], raw_rr[1], raw_rr[2], raw_rr[3] };
        if (z52_vg_rect_is_empty(&row_rect)) continue;

        z52_ui_control_t ctrl;
        z52_mem_zero(&ctrl, sizeof(ctrl));
        int has_ctrl = (snap->get_row_control && snap->get_row_control(i, snap->row_cfg, &ctrl) &&
                        ctrl.kind != Z52_UI_CTRL_NONE);

        const char *val_txt = "";
        int has_val_slot = (snap->format_row_value != NULL &&
                            entry->val_slot_count > 0u &&
                            i < (uint32_t)entry->val_slot_count);
        if (has_val_slot) {
            val_txt = snap->format_row_value(vs, top, i, lang, r->leaf_val_buf, sizeof(r->leaf_val_buf), snap->row_cfg);
            if (!val_txt) val_txt = "";
        }
        int show_val = (has_val_slot && val_txt[0] != '\0');

        z52_ui_row_layout_t lay;
        z52_ui_draw_compute_row_layout(&row_rect, has_ctrl ? ctrl.kind : Z52_UI_CTRL_NONE, show_val, &lay);

        void *val_w = fw_row_value(window, entry->opt_item_base + i, FW_MENU_VALUE_WIDGET);
        if (val_w) {
            if (show_val && !z52_vg_rect_is_empty(&lay.val_rect)) {
                /* Dynamically split label vs right-value column from the actual left label pixel width
                 * so short labels (e.g. "灵敏度") grant full remaining width to the right value instead
                 * of needlessly truncating with large empty gaps. */
                const char *left_lbl = snap->format_row
                    ? snap->format_row(vs, top, i, lang, r->row_buf, sizeof(r->row_buf), snap->row_cfg)
                    : "";
                uint32_t lbl_px = estimate_menu_text_px(left_lbl);
                int32_t vx1 = (int32_t)lay.val_rect.x1;
                int32_t span = vx1 - (int32_t)row_rect.x0;
                int32_t min_vw = (span > 240) ? (span / 3) : (span / 2);
                int32_t max_vx0 = vx1 - min_vw;
                int32_t min_vx0 = (int32_t)row_rect.x0 + 64;
                int32_t dyn_vx0 = (int32_t)row_rect.x0 + 14 + (int32_t)lbl_px + 14;
                if (dyn_vx0 < min_vx0) dyn_vx0 = min_vx0;
                if (dyn_vx0 > max_vx0) dyn_vx0 = max_vx0;
                if (dyn_vx0 < vx1) {
                    lay.val_rect.x0 = (int16_t)dyn_vx0;
                    lay.label_max_x = (int16_t)(dyn_vx0 - 10);
                }

                char clamped_val[64];
                int32_t avail_px = (int32_t)lay.val_rect.x1 - (int32_t)lay.val_rect.x0 - 6;
                if (avail_px < 48) avail_px = 48;
                clamp_leaf_value_px(clamped_val, sizeof(clamped_val), val_txt, (uint32_t)avail_px, 23u);
                uint32_t vslot = (uint32_t)entry->val_slot_base + i;
                z52_menu_set_value(clamped_val, vslot);
                int16_t cur_vr[4] = {0, 0, 0, 0};
                fw_be_widget_get_rect(val_w, cur_vr);
                int16_t new_vr[4] = {
                    lay.val_rect.x0,
                    (cur_vr[3] > cur_vr[1]) ? cur_vr[1] : lay.val_rect.y0,
                    lay.val_rect.x1,
                    (cur_vr[3] > cur_vr[1]) ? cur_vr[3] : lay.val_rect.y1,
                };
                fw_be_widget_set_rect_full(val_w, new_vr);
                fw_widget_set_align(val_w, FW_WIDGET_ALIGN_RIGHT);
                z52_menu_bind_utf8(val_w, vslot);
                fw_widget_show(val_w, 1u);
                fw_be_gui_obj_mark_dirty(val_w, 1u);
                fw_be_gui_obj_mark_dirty(row_w, 1u);
            } else {
                fw_widget_show(val_w, 0u);
                fw_be_gui_obj_mark_dirty(val_w, 1u);
                fw_be_gui_obj_mark_dirty(row_w, 1u);
            }
        }

        /* Synchronize left label text rect (+0xC0) to current column budget (both clamp & restore) */
        {
            int16_t lbl_r[4] = {0, 0, 0, 0};
            fw_be_widget_get_text_rect(row_w, lbl_r);
            int16_t target_x1 = (has_ctrl || show_val) ? lay.label_max_x : (int16_t)(row_rect.x1 - 16);
            if (target_x1 > (int16_t)(row_rect.x1 - 12)) {
                target_x1 = (int16_t)(row_rect.x1 - 12);
            }
            if (target_x1 > lbl_r[0] + 32 && lbl_r[2] != target_x1) {
                lbl_r[2] = target_x1;
                fw_be_widget_set_text_rect(row_w, lbl_r);
            }
        }

        if (has_ctrl && has_batch) {
            if (!snap->all_disabled && i == cursor) {
                ctrl.flags |= Z52_UI_CTRL_F_FOCUSED;
            }
            (void)z52_ui_draw_emit_control(&builder, &lay.ctrl_rect, &ctrl);
            z52_vg_rect_union(&union_bounds, &has_bounds, &lay.ctrl_rect);
        }
    }

    if (has_batch) {
        uint32_t used_b = 0u, needed_b = 0u;
        if (z52_vg_builder_finish(&builder, &used_b, &needed_b) == Z52_VG_OK) {
            if (z52_ui_mem_batch_publish(mem, bh, used_b, r->gui_batch_seq) == Z52_UI_MEM_OK) {
                z52_gui_handle_t gh = { r->gui_handle_gen };
                if (z52_gui_obj_notify_batch(gm, gh, has_bounds ? &union_bounds : NULL) == Z52_GUI_ERR_FAULT) {
                    teardown_gui_overlay(1);
                }
            }
        } else {
            /* Command overflow: discard incomplete batch, record required bytes, refresh native rows */
            (void)z52_ui_mem_batch_discard(mem, bh, needed_b);
            (void)z52_ui_mem_batch_unpublish(mem);
            mark_list_container_dirty(window);
        }
    }
}

#else

static inline void teardown_gui_overlay(int target_valid) { (void)target_valid; }
static inline void teardown_gui_overlay_for_window(void *window) { (void)window; }
static inline void reset_gui_fault_for_new_page(void) {}
static inline void sync_leaf_layout_and_vg(
    void *window, const z52_menu_entry_t *entry, const z52_ui_view_snapshot_t *snap, uint32_t cursor) {
    (void)window; (void)entry; (void)snap; (void)cursor;
}

#endif /* Z52_UI_MENU_USES_VG */

/* ---- Native Sub-Page Descriptor & Capability-Driven Event Table Selection ---- */

__attribute__((noinline)) static void set_sub_descriptor_for(
    uint32_t sub_domain, uint64_t elements, uint64_t items, uint64_t events, uint16_t count, uint32_t clean_hdr) {
    if (sub_domain >= Z52_SUB_DOMAIN_COUNT) {
        return;
    }
    uint64_t page_va = k_sub_page_va[sub_domain];
    if (clean_hdr) {
        *(volatile uint64_t *)(uintptr_t)(page_va + 0x00ULL) = FW_SUB_HDR_CLEAN_LIST;
    }
    *(volatile uint64_t *)(uintptr_t)(page_va + 0x08ULL) = elements;
    *(volatile uint64_t *)(uintptr_t)(page_va + 0x10ULL) = items;
    *(volatile uint64_t *)(uintptr_t)(page_va + 0x18ULL) = events;
    if (clean_hdr) {
        int has_footer = (elements == (uint64_t)(uintptr_t)z52_menu_sub_elements_panel);
        *(volatile uint64_t *)(uintptr_t)(page_va + 0x20ULL) = FW_SUB_GEOM_CLEAN_20 | (uint64_t)count;
        *(volatile uint64_t *)(uintptr_t)(page_va + 0x28ULL) = has_footer ? FW_SUB_GEOM_PANEL_28 : FW_SUB_GEOM_CLEAN_28;
        *(volatile uint64_t *)(uintptr_t)(page_va + 0x30ULL) = has_footer ? FW_SUB_GEOM_PANEL_30 : FW_SUB_GEOM_CLEAN_30;
    } else {
        *(volatile uint16_t *)(uintptr_t)(page_va + 0x20ULL) = count;
    }
    z52_mem_wmb();
}

/* Select native event table from capability bitmask + active edit state:
 * - DIAL or EDIT in active edit mode -> z52_menu_ev_panel_edit (MENU 0x2AA cancels draft with 0 writes)
 * - DIAL or EDIT in browse mode -> z52_menu_ev_panel (MENU 0x2AA keeps exact stock native close to LiveView)
 * - BACK only (nested List/FilePicker/AssetManager) -> z52_menu_ev_nested
 * - STAY / single-shot Choice/List -> z52_menu_ev_stay (exits via 0x6E3 ONLY on Z52_VIEW_EVT_CLOSED) */
static const uint64_t *select_events_for_snapshot(const z52_ui_view_snapshot_t *snap) {
    if (!snap) {
        return z52_menu_ev_stay;
    }
    if ((snap->input_caps & (Z52_UI_CAP_DIAL | Z52_UI_CAP_EDIT)) != 0u) {
        const z52_view_stack_t *vs = z52_ui_view_stack();
        if (vs->magic == Z52_VIEW_STACK_MAGIC &&
            (vs->edit.mode == Z52_VIEW_EDIT_NUMBER || vs->edit.mode == Z52_VIEW_EDIT_CONFIRM)) {
            return z52_menu_ev_panel_edit;
        }
        return z52_menu_ev_panel;
    }
    if ((snap->input_caps & Z52_UI_CAP_BACK) != 0u) {
        return z52_menu_ev_nested;
    }
    return z52_menu_ev_stay;
}

static int find_active_custom_item_in_domain(uint32_t sub_domain) {
    if (sub_domain >= Z52_SUB_DOMAIN_COUNT) {
        return -1;
    }
    uint64_t page_va   = k_sub_page_va[sub_domain];
    uint64_t cur_items = *(volatile const uint64_t *)(uintptr_t)(page_va + 0x10ULL);
    for (uint32_t i = 0u; i < Z52_MENU_ITEM_COUNT; i++) {
        if (k_z52_menu_entries[i].sub_domain == sub_domain &&
            cur_items == (uint64_t)(uintptr_t)k_z52_menu_entries[i].sub_items) {
            return (int)i;
        }
    }
    return -1;
}

/* ---- Parent Menu Entry & Refresh Hooks ---- */

static uint32_t estimate_value_px(const char *s) {
    if (!s) return 0u;
    uint32_t w = 0u;
    const char *p = s;
    while (*p != '\0') {
        uint32_t cp = z52_ui_utf8_next(&p);
        if (cp >= 0x80u) {
            w += 32u;
        } else if (cp >= 'A' && cp <= 'Z') {
            w += 20u;
        } else if (cp == ' ') {
            w += 10u;
        } else {
            w += 16u;
        }
    }
    return w;
}

static void fit_parent_value_widget(void *val_w, const char *val_txt) {
    if (!val_w) {
        return;
    }
    uint32_t est_w = estimate_value_px(val_txt);
    fw_widget_set_align(val_w, (est_w > 104u) ? FW_WIDGET_ALIGN_RIGHT : FW_WIDGET_ALIGN_CENTER);
}

static void bind_target_rows(void *window, uint32_t target, int do_refresh) {
    if (do_refresh) {
        z52_menu_refresh_all_texts();
    }
    uint32_t lang = z52_ui_effective_lang();
    z52_ui_shared_ram_t *r = z52_ui_ram();
    for (uint32_t i = 0u; i < Z52_MENU_ITEM_COUNT; i++) {
        const z52_menu_entry_t *entry = &k_z52_menu_entries[i];
        if (entry->target != target) {
            continue;
        }
        void *row_w = fw_widget_find(entry->parent_item_id, (uint8_t *)window + 0x18);
        void *val_w = fw_row_value(window, entry->parent_item_id, FW_MENU_VALUE_WIDGET);
        if (val_w) {
            const void *root_cfg = entry->root_binding ? entry->root_binding->config : NULL;
            const char *val_txt = entry->format_parent_value
                ? entry->format_parent_value(root_cfg, lang, r->value_buf, sizeof(r->value_buf))
                : "";
            fit_parent_value_widget(val_w, val_txt);
            z52_menu_bind_utf8(val_w, entry->value_slot);
        }
        if (target == Z52_MENU_TARGET_CUSTOM) {
            void *badge_w = fw_row_value(window, entry->parent_item_id, FW_MENU_BADGE_WIDGET);
            if (badge_w) {
                fw_widget_show(badge_w, 0u);
            }
        }
        if (row_w) {
            z52_menu_bind_utf8(row_w, entry->label_slot);
            fw_widget_set_enabled(row_w, 1u);
        }
        if (entry->on_parent_refresh) {
            entry->on_parent_refresh(window);
        }
    }
}

static uint64_t z52_menu_parent_entry(
    void *window, uint32_t target, uint64_t (*stock_entry)(void *), uint32_t unhide_custom) {
    teardown_gui_overlay(0);
    z52_menu_state()->video_entry_cnt++;
    z52_menu_refresh_all_texts();
    uint64_t ret = stock_entry ? stock_entry(window) : 0ULL;
    if (unhide_custom) {
        for (uint32_t i = 0u; i < Z52_MENU_ITEM_COUNT; i++) {
            const z52_menu_entry_t *entry = &k_z52_menu_entries[i];
            if (entry->target != target) {
                continue;
            }
            int32_t ridx = fw_row_index(window, entry->parent_item_id);
            if (ridx >= 0) {
                fw_hide_row(window, (uint32_t)ridx, 0u);
            }
        }
    }
    bind_target_rows(window, target, 0);
    return ret;
}

static uint64_t z52_menu_parent_refresh(
    void *window, uint32_t target, uint64_t (*stock_refresh)(void *)) {
    teardown_gui_overlay(0);
    uint64_t ret = stock_refresh ? stock_refresh(window) : 0ULL;
    z52_menu_state()->video_refresh_cnt++;
    bind_target_rows(window, target, 1);
    return ret;
}

/* ---- Unified ViewStack -> Native Sub-Page Renderer ---- */

static inline int entry_is_dynamic_rows(const z52_menu_entry_t *entry) {
    return entry->has_subtitle != 0u;
}

static void render_view_snapshot(void *window, const z52_menu_entry_t *entry, const z52_ui_view_snapshot_t *snap, int is_entry) {
    z52_ui_shared_ram_t *r = z52_ui_ram();
    uint64_t page = k_sub_page_va[entry->sub_domain];
    uint32_t lang = r->active_lang;

    /* 1. Update event table for current ViewStack layer */
    *(volatile uint64_t *)(uintptr_t)(page + 0x18u) = (uintptr_t)select_events_for_snapshot(snap);

    /* 2. Bind bilingual title (mode=4 UTF-16LE) */
    z52_menu_set_title(snap->title, Z52_SLOT_SUB_TITLE);
    void *tw = fw_widget_find(FW_MENU_TITLE_WIDGET, (uint8_t *)window + 0x18);
    if (tw) {
        z52_menu_bind_utf8(tw, Z52_SLOT_SUB_TITLE);
        fw_widget_show(tw, 1u);
    }

    /* 3. Optional subtitle (has_subtitle==1 top bar) or bottom-right key/status footer (has_subtitle==2) */
    if (entry->has_subtitle != 0u) {
        void *sub = fw_widget_find(Z52_LIST_SUBTITLE_WIDGET, (uint8_t *)window + 0x18);
        if (sub) {
            if (snap->subtitle && snap->subtitle[0] != '\0') {
                if (entry->has_subtitle == 2u) {
                    char clamped_sub[96];
                    clamp_leaf_value_utf8(clamped_sub, sizeof(clamped_sub), snap->subtitle, 28u);
                    z52_menu_set_value(clamped_sub, Z52_LIST_SUBTITLE);
                    fw_widget_set_align(sub, FW_WIDGET_ALIGN_RIGHT);
                } else {
                    z52_menu_set_label(snap->subtitle, Z52_LIST_SUBTITLE);
                    fw_widget_set_align(sub, FW_WIDGET_ALIGN_LEFT);
                }
                z52_menu_bind_utf8(sub, Z52_LIST_SUBTITLE);
                fw_widget_show(sub, 1u);
            } else {
                fw_widget_show(sub, 0u);
            }
        }
    }

    /* 4. Bind visible rows & hide unused tail (prevents wrap-around or stale ghost rows) */
    uint32_t visible = (snap->row_count <= entry->capacity) ? (uint32_t)snap->row_count : entry->capacity;
    const z52_view_stack_t *vs = z52_ui_view_stack();
    const z52_view_frame_t *top = z52_view_current(vs);
    for (uint32_t i = 0u; i < entry->capacity; i++) {
        if (entry_is_dynamic_rows(entry)) {
            fw_hide_row(window, i, (i >= visible) ? 1u : 0u);
        }
        if (i >= visible) {
            continue;
        }
        if (entry->has_subtitle == 1u) {
            void *arrow = fw_row_value(window, entry->opt_item_base + i, FW_MENU_CHEVRON_WIDGET);
            if (arrow) {
                fw_widget_show(arrow, snap->show_chevrons ? 1u : 0u);
            }
        }
        const char *lbl = snap->format_row
            ? snap->format_row(vs, top, i, lang, r->row_buf, sizeof(r->row_buf), snap->row_cfg)
            : "";
        z52_menu_set_label(lbl, entry->row_slot_base + i);
        void *rw = fw_widget_find(entry->opt_item_base + i, (uint8_t *)window + 0x18);
        if (rw) {
            z52_menu_bind_utf8(rw, entry->row_slot_base + i);
            uint32_t disabled = (snap->is_row_disabled && snap->is_row_disabled(i, snap->row_cfg)) ? 1u : 0u;
            fw_menu_set_item_disabled(window, entry->opt_item_base + i, disabled);
            fw_widget_set_enabled(rw, disabled ? 0u : 1u);
        }
    }
    *(volatile uint16_t *)(uintptr_t)(page + 0x20u) = (uint16_t)visible;
    z52_mem_wmb();

    /* 5. Cursor & optional checkmark (allow focusing disabled rows cleanly; actions remain no-op) */
    uint32_t cursor = (visible > 0u && snap->cursor < visible) ? (uint32_t)snap->cursor : 0u;
    if (is_entry) {
        if (fw_entry_guard() != 1u) {
            uint64_t w = (uint64_t)(uintptr_t)window;
            *(volatile uint16_t *)(uintptr_t)(w + 0x32u) = 0u;
            *(volatile uint16_t *)(uintptr_t)(w + 0x58u) = 0u;
            fw_set_cursor(window, entry->opt_item_base + cursor);
        }
        if (snap->checked_row >= 0 && (uint32_t)snap->checked_row < visible) {
            (void)fw_set_mark(window, entry->opt_item_base + (uint32_t)snap->checked_row, 1u);
        }
    } else {
        uint64_t w = (uint64_t)(uintptr_t)window;
        uint16_t cur_top = *(volatile const uint16_t *)(uintptr_t)(w + 0x58u);
        if (visible <= 6u || (uint32_t)cur_top >= visible) {
            *(volatile uint16_t *)(uintptr_t)(w + 0x32u) = 0u;
            *(volatile uint16_t *)(uintptr_t)(w + 0x58u) = 0u;
        }
        fw_set_cursor(window, entry->opt_item_base + cursor);
    }
}

/* Force consistent top-aligned row layout (y=0) for all row counts (including 1-2 row pages).
 * Stock fw_menu_layout_rows (0x403b90f0) shifts row 0 down by +58px when window+0x30 <= 2,
 * causing 2-row pages (and first entries inheriting a stale <=2 count) to jump vertically. */
static void layout_rows_top_aligned(void *window) {
    if (!window) return;
    volatile uint16_t *cnt_p = (volatile uint16_t *)((uint8_t *)window + 0x30u);
    uint16_t saved = *cnt_p;
    if (saved <= 2u) {
        *cnt_p = 3u;
    }
    fw_menu_layout_rows(window);
    *cnt_p = saved;
}

static void redraw_active_subpage(void *window, const z52_menu_entry_t *entry, const z52_ui_view_snapshot_t *snap) {
    uint8_t *w = (uint8_t *)window;
    uint32_t old_row = (uint32_t)*(volatile uint16_t *)(w + 0x32) +
                       (uint32_t)*(volatile uint16_t *)(w + 0x58);
    uint32_t visible = (snap->row_count <= entry->capacity) ? (uint32_t)snap->row_count : entry->capacity;
    uint32_t cur = (visible > 0u && snap->cursor < visible) ? (uint32_t)snap->cursor : 0u;
    if (old_row < entry->capacity && (visible == 0u || old_row != cur) &&
        fw_widget_find(entry->opt_item_base + old_row, w + 0x18) != NULL) {
        fw_menu_highlight(window, old_row, 0u);
    }
    render_view_snapshot(window, entry, snap, 0);
    *(volatile uint16_t *)(w + 0x30u) = (uint16_t)visible;
    z52_mem_wmb();
    if (visible > 0u && fw_widget_find(entry->opt_item_base + cur, w + 0x18) != NULL) {
        fw_menu_highlight(window, cur, 1u);
    }
    layout_rows_top_aligned(window);
    sync_leaf_layout_and_vg(window, entry, snap, cur);
    fw_menu_layout_view(window);
    fw_menu_scroll_cursor(window);
    fw_menu_scrollbar(window);
    mark_list_container_dirty(window);
    fw_menu_draw_list((uint8_t *)window + 0x18, fw_menu_list_predicate);
    fw_menu_present(fw_menu_frame_predicate, 3u, 7u);
}

static const void *select_sub_elements(uint8_t has_subtitle) {
    if (has_subtitle == 2u) return (const void *)z52_menu_sub_elements_panel;
    if (has_subtitle == 1u) return (const void *)z52_menu_sub_elements_sub;
    return (const void *)z52_menu_sub_elements;
}

static uint64_t z52_menu_sub_entry_domain(
    void *window, uint32_t sub_domain, uint64_t (*stock_entry)(void *)) {
    int idx = find_active_custom_item_in_domain(sub_domain);
    if (idx < 0) {
        teardown_gui_overlay(0);
        return stock_entry ? stock_entry(window) : 0ULL;
    }
    ensure_ui_pool_initialized();
    const z52_menu_entry_t *entry = &k_z52_menu_entries[(uint32_t)idx];
    z52_menu_state()->sub_entry_cnt++;

    uint32_t lang = z52_ui_effective_lang();
    z52_ui_shared_ram_t *r = z52_ui_ram();
    r->active_lang = lang;
    z52_ui_confirm_clear();
    z52_view_stack_t *vs = z52_ui_view_stack();
    z52_ui_view_snapshot_t snap;
    if (!z52_widget_build_top_snapshot(vs, lang, &snap)) {
        /* Root push failed (e.g. pool OOM) -> abort sub-page entry cleanly back to parent */
        teardown_gui_overlay(0);
        fw_menu_goto_page(0x6E3u);
        return 0ULL;
    }
    const void *elements = select_sub_elements(entry->has_subtitle);
    uint16_t clamped_rows = (snap.row_count <= entry->capacity) ? snap.row_count : (uint16_t)entry->capacity;
    uint16_t init_count = entry_is_dynamic_rows(entry) ? (uint16_t)entry->capacity : clamped_rows;
    set_sub_descriptor_for(
        entry->sub_domain,
        (uint64_t)(uintptr_t)elements,
        (uint64_t)(uintptr_t)entry->sub_items,
        (uint64_t)(uintptr_t)select_events_for_snapshot(&snap),
        init_count,
        1u
    );
    render_view_snapshot(window, entry, &snap, 1);

    /* For pages with leaf 0x4B19 values or OpenVG controls, run layout_rows/layout_view now,
     * shift 0x4B19 left, mount the single GUI overlay object & publish initial VG batch, then set
     * PageDesc bit 25 so 0x403B8B84 does not overwrite our 0x4B19 rects right before initial draw. */
    if (snap.get_row_control != NULL || snap.format_row_value != NULL) {
        uint32_t visible = (snap.row_count <= entry->capacity) ? (uint32_t)snap.row_count : entry->capacity;
        uint32_t cur = (visible > 0u && snap.cursor < visible) ? (uint32_t)snap.cursor : 0u;
        layout_rows_top_aligned(window);
        reset_gui_fault_for_new_page();
        sync_leaf_layout_and_vg(window, entry, &snap, cur);
        fw_menu_layout_view(window);
        fw_menu_scroll_cursor(window);
        fw_menu_scrollbar(window);
        mark_list_container_dirty(window);
        *(volatile uint64_t *)(uintptr_t)(k_sub_page_va[entry->sub_domain] + 0x00ULL) =
            FW_SUB_HDR_CLEAN_LIST | FW_SUB_HDR_SKIP_AUTO_LAYOUT;
        z52_mem_wmb();
    } else {
        if (entry->val_slot_count > 0u) {
            uint32_t visible = (snap.row_count <= entry->capacity) ? (uint32_t)snap.row_count : entry->capacity;
            for (uint32_t i = 0u; i < visible; i++) {
                void *val_w = fw_row_value(window, entry->opt_item_base + i, FW_MENU_VALUE_WIDGET);
                if (val_w) {
                    fw_widget_show(val_w, 0u);
                }
            }
        }
        /* Keep 1-2 row non-VG pages (e.g. AssetManager home returning from 0x021 confirm)
         * consistently top-aligned instead of letting stock fw_menu_layout_rows shift them +58px. */
        layout_rows_top_aligned(window);
        fw_menu_layout_view(window);
        fw_menu_scroll_cursor(window);
        fw_menu_scrollbar(window);
        mark_list_container_dirty(window);
        *(volatile uint64_t *)(uintptr_t)(k_sub_page_va[entry->sub_domain] + 0x00ULL) =
            FW_SUB_HDR_CLEAN_LIST | FW_SUB_HDR_SKIP_AUTO_LAYOUT;
        z52_mem_wmb();
    }
    return 0ULL;
}

/* G1-verified forced-exit & teardown lifecycle hooks (writable .data handler[1] + MenuApp->on_stop) */

static uint64_t z52_menu_sub_exit_domain(
    void *window, uint32_t sub_domain, uint64_t (*stock_exit)(void *)) {
    /* Unconditionally detach any active overlay mounted on this window BEFORE win_teardown runs,
     * even if the page descriptor was already restored to stock. */
    teardown_gui_overlay_for_window(window);
    int idx = find_active_custom_item_in_domain(sub_domain);
    if (idx >= 0) {
        const z52_menu_entry_t *entry = &k_z52_menu_entries[(uint32_t)idx];
        teardown_gui_overlay(1);
        *(volatile uint64_t *)(uintptr_t)(k_sub_page_va[sub_domain] + 0x00ULL) = FW_SUB_HDR_CLEAN_LIST;
        /* Restore full dynamic-row capacity on PageDesc+0x20 before teardown so any
         * subsequent window re-entry (e.g. returning from native 0x021 confirm dialog)
         * allocates all entry->capacity row widgets instead of the last subpage's shrunken count. */
        if (entry_is_dynamic_rows(entry)) {
            *(volatile uint16_t *)(uintptr_t)(k_sub_page_va[sub_domain] + 0x20ULL) =
                (uint16_t)entry->capacity;
        }
        z52_mem_wmb();

        /* When transitioning into our own 0x021 confirm dialog, keep ViewStack alive until Yes/No returns.
         * On all other exits (parent return, half-press, lever, PLAY, MENU), unwind & zero page_arena! */
        if (!z52_ui_confirm_is_active()) {
            z52_view_stack_t *vs = z52_ui_view_stack();
            if (vs->magic == Z52_VIEW_STACK_MAGIC && vs->depth > 0u) {
                z52_view_reset(vs, Z52_VIEW_RESET_NORMAL);
            }
        }
    }
    return stock_exit ? stock_exit(window) : 0ULL;
}

uint64_t z52_menu_app_on_stop(void) {
    teardown_gui_overlay(0);
    if (z52_ui_confirm_is_active()) {
        z52_ui_confirm_clear();
#ifdef Z52_CONFIRM_DESC_VA
        *(volatile uint64_t *)(uintptr_t)(Z52_CONFIRM_DESC_VA + 0x08ULL) = Z52_CONFIRM_STOCK_ELEMS_VA;
        z52_mem_wmb();
#endif
    }
    z52_view_stack_t *vs = z52_ui_view_stack();
    if (vs->magic == Z52_VIEW_STACK_MAGIC && vs->depth > 0u) {
        z52_view_reset(vs, Z52_VIEW_RESET_NORMAL);
    }
    return fw_menu_app_on_stop();
}

/* Restore stock Video sub-page 0x114 descriptor if the stock row is ever opened */
void z52_menu_restore_stock_sub(struct z52_nav *n) {
    (void)n;
    teardown_gui_overlay(0);
    z52_menu_state()->active_custom_idx = 0xFFFFFFFFu;
    z52_view_stack_t *vs = z52_ui_view_stack();
    if (vs->magic == Z52_VIEW_STACK_MAGIC && vs->depth > 0u) {
        z52_view_reset(vs, Z52_VIEW_RESET_NORMAL);
    }
    set_sub_descriptor_for(
        Z52_SUB_DOMAIN_VIDEO,
        FW_STOCK_SUB_ELEMENTS,
        FW_STOCK_SUB_ITEMS,
        FW_STOCK_SUB_EVENTS,
        2u,
        0u
    );
}

static char detect_mounted_drive(uint32_t *out_gen) {
    static const char k_drives[3] = { 'Q', 'A', 'B' };
    for (uint32_t i = 0u; i < 3u; i++) {
        uint32_t g = z52_fs_mount_gen(k_drives[i]);
        if ((g & 1u) != 0u) {
            if (out_gen) *out_gen = g;
            return k_drives[i];
        }
    }
    if (out_gen) *out_gen = 0u;
    return '\0';
}

/* Generic open callback invoked by generated z52_menu_open_item_<k> trampolines */
static void z52_menu_open_custom(uint32_t item_idx) {
    if (item_idx >= Z52_MENU_ITEM_COUNT) {
        return;
    }
    ensure_ui_pool_initialized();

    const z52_menu_entry_t *entry = &k_z52_menu_entries[item_idx];
    volatile z52_menu_state_t *mst = z52_menu_state();
    mst->open_custom_cnt++;
    mst->active_custom_idx = item_idx;

    uint32_t lang = z52_ui_effective_lang();
    z52_ui_shared_ram_t *r = z52_ui_ram();
    r->active_lang = lang;

    /* Initialize 8-layer ViewStack with dedicated GUI pool & live (drive, mount_gen), push root binding */
    uint32_t mgen = 0u;
    char drv = detect_mounted_drive(&mgen);
    z52_view_stack_t *vs = z52_ui_view_stack();
    z52_view_stack_init(vs, (uint8_t)entry->sub_domain, drv, mgen, (uint8_t)lang);
    z52_view_stack_attach_mem(vs, z52_ui_mem());
    if (z52_view_push(vs, entry->root_binding, item_idx) != Z52_VIEW_OK) {
        teardown_gui_overlay(0);
        /* Point descriptor at safe minimal entry so sub_entry aborts cleanly back to parent */
        set_sub_descriptor_for(
            entry->sub_domain,
            (uint64_t)(uintptr_t)select_sub_elements(entry->has_subtitle),
            (uint64_t)(uintptr_t)entry->sub_items,
            (uint64_t)(uintptr_t)z52_menu_ev_stay,
            1u,
            1u
        );
        return;
    }

    z52_ui_view_snapshot_t snap;
    if (!z52_widget_build_top_snapshot(vs, lang, &snap)) {
        z52_view_reset(vs, Z52_VIEW_RESET_NORMAL);
        teardown_gui_overlay(0);
        set_sub_descriptor_for(
            entry->sub_domain,
            (uint64_t)(uintptr_t)select_sub_elements(entry->has_subtitle),
            (uint64_t)(uintptr_t)entry->sub_items,
            (uint64_t)(uintptr_t)z52_menu_ev_stay,
            1u,
            1u
        );
        return;
    }

    const void *elements = select_sub_elements(entry->has_subtitle);
    uint16_t clamped_rows = (snap.row_count <= entry->capacity) ? snap.row_count : (uint16_t)entry->capacity;
    uint16_t init_count = entry_is_dynamic_rows(entry) ? (uint16_t)entry->capacity : clamped_rows;
    set_sub_descriptor_for(
        entry->sub_domain,
        (uint64_t)(uintptr_t)elements,
        (uint64_t)(uintptr_t)entry->sub_items,
        (uint64_t)(uintptr_t)select_events_for_snapshot(&snap),
        init_count,
        1u
    );

    uint32_t visible = (snap.row_count <= entry->capacity) ? (uint32_t)snap.row_count : entry->capacity;
    const z52_view_frame_t *top = z52_view_current(vs);
    for (uint32_t i = 0u; i < visible; i++) {
        const char *lbl = snap.format_row
            ? snap.format_row(vs, top, i, lang, r->row_buf, sizeof(r->row_buf), snap.row_cfg)
            : "";
        z52_menu_set_label(lbl, entry->row_slot_base + i);
    }
}

uint32_t z52_menu_guard_custom(void) {
    return 1u;
}

uint32_t z52_menu_guard_parent(void) {
    return fw_parent_guard();
}

static void recover_root_subpage(void *window, uint32_t item_idx, const z52_menu_entry_t *entry, uint32_t lang) {
    ensure_ui_pool_initialized();
    uint32_t mgen = 0u;
    char drv = detect_mounted_drive(&mgen);
    z52_view_stack_t *vs = z52_ui_view_stack();
    z52_view_stack_init(vs, (uint8_t)entry->sub_domain, drv, mgen, (uint8_t)lang);
    z52_view_stack_attach_mem(vs, z52_ui_mem());
    if (z52_view_push(vs, entry->root_binding, item_idx) != Z52_VIEW_OK) {
        return;
    }
    z52_ui_view_snapshot_t snap;
    if (z52_widget_build_top_snapshot(vs, lang, &snap)) {
        redraw_active_subpage(window, entry, &snap);
    }
}

/* ---- Unified Native Event -> ViewStack Dispatch ---- */

static void dispatch_subpage_fw_event(struct z52_nav *n, uint32_t fw_evt, int16_t dial_steps) {
    if (!n || !n->window) {
        return;
    }
    /* Underlying page MUST NOT respond while native 0x021 confirm dialog is active */
    if (z52_ui_confirm_is_active()) {
        return;
    }
    uint64_t w = (uint64_t)(uintptr_t)n->window;
    uint64_t page_va = *(volatile const uint64_t *)(uintptr_t)(w + 0x50u);

    int sub_domain = -1;
    for (uint32_t d = 0u; d < Z52_SUB_DOMAIN_COUNT; d++) {
        if (page_va == k_sub_page_va[d]) {
            sub_domain = (int)d;
            break;
        }
    }
    if (sub_domain < 0) {
        return;
    }
    int idx = find_active_custom_item_in_domain((uint32_t)sub_domain);
    if (idx < 0) {
        return;
    }
    const z52_menu_entry_t *entry = &k_z52_menu_entries[(uint32_t)idx];
    uint32_t lang = z52_ui_effective_lang();
    z52_ui_ram()->active_lang = lang;
    z52_view_stack_t *vs = z52_ui_view_stack();
    const z52_view_frame_t *ctop = z52_view_current(vs);
    if (!ctop) {
        /* Warm resume cleared ViewStack while sub-page stayed open -> recover root binding cleanly */
        recover_root_subpage(n->window, (uint32_t)idx, entry, lang);
        return;
    }

    uint32_t visible = *(volatile const uint16_t *)(uintptr_t)(page_va + 0x20ULL);
    uint32_t row = (uint32_t)*(volatile const uint16_t *)(uintptr_t)(w + 0x32u) +
                   (uint32_t)*(volatile const uint16_t *)(uintptr_t)(w + 0x58u);
    if (fw_evt != Z52_FW_EVT_LEFT && fw_evt != Z52_FW_EVT_BACK && fw_evt != Z52_FW_EVT_MENU) {
        if (visible == 0u || row >= visible || row >= entry->capacity) {
            return;
        }
        if (entry->sub_items[row][6] != entry->opt_item_base + row) {
            return;
        }
    } else if (visible == 0u || row >= visible) {
        row = 0u;
    }

    /* Sync native cursor position into top ViewStack frame before dispatching
     * (keep target_row locked while active in-place edit owns the row). */
    z52_view_frame_t *mut_top = &vs->frames[vs->depth - 1u];
    mut_top->row = (vs->edit.mode == Z52_VIEW_EDIT_NUMBER) ? vs->edit.target_row : (uint16_t)row;
    mut_top->scroll_top = *(volatile const uint16_t *)(uintptr_t)(w + 0x58u);

    if (fw_evt == Z52_FW_EVT_OK) {
        volatile z52_menu_state_t *mst = z52_menu_state();
        mst->pick_cnt++;
        mst->last_picked_item = (uint32_t)idx;
        mst->last_picked_row  = row;
    }

    z52_ui_action_t act;
    if (!z52_view_normalize_fw_event(
            fw_evt, dial_steps, vs->domain, vs->session_gen, mut_top->page_gen, vs->bound_mount_gen, &act)) {
        return;
    }

    uint32_t cur_gen = vs->bound_drive ? z52_fs_mount_gen((char)vs->bound_drive) : 0u;
    int outcome = z52_view_dispatch_event(vs, &act, cur_gen);
    if (outcome == Z52_VIEW_EVT_CLOSED) {
        z52_menu_refresh_all_texts();
        fw_menu_goto_page(0x6E3u);
        return;
    }
    if (outcome == Z52_VIEW_EVT_DROPPED_STALE && vs->depth == 0u) {
        recover_root_subpage(n->window, (uint32_t)idx, entry, lang);
    } else if (outcome == Z52_VIEW_EVT_CONSUMED || outcome == Z52_VIEW_EVT_COMMIT_FAILED) {
        if (vs->edit.mode == Z52_VIEW_EDIT_CONFIRM) {
            const z52_view_frame_t *top = z52_view_current(vs);
            z52_ui_confirm_activate((uint32_t)sub_domain, vs, top);
#ifdef Z52_CONFIRM_DESC_VA
            *(volatile uint64_t *)(uintptr_t)(Z52_CONFIRM_DESC_VA + 0x08ULL) =
                (uint64_t)(uintptr_t)z52_confirm_elements;
            z52_mem_wmb();
#endif
            fw_menu_goto_page(FW_CONFIRM_PAGE_ID);
            return;
        }
        z52_ui_view_snapshot_t snap;
        if (z52_widget_build_top_snapshot(vs, lang, &snap)) {
            redraw_active_subpage(n->window, entry, &snap);
        }
    }
    z52_menu_refresh_all_texts();
}

/* ---- Native Yes/No Confirmation Popup Adapter (Page 0x021) ---- */

uint64_t z52_menu_confirm_entry(void *window) {
    teardown_gui_overlay(0);
    if (!z52_ui_confirm_is_active()) {
        return fw_confirm_entry(window);
    }
    uint32_t lang = z52_ui_effective_lang();
    z52_ui_ram()->active_lang = lang;
    z52_menu_set_label(z52_ui_confirm_get_prompt(), Z52_LIST_SUBTITLE);
    void *box = fw_widget_find(0x4B1Fu, (uint8_t *)window + 0x18);
    void **msg_slot = box ? (void **)fw_widget_subfind(box, FW_CONFIRM_MSG_WIDGET) : NULL;
    if (msg_slot && *msg_slot) {
        z52_menu_bind_utf8(*msg_slot, Z52_LIST_SUBTITLE);
        fw_widget_show(*msg_slot, 1u);
    }
    /* Default highlight to "No" (0x2AA4) to prevent accidental destructive confirm */
    fw_set_cursor(window, FW_CONFIRM_NO_ITEM);
    return 0ULL;
}

static void confirm_popup_finish(uint32_t fw_evt) {
    char bound_drv = z52_ui_ram()->confirm.drive;
    uint32_t cur_gen = bound_drv ? z52_fs_mount_gen(bound_drv) : 0u;
    uint32_t sub_domain = Z52_SUB_DOMAIN_COUNT;
    z52_view_stack_t *vs = z52_ui_view_stack();
    int valid = z52_ui_confirm_take_and_validate(vs, cur_gen, &sub_domain);

#ifdef Z52_CONFIRM_DESC_VA
    *(volatile uint64_t *)(uintptr_t)(Z52_CONFIRM_DESC_VA + 0x08ULL) = Z52_CONFIRM_STOCK_ELEMS_VA;
    z52_mem_wmb();
#endif

    int outcome = Z52_VIEW_EVT_DROPPED_STALE;
    if (valid) {
        int idx = find_active_custom_item_in_domain(sub_domain);
        if (idx >= 0) {
            uint32_t lang = z52_ui_effective_lang();
            z52_ui_ram()->active_lang = lang;
            const z52_view_frame_t *ctop = z52_view_current(vs);
            if (ctop) {
                z52_ui_action_t act;
                if (z52_view_normalize_fw_event(
                        fw_evt, 0, vs->domain, vs->session_gen, ctop->page_gen, vs->bound_mount_gen, &act)) {
                    outcome = z52_view_dispatch_event(vs, &act, cur_gen);
                }
            }
            z52_menu_refresh_all_texts();
        }
    } else if (vs->magic == Z52_VIEW_STACK_MAGIC) {
        /* Stale or card-swapped confirm: never leave Z52_VIEW_EDIT_CONFIRM dangling on return! */
        if (vs->bound_mount_gen != 0u && cur_gen != vs->bound_mount_gen) {
            z52_view_reset(vs, Z52_VIEW_RESET_CARD_SWAP);
            outcome = Z52_VIEW_EVT_CLOSED;
        } else {
            z52_view_cancel_active_edit(vs);
        }
    }

    if (outcome != Z52_VIEW_EVT_CLOSED &&
        vs->magic == Z52_VIEW_STACK_MAGIC &&
        vs->edit.mode == Z52_VIEW_EDIT_CONFIRM) {
        /* Native 0x021 has already closed; never leave Z52_VIEW_EDIT_CONFIRM trapped on return
         * (e.g. if commit returned Z52_COMMIT_ERR_REJECTED after card eject or busy guard). */
        z52_view_cancel_active_edit(vs);
    }

    if (outcome == Z52_VIEW_EVT_CLOSED) {
        fw_menu_goto_page(0x6E3u);
    } else if (sub_domain < Z52_SUB_DOMAIN_COUNT) {
        int idx = find_active_custom_item_in_domain(sub_domain);
        if (idx >= 0) {
            const z52_menu_entry_t *entry = &k_z52_menu_entries[(uint32_t)idx];
            if (entry_is_dynamic_rows(entry)) {
                *(volatile uint16_t *)(uintptr_t)(k_sub_page_va[sub_domain] + 0x20ULL) =
                    (uint16_t)entry->capacity;
                z52_mem_wmb();
            }
        }
        fw_menu_goto_page(k_sub_page_id[sub_domain]);
    } else {
        fw_menu_goto_page(0x6E3u);
    }
}

void z52_menu_confirm_yes(struct z52_nav *n) {
    if (!z52_ui_confirm_is_active()) {
        fw_confirm_yes(n);
        fw_menu_goto_page(0x6E3u);
        return;
    }
    confirm_popup_finish(Z52_FW_EVT_OK);
}

void z52_menu_confirm_no(struct z52_nav *n) {
    (void)n;
    if (!z52_ui_confirm_is_active()) {
        fw_menu_goto_page(0x6E3u);
        return;
    }
    confirm_popup_finish(Z52_FW_EVT_BACK);
}

void z52_menu_pick_custom(struct z52_nav *n) {
    dispatch_subpage_fw_event(n, Z52_FW_EVT_OK, 0);
}

void z52_menu_back_custom(struct z52_nav *n) {
    dispatch_subpage_fw_event(n, Z52_FW_EVT_LEFT, 0);
}

void z52_menu_dial_dec_custom(struct z52_nav *n) {
    uint32_t evt = (n && n->code == Z52_FW_EVT_SUB_DIAL_L) ? Z52_FW_EVT_SUB_DIAL_L : Z52_FW_EVT_MAIN_DIAL_L;
    dispatch_subpage_fw_event(n, evt, 1);
}

void z52_menu_dial_inc_custom(struct z52_nav *n) {
    uint32_t evt = (n && n->code == Z52_FW_EVT_SUB_DIAL_R) ? Z52_FW_EVT_SUB_DIAL_R : Z52_FW_EVT_MAIN_DIAL_R;
    dispatch_subpage_fw_event(n, evt, 1);
}

static int resolve_active_panel(
    struct z52_nav *n,
    const z52_menu_entry_t **out_entry,
    z52_view_stack_t **out_vs,
    z52_ui_view_snapshot_t *out_snap,
    uint32_t *out_visible,
    uint32_t *out_row) {
    if (!n || !n->window || z52_ui_confirm_is_active()) {
        return 0;
    }
    uint64_t w = (uint64_t)(uintptr_t)n->window;
    uint64_t page_va = *(volatile const uint64_t *)(uintptr_t)(w + 0x50u);
    int sub_domain = -1;
    for (uint32_t d = 0u; d < Z52_SUB_DOMAIN_COUNT; d++) {
        if (page_va == k_sub_page_va[d]) {
            sub_domain = (int)d;
            break;
        }
    }
    if (sub_domain < 0) {
        return 0;
    }
    int idx = find_active_custom_item_in_domain((uint32_t)sub_domain);
    if (idx < 0) {
        return 0;
    }
    const z52_menu_entry_t *entry = &k_z52_menu_entries[(uint32_t)idx];
    uint32_t lang = z52_ui_effective_lang();
    z52_ui_ram()->active_lang = lang;
    z52_view_stack_t *vs = z52_ui_view_stack();
    if (!z52_view_current(vs)) {
        recover_root_subpage(n->window, (uint32_t)idx, entry, lang);
        return 0;
    }
    if (!z52_widget_build_top_snapshot(vs, lang, out_snap)) {
        return 0;
    }
    uint32_t visible = (out_snap->row_count <= entry->capacity)
        ? (uint32_t)out_snap->row_count : entry->capacity;
    uint32_t row = (uint32_t)*(volatile const uint16_t *)(uintptr_t)(w + 0x32u) +
                   (uint32_t)*(volatile const uint16_t *)(uintptr_t)(w + 0x58u);
    *out_entry   = entry;
    *out_vs      = vs;
    *out_visible = visible;
    *out_row     = row;
    return 1;
}

static void z52_menu_panel_move(struct z52_nav *n, int dir) {
    const z52_menu_entry_t *entry = (const z52_menu_entry_t *)0;
    z52_view_stack_t *vs = (z52_view_stack_t *)0;
    z52_ui_view_snapshot_t snap;
    uint32_t visible = 0u, cur = 0u;
    if (!resolve_active_panel(n, &entry, &vs, &snap, &visible, &cur) || visible == 0u) {
        return;
    }
    if (vs->edit.mode == Z52_VIEW_EDIT_NUMBER) {
        /* Keep focus on the actively edited row; if touch moved highlight onto another row,
         * snap highlight back to target_row so interaction can never deadlock. */
        uint32_t target = (vs->edit.target_row < visible) ? (uint32_t)vs->edit.target_row : 0u;
        if (cur != target) {
            vs->frames[vs->depth - 1u].row = (uint16_t)target;
            (void)z52_widget_build_top_snapshot(vs, z52_ui_ram()->active_lang, &snap);
            snap.cursor = (uint16_t)target;
            redraw_active_subpage(n->window, entry, &snap);
        }
        return;
    }
    if (snap.all_disabled) {
        /* Read-only / InfoViewer: forward UP/DOWN to ViewStack pagination */
        dispatch_subpage_fw_event(n, (dir < 0) ? Z52_FW_EVT_UP : Z52_FW_EVT_DOWN, 0);
        return;
    }
    if (visible <= 1u) {
        return;
    }
    uint32_t base = (cur < visible) ? cur : 0u;
    uint32_t next = (dir > 0) ? ((base + 1u) % visible) : ((base + visible - 1u) % visible);
    vs->frames[vs->depth - 1u].row = (uint16_t)next;
    (void)z52_widget_build_top_snapshot(vs, z52_ui_ram()->active_lang, &snap);
    snap.cursor = (uint16_t)next;
    redraw_active_subpage(n->window, entry, &snap);
}

void z52_menu_panel_up_custom(struct z52_nav *n) {
    z52_menu_panel_move(n, -1);
}

void z52_menu_panel_down_custom(struct z52_nav *n) {
    z52_menu_panel_move(n, 1);
}

void z52_menu_panel_left_custom(struct z52_nav *n) {
    const z52_menu_entry_t *entry = (const z52_menu_entry_t *)0;
    z52_view_stack_t *vs = (z52_view_stack_t *)0;
    z52_ui_view_snapshot_t snap;
    uint32_t visible = 0u, row = 0u;
    if (!resolve_active_panel(n, &entry, &vs, &snap, &visible, &row)) {
        fw_menu_goto_page(0x6E3u);
        return;
    }
    if (vs->edit.mode == Z52_VIEW_EDIT_NUMBER || vs->depth > 1u) {
        dispatch_subpage_fw_event(n, Z52_FW_EVT_LEFT, 0);
        return;
    }
    /* Browse mode at panel root: LEFT returns to parent menu cleanly */
    fw_menu_goto_page(0x6E3u);
}

/* Physical cancel binding (03a1_pages.md):
 * Only bound in z52_menu_ev_panel_edit (active edit mode) -> cancels draft with 0 writes
 * and restores z52_menu_ev_panel (stock MENU 0x2AA native close in browse mode). */
void z52_menu_panel_menu_custom(struct z52_nav *n) {
    dispatch_subpage_fw_event(n, Z52_FW_EVT_BACK, 0);
}

void z52_menu_panel_back_custom(struct z52_nav *n) {
    const z52_menu_entry_t *entry = (const z52_menu_entry_t *)0;
    z52_view_stack_t *vs = (z52_view_stack_t *)0;
    z52_ui_view_snapshot_t snap;
    uint32_t visible = 0u, row = 0u;
    if (!resolve_active_panel(n, &entry, &vs, &snap, &visible, &row)) {
        fw_menu_goto_page(0x6E3u);
        return;
    }
    if (vs->edit.mode == Z52_VIEW_EDIT_NUMBER || vs->edit.mode == Z52_VIEW_EDIT_CONFIRM || vs->depth > 1u) {
        dispatch_subpage_fw_event(n, Z52_FW_EVT_BACK, 0);
        return;
    }
    fw_menu_goto_page(0x6E3u);
}

static void z52_menu_panel_activate(struct z52_nav *n, uint32_t fw_evt) {
    const z52_menu_entry_t *entry = (const z52_menu_entry_t *)0;
    z52_view_stack_t *vs = (z52_view_stack_t *)0;
    z52_ui_view_snapshot_t snap;
    uint32_t visible = 0u, row = 0u;
    if (!resolve_active_panel(n, &entry, &vs, &snap, &visible, &row)) {
        return;
    }
    if (vs->edit.mode == Z52_VIEW_EDIT_NUMBER) {
        dispatch_subpage_fw_event(n, fw_evt, 0);
        return;
    }
    if (snap.all_disabled) {
        if (fw_evt == Z52_FW_EVT_RIGHT) {
            dispatch_subpage_fw_event(n, fw_evt, 0);
        }
        return;
    }
    if (visible > 0u && row < visible && snap.is_row_disabled &&
        snap.is_row_disabled(row, snap.row_cfg)) {
        /* Disabled row: allow focus to stay cleanly on it, but ignore activation */
        return;
    }
    dispatch_subpage_fw_event(n, fw_evt, 0);
}

void z52_menu_panel_right_custom(struct z52_nav *n) {
    z52_menu_panel_activate(n, Z52_FW_EVT_RIGHT);
}

void z52_menu_panel_ok_custom(struct z52_nav *n) {
    z52_menu_panel_activate(n, Z52_FW_EVT_OK);
}
