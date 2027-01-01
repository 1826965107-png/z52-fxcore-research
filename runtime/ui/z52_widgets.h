#ifndef Z52_WIDGETS_H
#define Z52_WIDGETS_H

#include <stdint.h>
#include "z52_i18n.h"
#include "z52_ui_kit.h"
#include "z52_view_stack.h"

/*
 * Declarative UI Widgets & Unified View Snapshot Contract (UI v4 Phase 3A-1).
 *
 * Pure read-only code module (ZERO writable .data/.bss, ZERO heap, ZERO libc,
 * ZERO native firmware window offsets or fw_text_* calls).
 *
 * Every declarative widget exposes a z52_widget_page_t (embedding z52_view_page_desc_t
 * as its first member). Each ViewStack frame binds its own read-only z52_page_binding_t
 * so heterogeneous nested stacks (Panel -> List / AssetManager / FilePicker / InfoViewer)
 * always use the active frame's exact config and navigation policy.
 */

/* Hardware-agnostic vector control kinds (rendered by z52_ui_draw -> z52_vg -> z52_gui_object) */
#define Z52_UI_CTRL_NONE        0u
#define Z52_UI_CTRL_SEGMENTS    1u /* Cumulative rounded segment blocks (value 0..count) */
#define Z52_UI_CTRL_RADIO       2u /* Exclusive single-lit rounded segment (active index 0..count-1) */
#define Z52_UI_CTRL_SLIDER      3u /* Continuous single-ended slider (min_val..max_val) */
#define Z52_UI_CTRL_BIDIR       4u /* Bidirectional slider with center zero tick (min_val < 0 < max_val) */
#define Z52_UI_CTRL_TOGGLE      5u /* Native-look rounded capsule pill toggle (0=OFF, 1=ON) */
#define Z52_UI_CTRL_SUBPAGE     6u /* Single right-pointing branch chevron '>' */

#define Z52_UI_CTRL_F_EDITING   (1u << 0) /* Active edit mode: flanking '< >' adjustment arrows */
#define Z52_UI_CTRL_F_DISABLED  (1u << 1) /* Dimmed / non-interactive row */
#define Z52_UI_CTRL_F_FOCUSED   (1u << 2) /* Highlighted yellow focus row (high-contrast ink) */
#define Z52_UI_CTRL_F_AT_MIN    (1u << 3) /* Endpoint-clamped lower bound: dim left arrow */
#define Z52_UI_CTRL_F_AT_MAX    (1u << 4) /* Endpoint-clamped upper bound: dim right arrow */

/* Native adapter input-capability bitmask (computed per top page, never single-bool override) */
#define Z52_UI_CAP_STAY_ON_PICK  (1u << 0) /* OK/Right/Touch stays on leaf page (0x6E2) */
#define Z52_UI_CAP_BACK          (1u << 1) /* Intercepts LEFT/BACK for ViewStack pop/cancel */
#define Z52_UI_CAP_DIAL          (1u << 2) /* Intercepts Main/Sub dial for ViewStack ADJUST */
#define Z52_UI_CAP_EDIT          (1u << 3) /* Intercepts MENU(0x2AA)/UP/DOWN/L/R for staged edit */
#define Z52_UI_CAP_READONLY      (1u << 4) /* Empty / all-disabled / InfoViewer: back & read only */

typedef struct z52_ui_control {
    uint8_t kind;     /* Z52_UI_CTRL_* */
    uint8_t flags;    /* Z52_UI_CTRL_F_* */
    uint8_t count;    /* SEGMENTS / RADIO: total segments (2..8) */
    uint8_t _pad;
    int32_t value;    /* SEGMENTS: filled 0..count; RADIO: idx; TOGGLE: 0/1; SLIDER/BIDIR: current */
    int32_t min_val;  /* SLIDER / BIDIR: lower bound */
    int32_t max_val;  /* SLIDER / BIDIR: upper bound */
} z52_ui_control_t;

