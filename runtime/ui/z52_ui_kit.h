#ifndef Z52_UI_KIT_H
#define Z52_UI_KIT_H

#include <stddef.h>
#include <stdint.h>
#include "fw_api.h"
#include "z52_fs.h"
#include "z52_file_browse.h"
#include "z52_str.h"
#include "z52_i18n.h"
#include "z52_ui_memory.h"
#include "z52_view_stack.h"

/*
 * Reusable Model/View + View-Stack UI Kit & Generic Asset Manager for Z5 II C1.20 (UI v4 Phase 3A-1).
 *
 * Pure read-only code module: ZERO writable .data/.bss sections, ZERO heap, ZERO libc.
 * Fixed session RAM lives in the dedicated 16 KiB Layer-2 region at Z52_UI_SHARED_RAM_VA
 * (0x0A1659C000..0x0A1659FFFF), zeroed automatically on cold boot & warm resume.
 * Dynamic page instances, object blocks, and draw batches live in the 64 KiB `ui_pool`
 * managed exclusively by z52_ui_mem_t.
 */
#define Z52_UI_ROW_TEXT_CAP         96u
#define Z52_UI_EXT_TEXT_SLOTS       75u /* slots 105..179: subtitle + 64 list rows + sub_title + 9 opt rows */
#define Z52_UI_EXT_TEXT_MAX_U16     40u /* 40 UTF-16LE BMP code units + NUL (82 B/slot) */
#define Z52_UI_MAX_DIR_FILES        64u

/* ---- 1. Name Sanitization & Middle-Ellipsis Helpers (backed by runtime/services/z52_str) ---- */

static inline uint32_t z52_ui_strlcpy(char *dst, const char *src, uint32_t cap) {
    return z52_strlcpy(dst, src, cap);
}

static inline uint32_t z52_ui_strlcat(char *dst, const char *src, uint32_t cap) {
    return z52_strlcat(dst, src, cap);
}

static inline uint32_t z52_ui_fmt_u32(char *dst, uint32_t cap, uint32_t val, uint32_t min_digits) {
    return z52_fmt_u32(dst, cap, val, min_digits);
}

/* Format signed int32_t decimal value (with optional leading '+' when force_plus != 0) */
uint32_t z52_ui_fmt_i32(char *dst, uint32_t cap, int32_t val, int force_plus);

static inline void z52_ui_format_name(
    const char *raw, char *out, uint32_t out_cap, uint32_t max_len, int strip_ext) {
    z52_format_display_name(raw, out, out_cap, max_len, strip_ext);
}

static inline void z52_ui_make_short_name(const char *display_name, char *out, uint32_t out_cap) {
    z52_make_short_name(display_name, out, out_cap);
}

/* ---- 2. Scrolling Selector Model (for 16-slot Photo LUT / Video LUT / Shutter Sound) ---- */

typedef struct z52_ui_pager_desc {
    uint32_t    total_items; /* e.g. 17 for OFF + Slots 1..16 */
    uint32_t  (*get_active)(void);
    void      (*on_select)(uint32_t item_idx);
    void      (*format_item)(uint32_t item_idx, char *out, uint32_t cap);
} z52_ui_pager_desc_t;

void        z52_ui_pager_open(const z52_ui_pager_desc_t *desc);
int         z52_ui_pager_pick(const z52_ui_pager_desc_t *desc, uint32_t row);
const char *z52_ui_pager_row_label(const z52_ui_pager_desc_t *desc, uint32_t row);

/* ---- 3. Generic Import / Delete Asset Manager ---- */

struct z52_slot_ref;

typedef struct {
    const char *label;
    uint32_t value;
    const char *label_zh;
} z52_import_option_t;

typedef struct z52_asset_mgr_desc {
    uint8_t     asset_class;         /* Z52_ASSET_CLASS_* */
    uint8_t     _pad[3];
    const char *import_dir;          /* e.g. "IMPORT\\PHOTO" */
    const char *ext_filter;          /* e.g. ".cube" or ".wav" */
    uint32_t    slot_min;            /* First writable slot (Photo=1, Video=2, Sound=4) */
    uint32_t    slot_max;            /* Last writable slot (16) */
    /* Scan/prepare slots strictly on locked (drive, mount_gen) */
    void      (*on_prepare_drive)(char drive, uint32_t mount_gen);
    /* Query slot occupancy on locked drive (returns 1 if occupied), filling name & optional CRC/size */
    int       (*get_slot_info)(
        uint32_t slot, char drive, char *name_out, uint32_t name_cap,
        uint32_t *out_full_crc32, uint32_t *out_file_size);
    /* Query whether (slot, drive) is currently in use / active / playing / imaging */
    int       (*is_slot_in_use)(uint32_t slot, char drive);
    /* Managed import/replace via z52_asset_svc using copied FileRef + SlotRef */
    int32_t   (*import_file)(
        const z52_file_ref_t      *file_ref,
        const struct z52_slot_ref *slot_ref,
        uint32_t                   option);
    /* Managed delete via z52_asset_svc using verified SlotRef (NEVER touches source file) */
    int32_t   (*delete_slot)(const struct z52_slot_ref *slot_ref);
    /* Optional per-file choice before the target slot. */
    const char *option_title;
    const char *option_title_zh;
    const z52_import_option_t *options;
    uint32_t option_count;
} z52_asset_mgr_desc_t;