typedef struct z52_ui_view_snapshot {
    const char *title;           /* UTF-8 title or status banner override */
    const char *subtitle;        /* Optional UTF-8 footer/context/hint line, or NULL */
    uint16_t    row_count;       /* Visible valid rows (0..Z52_UI_MAX_ROWS) */
    uint16_t    cursor;          /* Active selected visible row */
    int32_t     checked_row;     /* >= 0 for native checkmark, -1 for none */
    uint8_t     input_caps;      /* Z52_UI_CAP_* bitmask driving native event table selection */
    uint8_t     show_chevrons;   /* 1 = show trailing '>' chevron on branch rows */
    uint8_t     all_disabled;    /* 1 = no focusable/interactive rows (only back/read allowed) */
    uint8_t     _pad;
    const char *(*format_row)(
        const z52_view_stack_t *vs,
        const z52_view_frame_t *frame,
        uint32_t row,
        uint32_t lang,
        char *buf,
        uint32_t cap,
        const void *cfg);
    /* Optional independent right-aligned value formatter for native leaf 0x4B19 column */
    const char *(*format_row_value)(
        const z52_view_stack_t *vs,
        const z52_view_frame_t *frame,
        uint32_t row,
        uint32_t lang,
        char *buf,
        uint32_t cap,
        const void *cfg);
    uint8_t (*is_row_disabled)(uint32_t row, const void *cfg);
    uint8_t (*get_row_control)(uint32_t row, const void *cfg, z52_ui_control_t *out);
    const void *row_cfg;
} z52_ui_view_snapshot_t;

typedef struct z52_widget_page {
    z52_view_page_desc_t base;
    void (*build_snapshot)(
        const z52_view_stack_t *vs,
        const z52_view_frame_t *frame,
        uint32_t lang,
        const void *cfg,
        z52_ui_view_snapshot_t *out);
} z52_widget_page_t;

/* ---- 1. Choice / Toggle Widget ---- */

typedef struct z52_widget_choice {
    z52_bilingual_text_t        title;
    const z52_bilingual_text_t *options;
    const z52_bilingual_text_t *short_options;
    uint32_t                    option_count;
    uint32_t                  (*get_value)(void);
    int                       (*on_pick)(uint32_t idx);
    const char               *(*get_short_label)(uint32_t idx);
    z52_bilingual_text_t        confirm_prompt; /* Optional: non-empty en triggers native 0x021 Yes/No popup */
} z52_widget_choice_t;

/* ---- 2. Multi-Row Parameter Panel Widget (7 declarative row kinds) ---- */

#define Z52_PANEL_ROW_STEPPER 0u /* Clamped 0..count-1 + SEGMENTS bar (staged edit + dial 1st-click) */
#define Z52_PANEL_ROW_RADIO   1u /* Cyclic  0..count-1 + RADIO bar (staged edit + dial 1st-click) */
#define Z52_PANEL_ROW_TOGGLE  2u /* Binary 0/1 switch: flips in place, right-aligned toggle icon */
#define Z52_PANEL_ROW_SUBPAGE 3u /* Branch row with '>' chevron pushing sub_binding on Right/OK */
#define Z52_PANEL_ROW_NUMBER  4u /* Signed int32 bounded numeric control with positive step & unit */
#define Z52_PANEL_ROW_ACTION  5u /* One-shot action with optional busy guard & native 0x021 confirm */
#define Z52_PANEL_ROW_INFO    6u /* Non-focusable read-only informational row */

typedef struct z52_panel_row_desc {
    uint32_t                    row_id;          /* Stable non-zero ID independent of index/language */
    z52_bilingual_text_t        label;           /* Bilingual row property name */
    const z52_bilingual_text_t *value_labels;    /* Bilingual value names [0..count-1] for STEPPER/RADIO */
    uint8_t                     kind;            /* Z52_PANEL_ROW_* */
    uint8_t                     count;           /* Discrete count (2..8) for STEPPER/RADIO/TOGGLE */
    uint8_t                     previewable;     /* 1 = reversible on_preview / on_cancel enabled */
    uint8_t                     _pad;
    /* Discrete callbacks (STEPPER / RADIO / TOGGLE) */
    uint32_t                  (*get_val)(void);
    int                       (*set_val)(uint32_t val);
    /* Signed numeric fields & callbacks (NUMBER) */
    int32_t                     min_val;
    int32_t                     max_val;
    int32_t                     step;            /* > 0 */
    z52_bilingual_text_t        unit;            /* Optional unit suffix, e.g. {"%", "%"} or {"EV", "EV"} */
    int32_t                   (*get_i32)(void);
    int                       (*set_i32)(int32_t val);
    const char               *(*format_num_val)(int32_t val, uint32_t lang, char *buf, uint32_t cap);
    /* Reversible preview, cancel, retry-save, & version hooks (optional) */
    int                       (*on_preview)(int32_t draft_val, uint32_t edit_gen);
    void                      (*on_cancel)(uint32_t edit_gen);
    int                       (*on_retry_save)(int32_t val);
    uint32_t                  (*get_state_ver)(void);
    /* Visibility, disable, & reason predicates (read-only, no I/O) */
    uint8_t                   (*is_visible)(void);  /* NULL => always visible */
    uint8_t                   (*is_disabled)(void); /* NULL => enabled (unless is_enabled returns 0) */
    uint8_t                   (*is_enabled)(void);  /* Optional positive predicate */
    z52_bilingual_text_t        disabled_reason;    /* Optional footer reason when disabled */
    /* Action callbacks & confirm (ACTION) */
    int                       (*on_action)(void);
    uint8_t                   (*is_busy)(void);
    z52_bilingual_text_t        confirm_prompt;     /* Optional 0x021 confirm prompt */
    /* Subpage / Info dynamic value & target binding */
    const char               *(*get_value_label)(uint32_t lang, char *buf, uint32_t cap);
    const z52_page_binding_t   *sub_binding;        /* Pushed on ViewStack when kind == SUBPAGE */
} z52_panel_row_desc_t;

typedef struct z52_widget_panel {
    z52_bilingual_text_t        title;
    const z52_panel_row_desc_t *rows;
    const z52_bilingual_text_t *short_options;   /* Optional parent right-value table indexed by get_value() */
    uint32_t                    row_count;
    uint32_t                    short_count;
    uint32_t                  (*get_value)(void);
    const char               *(*get_short_label)(uint32_t val);
    /* Optional explicit teardown notification for page-owned background work.
     * Called only when this panel is actually unwound, never on redraw/pause. */
    void                      (*on_exit)(void);
} z52_widget_panel_t;

/* ---- 3. Dynamic Scrolling List Widget ---- */

typedef struct z52_widget_list {
    z52_bilingual_text_t        title;
    const z52_bilingual_text_t *fallback_options;
    const z52_bilingual_text_t *fallback_shorts;
    uint32_t                    capacity;
    uint32_t                  (*get_value)(void);
    int                       (*on_pick)(uint32_t row);
    void                      (*on_open)(void);
    const char               *(*get_option_label)(uint32_t row);
    const char               *(*get_short_label)(uint32_t val);
    const char               *(*get_subtitle)(uint32_t lang, char *buf, uint32_t cap);
} z52_widget_list_t;

/* ---- 4. Reusable SD FilePicker Widget (page_arena subdirectory & pagination) ---- */

/* Sentinel passed as user_ctx when FilePickerWidget invokes on_file_picked from a confirmed 0x021 dialog. */
#define Z52_FP_PICK_CONFIRMED ((const void *)(uintptr_t)1u)

typedef struct z52_widget_file_picker {
    z52_bilingual_text_t      title;
    const char               *dir;
    const char               *ext_filter;
    z52_bilingual_text_t      fixed_first_item; /* Optional fixed row 0 at depth 0 (e.g. "Stock (ROM)") */
    z52_view_result_t       (*on_file_picked)(
        uint32_t idx, const z52_file_ref_t *ref, const void *user_ctx);
    const z52_page_binding_t *next_binding;     /* Optional declarative next page pushed on pick */
    const void               *user_ctx;
    const z52_browse_io_t    *browse_io;        /* NULL in firmware -> native fw_fs / QSD2 */
} z52_widget_file_picker_t;