/* Map structured Z52_ASSET_ERR_* code to concise bilingual message (all ZH glyphs verified in face[2]). */
const char *z52_ui_asset_error_text(int32_t rc, uint32_t lang);
/* Format explicit managed volume tag (e.g. "A 卡" / "Card A", "B 卡" / "Card B", "测试卡" / "VFS Q"). */
void        z52_ui_format_drive_tag(char drive, uint32_t lang, char *buf, uint32_t cap);

/* ---- Native 0x021 Confirmation Dialog Request Snapshot (validated on Yes/No return) ---- */

typedef struct z52_ui_confirm_ctx {
    uint8_t  active;
    uint8_t  sub_domain;
    char     drive;
    uint8_t  _pad;
    uint32_t session_gen;
    uint32_t page_gen;
    uint32_t mount_gen;
    uint32_t target_item_id;
    uint32_t target_slot;
    uint32_t state_ver;
    const z52_page_binding_t *owner_binding;
} z52_ui_confirm_ctx_t;

/* ---- Shared Session RAM (16 KiB at Z52_UI_SHARED_RAM_VA) ---- */

typedef struct z52_ui_shared_ram {
    /* 8-byte pad so font_recs aligns to FW_FONT_CACHE_VA (0x...8) mod 16 */
    uint64_t _font_cache_align_pad;
    /* 16-byte stride font cache records (EN/ZH label, title & ZH value styles) */
    uint64_t font_recs[6][2];
    const z52_ui_pager_desc_t  *pager_owner;
    const z52_asset_mgr_desc_t *am_owner;
    const z52_page_binding_t   *am_home_binding; /* Verified ancestor binding for AssetManager POP_TO */
    uint32_t am_home_page_gen;                   /* Verified ancestor page_gen for AssetManager POP_TO */
    uint32_t count, cursor;
    uint32_t am_selected_file, am_file_count;
    uint32_t home_row, new_slot, option_row;
    uint32_t active_lang;
    z52_ui_obj_handle_t gui_obj_handle;
    uint32_t            gui_handle_gen;
    uint32_t            gui_batch_seq;
    /* 192 B 8-byte-aligned backing for z52_gui_mount_t (owned exclusively by z52_menu_kit.c) */
    uint64_t            gui_mount_storage[24];
    z52_ui_confirm_ctx_t confirm;
    uint8_t slots[17];
    char am_drive;
    char am_status[Z52_UI_ROW_TEXT_CAP];
    char confirm_prompt[Z52_UI_ROW_TEXT_CAP]; /* bilingual prompt shown in native 0x021 Yes/No popup */
    char row_buf[Z52_UI_ROW_TEXT_CAP];        /* consumed immediately by fw_text_store_utf8 */
    char leaf_val_buf[48];                    /* right-aligned leaf 0x4B19 value formatting buffer */
    char subtitle_buf[Z52_UI_ROW_TEXT_CAP];   /* bilingual subtitle/footer formatting buffer */
    char value_buf[Z52_UI_ROW_TEXT_CAP];      /* bilingual parent right-value buffer */
    /* Cached directory listing (64 x 88 B = 5,632 B; removed in C7 when last consumer migrates) */
    z52_fs_dir_item_t dir_items[Z52_UI_MAX_DIR_FILES];
    /* Extended UTF-16LE buffers for sub-page slots 105..179 (75 x 82 B = 6,150 B) */
    uint16_t ext_u16_buf[Z52_UI_EXT_TEXT_SLOTS][Z52_UI_EXT_TEXT_MAX_U16 + 1u];
    /* Dedicated 64 KiB GUI pool control block (tracks page marks, obj blocks, draw batches) */
    z52_ui_mem_t ui_mem;
    /* Enhanced 8-layer ViewStack + PageBinding + edit/confirm state */
    z52_view_stack_t view_stack;
} z52_ui_shared_ram_t;

_Static_assert((offsetof(z52_ui_shared_ram_t, font_recs) & 15u) == 8u,
               "font_recs must match FW_FONT_CACHE_VA (0x...8 mod 16) alignment");
#ifdef FW_FONT_CACHE_VA
_Static_assert((offsetof(z52_ui_shared_ram_t, font_recs) & 15u) == (uint32_t)(FW_FONT_CACHE_VA & 15ULL),
               "font_recs must match FW_FONT_CACHE_VA (mod 16) alignment");
#endif
_Static_assert(sizeof(z52_ui_shared_ram_t) <= Z52_UI_SHARED_RAM_SIZE,
               "z52_ui_shared_ram_t (including ViewStack, ui_mem & bilingual cache) must fit in 16 KiB Z52_UI_SHARED_RAM_VA");

static inline z52_ui_shared_ram_t *z52_ui_ram(void) {
    return (z52_ui_shared_ram_t *)(uintptr_t)Z52_UI_SHARED_RAM_VA;
}

static inline z52_ui_mem_t *z52_ui_mem(void) {
    return &z52_ui_ram()->ui_mem;
}

static inline z52_view_stack_t *z52_ui_view_stack(void) {
    return &z52_ui_ram()->view_stack;
}

#endif /* Z52_UI_KIT_H */