/* ---- 5. Multi-Layer Asset Manager Orchestrator ---- */

typedef struct z52_widget_asset_mgr {
    z52_bilingual_text_t        title;
    const z52_asset_mgr_desc_t *desc;
    const z52_browse_io_t      *browse_io;      /* NULL in firmware -> native fw_fs / QSD2 */
} z52_widget_asset_mgr_t;

/* ---- 6. Read-Only Wrapped InfoViewer Widget ---- */

typedef struct z52_widget_info_viewer {
    z52_bilingual_text_t  title;
    const char           *body_zh;
    const char           *body_en;
    const char         *(*get_text)(uint32_t lang, char *buf, uint32_t cap);
    uint32_t              max_line_px;  /* 0 => default 660 px */
    uint32_t              max_line_u16; /* 0 => default 38 UTF-16 code units */
} z52_widget_info_viewer_t;

/* Built-in pure-RO declarative widget page descriptors */
extern const z52_widget_page_t k_z52_widget_choice_page;
extern const z52_widget_page_t k_z52_widget_panel_page;
extern const z52_widget_page_t k_z52_widget_list_page;
extern const z52_widget_page_t k_z52_widget_file_picker_page;
extern const z52_widget_page_t k_z52_widget_am_home_page;
extern const z52_widget_page_t k_z52_widget_info_viewer_page;

/* Reusable FilePicker helpers (runtime/ui/widgets/file_picker.c) */
void     z52_ui_file_picker_format_name(const char *name, char *buf, uint32_t cap);
void     z52_ui_file_picker_format_dir(char drive, const char *root_dir, const char *sub_dir, char *buf, uint32_t cap);
/* Retrieve independent copied FileRef from an active FilePicker frame (NULL if none picked). */
const z52_file_ref_t *z52_ui_file_picker_last_ref(const z52_view_stack_t *vs, const z52_view_frame_t *frame);

/* Parent-row right-column summary formatters (one per widget type) */
const char *z52_widget_choice_parent_value(const void *cfg, uint32_t lang, char *buf, uint32_t cap);
const char *z52_widget_panel_parent_value(const void *cfg, uint32_t lang, char *buf, uint32_t cap);
const char *z52_widget_list_parent_value(const void *cfg, uint32_t lang, char *buf, uint32_t cap);
const char *z52_widget_am_parent_value(const void *cfg, uint32_t lang, char *buf, uint32_t cap);
const char *z52_widget_file_picker_parent_value(const void *cfg, uint32_t lang, char *buf, uint32_t cap);
const char *z52_widget_info_viewer_parent_value(const void *cfg, uint32_t lang, char *buf, uint32_t cap);

/* Query uniform view snapshot for the current top ViewStack frame (uses top frame's OWN binding!) */
int z52_widget_build_top_snapshot(
    const z52_view_stack_t *vs,
    uint32_t lang,
    z52_ui_view_snapshot_t *out);

/* Reusable Confirmation Dialog state, validation & prompt helpers (runtime/ui/widgets/confirm.c) */
void        z52_ui_confirm_set_prompt(const char *prompt);
void        z52_ui_confirm_set_slot_prompt(const z52_bilingual_text_t *prefix, uint32_t slot, uint32_t lang);
const char *z52_ui_confirm_get_prompt(void);
void        z52_ui_confirm_activate(
    uint32_t sub_domain, const z52_view_stack_t *vs, const z52_view_frame_t *top);
int         z52_ui_confirm_is_active(void);
int         z52_ui_confirm_take_and_validate(
    const z52_view_stack_t *vs,
    uint32_t live_mount_gen,
    uint32_t *out_sub_domain);
void        z52_ui_confirm_clear(void);

#endif /* Z52_WIDGETS_H */
