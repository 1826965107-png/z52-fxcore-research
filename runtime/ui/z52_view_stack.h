#ifndef Z52_VIEW_STACK_H
#define Z52_VIEW_STACK_H

#include <stddef.h>
#include <stdint.h>

#include "z52_ui_memory.h"

/*
 * 8-Layer ViewStack, Per-Frame PageBinding, Dedicated Pool Lifecycle,
 * & Unified Staged-Edit / Preview / Confirm Protocol (UI v4 Phase 3A-1).
 *
 * Pure read-only code module (ZERO writable .data/.bss, ZERO heap, ZERO libc).
 * Embedded inside the 16 KiB Layer-2 UI shared session RAM (Z52_UI_SHARED_RAM_VA),
 * which is zeroed automatically on cold boot and warm resume.
 *
 * Hard invariants (00_architecture.md & 03a1_pages.md):
 *   - Fixed 8-layer stack (Z52_VIEW_STACK_MAX_DEPTH = 8), each frame <= 32 B (<= 256 B total).
 *   - Every frame binds its OWN read-only z52_page_binding_t (vtable + RO config + IDs + nav policy).
 *   - In-place editing and confirmation NEVER consume a stack layer.
 *   - PUSH is transactional: checks depth/budget, opens page_arena mark, runs on_enter();
 *     on failure rewinds mark and leaves parent focus/draft/depth untouched.
 *   - POP / POP_TO / RESET cancel active preview with 0 writes, run on_exit(), and rewind page_arena.
 *   - POP_TO validates (binding_va, page_gen) against an existing ancestor; stale targets never pop.
 *   - Every event is filtered by domain, feature_id, session_gen, page_gen, mount_gen, and row bounds.
 */

#define Z52_VIEW_STACK_MAGIC          0x5A355653u  /* "Z5VS" */
#define Z52_VIEW_STACK_MAX_DEPTH      8u

/* Verified C1.20 native menu input event codes */
#ifndef Z52_FW_EVT_MENU
#define Z52_FW_EVT_MENU               0x2AAu
#endif
#ifndef Z52_FW_EVT_BACK
#define Z52_FW_EVT_BACK               0x2ABu
#endif
#ifndef Z52_FW_EVT_UP
#define Z52_FW_EVT_UP                 0x2AFu
#endif
#ifndef Z52_FW_EVT_DOWN
#define Z52_FW_EVT_DOWN               0x2B0u
#endif
#ifndef Z52_FW_EVT_LEFT
#define Z52_FW_EVT_LEFT               0x2B1u
#endif
#ifndef Z52_FW_EVT_RIGHT
#define Z52_FW_EVT_RIGHT              0x2B2u
#endif
#ifndef Z52_FW_EVT_OK
#define Z52_FW_EVT_OK                 0x2B7u
#endif
#ifndef Z52_FW_EVT_MAIN_DIAL_L
#define Z52_FW_EVT_MAIN_DIAL_L        0x2C9u
#endif
#ifndef Z52_FW_EVT_MAIN_DIAL_R
#define Z52_FW_EVT_MAIN_DIAL_R        0x2CAu
#endif
#ifndef Z52_FW_EVT_SUB_DIAL_L
#define Z52_FW_EVT_SUB_DIAL_L         0x2CBu
#endif
#ifndef Z52_FW_EVT_SUB_DIAL_R
#define Z52_FW_EVT_SUB_DIAL_R         0x2CCu
#endif
#ifndef Z52_FW_EVT_TOUCH_OK
#define Z52_FW_EVT_TOUCH_OK           0x2DAu
#endif
#ifndef Z52_FW_EVT_HALF_PRESS_EXIT
#define Z52_FW_EVT_HALF_PRESS_EXIT    0x2F8u
#endif
#ifndef Z52_FW_EVT_TOUCH_DOWN
#define Z52_FW_EVT_TOUCH_DOWN         0x330u
#endif

/* Normalized UI action kinds */
#define Z52_UI_ACT_NONE               0u
#define Z52_UI_ACT_MOVE_UP            1u
#define Z52_UI_ACT_MOVE_DOWN          2u
#define Z52_UI_ACT_MOVE_LEFT          3u
#define Z52_UI_ACT_MOVE_RIGHT         4u
#define Z52_UI_ACT_CONFIRM            5u  /* Physical OK 0x2B7 or Touch OK 0x2DA */
#define Z52_UI_ACT_BACK               6u  /* Physical cancel: BACK 0x2AB or edit-mode MENU 0x2AA */
#define Z52_UI_ACT_ADJUST             7u  /* Main/Sub dial with signed step delta */
#define Z52_UI_ACT_TOUCH_HIT          8u  /* Touch row hit carrying hit_item_id & row */
#define Z52_UI_ACT_EXIT               9u  /* Browse-mode MENU 0x2AA / Half-press shutter 0x2F8 */

/* Input source tags */
#define Z52_UI_SRC_KEY                0u
#define Z52_UI_SRC_TOUCH              1u
#define Z52_UI_SRC_DIAL_MAIN          2u
#define Z52_UI_SRC_DIAL_SUB           3u

/* Frame status flags */
#define Z52_VIEW_FRAME_F_EMPTY        (1u << 0)  /* List has 0 items; selection disabled */
#define Z52_VIEW_FRAME_F_CARD_BOUND   (1u << 1)  /* Invalidated immediately on card swap */
#define Z52_VIEW_FRAME_F_PAUSED       (1u << 2)  /* Beneath another pushed page */
#define Z52_VIEW_FRAME_F_ALL_DISABLED (1u << 3)  /* All visible rows disabled or read-only */

/* Page descriptor flags */
#define Z52_VIEW_PAGE_F_CARD_BOUND    (1u << 0)
#define Z52_VIEW_PAGE_F_IMMEDIATE     (1u << 1)

/* Read-only PageBinding flags */
#define Z52_BIND_F_NONE               0u
#define Z52_BIND_F_CARD_BOUND         (1u << 0)
#define Z52_BIND_F_USES_UI_POOL       (1u << 1)

/* Post-commit navigation policy */
#define Z52_NAV_DEFAULT               0u  /* Inherit binding->commit_nav */
#define Z52_NAV_STAY                  1u  /* Stay on current page after successful commit */
#define Z52_NAV_POP                   2u  /* Pop one layer after successful commit */
#define Z52_NAV_CLOSE                 3u  /* Close root page back to native parent menu */
#define Z52_NAV_POP_TO                4u  /* Pop to verified ancestor (binding + page_gen) */
#define Z52_NAV_PUSH                  5u  /* Push target binding after commit (outside dispatch_lock) */

/* Dirty / refresh flags (merged per dispatch cycle) */
#define Z52_VIEW_DIRTY_NONE           0u
#define Z52_VIEW_DIRTY_ROW            (1u << 0)
#define Z52_VIEW_DIRTY_FULL           (1u << 1)
#define Z52_VIEW_DIRTY_TITLE          (1u << 2)
#define Z52_VIEW_DIRTY_STATUS         (1u << 3)
#define Z52_VIEW_DIRTY_LANGUAGE       (1u << 4)

/* In-place edit / confirmation modes (occupy 0 stack layers) */
#define Z52_VIEW_EDIT_NONE            0u
#define Z52_VIEW_EDIT_NUMBER          1u
#define Z52_VIEW_EDIT_CONFIRM         2u

/* Edit behavior & runtime flags */
#define Z52_EDIT_F_NONE               0u
#define Z52_EDIT_F_PREVIEWABLE        (1u << 0)  /* Row declares reversible preview */
#define Z52_EDIT_F_PREVIEW_ACTIVE     (1u << 1)  /* on_preview succeeded and is active */
#define Z52_EDIT_F_PREVIEW_UNAVAIL    (1u << 2)  /* Preview failed -> "Value only", still cancellable */
#define Z52_EDIT_F_CYCLIC             (1u << 3)  /* Wrap-around (Radio) vs clamped (Stepper/Number) */
#define Z52_EDIT_F_COMMITTED          (1u << 4)  /* Guard against duplicate OK commit */

/* Persistence / deferred save states (03a1_pages.md) */
#define Z52_EDIT_SAVE_NONE            0u  /* Not applied / idle */
#define Z52_EDIT_SAVE_APPLIED_WAIT    1u  /* Business applied, async/deferred save pending */
#define Z52_EDIT_SAVE_FAILED          2u  /* Business applied, save failed (retry save only) */
#define Z52_EDIT_SAVE_CONFIRMED       3u  /* Business applied & persistence confirmed */

/* Structured return codes from page on_commit() / on_retry_save() */
#define Z52_COMMIT_OK                 0   /* Applied & confirmed saved (or no save required) */
#define Z52_COMMIT_APPLIED_PENDING    1   /* Business applied; async persistence pending */
#define Z52_COMMIT_ERR_REJECTED       (-1) /* Rejected before apply: keep draft & show reason */
#define Z52_COMMIT_ERR_SAVE_FAILED    (-2) /* Business applied, save failed: retry save only */

/* Status banner severities (bound to status_page_gen) */
#define Z52_STATUS_NONE               0u
#define Z52_STATUS_INFO               1u
#define Z52_STATUS_WARN               2u
#define Z52_STATUS_ERROR              3u

/* Reset reasons */
#define Z52_VIEW_RESET_NORMAL         0u  /* Unwind top->bottom calling on_cancel + on_exit once */
#define Z52_VIEW_RESET_WARM_RESUME    1u  /* Invalidate stale session with ZERO callbacks on stale frames */
#define Z52_VIEW_RESET_CARD_SWAP      2u  /* Invalidate stale card-bound session immediately */

/* Stack API status / error codes */
#define Z52_VIEW_OK                   0
#define Z52_VIEW_ERR_ARG              (-1)
#define Z52_VIEW_ERR_STACK_FULL       (-2)
#define Z52_VIEW_ERR_STACK_EMPTY      (-3)
#define Z52_VIEW_ERR_RECURSIVE        (-4)
#define Z52_VIEW_ERR_OOM              (-5)
#define Z52_VIEW_ERR_STALE_TARGET     (-6)

/* Dispatch outcomes */
#define Z52_VIEW_EVT_PASSTHROUGH      0
#define Z52_VIEW_EVT_CONSUMED         1
#define Z52_VIEW_EVT_DROPPED_STALE    2
#define Z52_VIEW_EVT_COMMIT_FAILED    3
#define Z52_VIEW_EVT_CLOSED           4   /* Root page closed cleanly -> exit to native parent */

/* Deferred action kinds returned by page on_event() */
#define Z52_VIEW_RES_DEFAULT          0u  /* Run framework default navigation (up/down/back) */
#define Z52_VIEW_RES_CONSUMED         1u  /* Consumed; refresh dirty_mask only */
#define Z52_VIEW_RES_PASSTHROUGH      2u  /* Let native firmware handle event */
#define Z52_VIEW_RES_PUSH             3u  /* Push next_binding */
#define Z52_VIEW_RES_POP              4u  /* Pop current page */
#define Z52_VIEW_RES_POP_TO           5u  /* Pop to verified ancestor (target_binding + target_page_gen) */
#define Z52_VIEW_RES_REPLACE          6u  /* Replace current page (same depth) */
#define Z52_VIEW_RES_COMMIT           7u  /* Single commit call via on_commit() */
#define Z52_VIEW_RES_BEGIN_EDIT       8u  /* Enter in-place numeric/discrete edit (supports dial 1st-click) */
#define Z52_VIEW_RES_BEGIN_CONFIRM    9u  /* Enter in-place destructive/overwrite confirm */
#define Z52_VIEW_RES_CLOSE            10u /* Normal close back to native parent menu */
#define Z52_VIEW_RES_RESET            11u /* Normal stack unwind exit */

/* Commit kinds passed to page on_commit() */
#define Z52_VIEW_COMMIT_DIRECT        0u  /* Choice/Toggle/Action immediate commit */
#define Z52_VIEW_COMMIT_EDIT          1u  /* Confirmed in-place edit */
#define Z52_VIEW_COMMIT_CONFIRM       2u  /* Confirmed in-place overwrite/delete/action */

struct z52_view_page_desc;
struct z52_view_stack;

/* Pure-RO per-page binding: binds behavior vtable + RO config + IDs + default commit nav */
typedef struct z52_page_binding {
    const struct z52_view_page_desc *page;         /* Page behavior vtable */
    const void                      *config;       /* Pure-RO page-specific config */
    uint16_t                         feature_id;   /* Owning feature ID */
    uint16_t                         page_id;      /* Unique page ID within scope */
    uint8_t                          commit_nav;   /* Default post-commit Z52_NAV_* */
    uint8_t                          flags;        /* Z52_BIND_F_* */
    uint16_t                         arena_budget; /* Optional per-page arena budget (0 = pool remaining) */
} z52_page_binding_t;

typedef struct z52_view_frame {
    uint16_t feature_id;       /* +0x00: owning feature ID */
    uint16_t page_id;          /* +0x02: owning page ID */
    uint32_t selected_item_id; /* +0x04: stable item ID for pop/hide position restore */
    uint16_t row;              /* +0x08: absolute selected visible row */
    uint16_t scroll_top;       /* +0x0A: viewport scroll top row */
    uint16_t item_count;       /* +0x0C: valid visible row count */
    uint16_t flags;            /* +0x0E: Z52_VIEW_FRAME_F_* */
    uint32_t page_gen;         /* +0x10: monotonic page instance generation */
    uint32_t param;            /* +0x14: lightweight caller parameter */
    uint64_t binding_va;       /* +0x18: pointer to const z52_page_binding_t */
} z52_view_frame_t;

_Static_assert(sizeof(z52_view_frame_t) <= 32u, "z52_view_frame_t must be <= 32 B");
_Static_assert(sizeof(z52_view_frame_t) * Z52_VIEW_STACK_MAX_DEPTH <= 256u,
               "8-layer ViewStack frames must be <= 256 B total");

typedef struct z52_view_edit_state {
    uint8_t  mode;             /* Z52_VIEW_EDIT_* */
    uint8_t  dirty;            /* 1 if staged_val != orig_val */
    uint8_t  flags;            /* Z52_EDIT_F_* */
    uint8_t  save_state;       /* Z52_EDIT_SAVE_* */
    uint16_t target_row;       /* visible row targeted by edit/confirm */
    uint8_t  post_nav;         /* Z52_NAV_* executed on successful commit */
    uint8_t  target_drive;     /* locked drive for confirmation */
    uint32_t target_item_id;   /* stable item ID re-verified on confirm */
    int32_t  orig_val;         /* value before edit */
    int32_t  staged_val;       /* current staged edit value */
    int32_t  min_val;          /* lower bound */
    int32_t  max_val;          /* upper bound */
    int32_t  step;             /* step size (> 0) */
    uint32_t target_slot;      /* target resource/slot re-verified on confirm */
    uint32_t page_gen;         /* page_gen when edit/confirm started */
    uint32_t mount_gen;        /* mount_gen snapshot when edit/confirm started */
    uint32_t state_ver;        /* business state version snapshotted on enter */
    uint32_t edit_gen;         /* monotonic edit session generation */
    uint32_t pop_target_gen;   /* ancestor page_gen when post_nav == Z52_NAV_POP_TO */
    const z52_page_binding_t *pop_target_binding; /* ancestor binding for POP_TO */
} z52_view_edit_state_t;

typedef struct z52_ui_action {
    uint8_t  kind;             /* Z52_UI_ACT_* */
    uint8_t  source;           /* Z52_UI_SRC_* */
    uint8_t  domain;           /* active native menu domain */
    uint8_t  has_row;          /* 1 if row/hit_item_id is valid (touch/row-addressed) */
    int16_t  delta;            /* signed dial/adjust steps */
    uint16_t feature_id;       /* 0 = wildcard, else must match top frame */
    uint32_t session_gen;      /* must match stack->session_gen */
    uint32_t page_gen;         /* must match top->page_gen */
    uint32_t mount_gen;        /* 0 = wildcard, else must match bound_mount_gen */
    uint32_t row;              /* hit row when has_row != 0 */
    uint32_t hit_item_id;      /* hit item ID when source == TOUCH */
} z52_ui_action_t;

typedef struct z52_view_commit {
    uint8_t  kind;             /* Z52_VIEW_COMMIT_* */
    uint8_t  post_nav;         /* Out/override Z52_NAV_* (default inherited from result/binding) */
    uint8_t  reserved[2];
    uint32_t row;
    uint32_t item_id;
    uint32_t target_slot;
    int32_t  value;
    uint32_t state_ver;
    uint32_t edit_gen;
    uint32_t setting_key;      /* Optional setting key ID for deferred save tracking */
    uint32_t save_ver;         /* Optional monotonic save version */
    const z52_page_binding_t *pop_target_binding;
    uint32_t pop_target_gen;
} z52_view_commit_t;

typedef struct z52_view_result {
    uint8_t  op;               /* Z52_VIEW_RES_* */
    uint8_t  post_nav;         /* Z52_NAV_* for COMMIT / BEGIN_EDIT / BEGIN_CONFIRM */
    uint8_t  edit_flags;       /* Z52_EDIT_F_* for BEGIN_EDIT */
    uint8_t  reserved;
    int16_t  initial_delta;    /* First-click dial delta applied once upon BEGIN_EDIT */
    uint16_t reserved_u16;
    uint32_t dirty_mask;       /* Z52_VIEW_DIRTY_* */
    const z52_page_binding_t *next_binding; /* for PUSH / REPLACE / POP_TO / post_nav=POP_TO */
    uint32_t target_page_gen;  /* ancestor page_gen for POP_TO */
    uint32_t param;            /* param for PUSH/REPLACE, or target_slot for CONFIRM/COMMIT */
    uint32_t item_id;          /* stable item_id for EDIT/CONFIRM/COMMIT */
    int32_t  value;            /* initial/commit value */
    int32_t  min_val;          /* for BEGIN_EDIT */
    int32_t  max_val;          /* for BEGIN_EDIT */
    int32_t  step;             /* for BEGIN_EDIT (> 0) */
} z52_view_result_t;

typedef struct z52_view_page_desc {
    uint16_t flags;            /* Z52_VIEW_PAGE_F_* */
    uint16_t viewport_rows;    /* visible rows (default 6 if 0) */
    /* Returns Z52_VIEW_OK (0) on success, or < 0 (e.g. Z52_VIEW_ERR_OOM) to roll back PUSH. */
    int  (*on_enter)(struct z52_view_stack *vs, z52_view_frame_t *frame, const void *cfg);
    void (*on_pause)(struct z52_view_stack *vs, z52_view_frame_t *frame, const void *cfg);
    void (*on_resume)(struct z52_view_stack *vs, z52_view_frame_t *frame, const void *cfg);
    void (*on_exit)(struct z52_view_stack *vs, z52_view_frame_t *frame, const void *cfg);
    uint32_t (*on_refresh)(const z52_view_frame_t *frame, uint32_t dirty_mask, const void *cfg);
    z52_view_result_t (*on_event)(
        const struct z52_view_stack *vs, const z52_view_frame_t *frame,
        const z52_ui_action_t *act, const void *cfg);
    /* Optional reversible preview hook. Return 0 if active, < 0 if unavailable/failed. */
    int (*on_preview)(
        const z52_view_frame_t *frame, uint32_t row, uint32_t item_id,
        int32_t draft_val, uint32_t edit_gen, const void *cfg);
    /* Optional idempotent cancel hook (called on BACK, pop, forced exit, preview fail). */
    void (*on_cancel)(
        const z52_view_frame_t *frame, uint32_t row, uint32_t item_id,
        uint32_t edit_gen, const void *cfg);
    /* Single commit hook. Returns Z52_COMMIT_* (0=OK, 1=APPLIED_PENDING, -1=REJECTED, -2=SAVE_FAILED). */
    int (*on_commit)(
        const z52_view_frame_t *frame, z52_view_commit_t *commit, const void *cfg);
    /* Optional save-only retry hook when save_state == Z52_EDIT_SAVE_FAILED (never re-applies business logic). */
    int (*on_retry_save)(
        const z52_view_frame_t *frame, const z52_view_commit_t *commit, const void *cfg);
    /* Optional read-only business state version query for stale-edit / stale-confirm detection. */
    uint32_t (*get_state_ver)(const z52_view_frame_t *frame, uint32_t row, const void *cfg);
    /* Optional: resolves stable selected_item_id after pop/resume or dynamic row visibility change. */
    int (*resolve_item_row)(
        const z52_view_frame_t *frame, uint32_t item_id,
        uint32_t *out_row, uint32_t *out_count, const void *cfg);
} z52_view_page_desc_t;

typedef struct z52_view_stack {
    uint32_t magic;            /* +0x00: Z52_VIEW_STACK_MAGIC */
    uint8_t  depth;            /* +0x04: 0..8 */
    uint8_t  domain;           /* +0x05: active native menu domain */
    uint8_t  dispatch_lock;    /* +0x06: non-zero inside callback (blocks recursive stack ops) */
    uint8_t  last_status;      /* +0x07: last operation status code */
    uint32_t session_gen;      /* +0x08: monotonic session generation */
    uint32_t next_page_gen;    /* +0x0C: monotonic page generation allocator */
    uint32_t next_edit_gen;    /* +0x10: monotonic edit session generation */
    uint32_t bound_mount_gen;  /* +0x14: optional locked card mount_gen (0 = unbound) */
    uint8_t  bound_drive;      /* +0x18: locked drive ('A'/'B'/'Q'/0) */
    uint8_t  language;         /* +0x19: active effective UI language */
    uint16_t pending_dirty;    /* +0x1A: merged dirty bits pending refresh */
    uint32_t commit_count;     /* +0x1C: total successful commits */
    uint32_t dropped_events;   /* +0x20: total stale/mismatched events rejected */
    uint32_t stack_full_count; /* +0x24: total rejected pushes at depth == 8 */
    uint32_t recursive_blocks; /* +0x28: total blocked recursive stack mutations */
    uint32_t push_fail_count;  /* +0x2C: total rolled-back failed pushes (e.g. pool OOM) */
    uint32_t status_page_gen;  /* +0x30: page_gen owning active status/error notice */
    uint8_t  status_severity;  /* +0x34: Z52_STATUS_* */
    uint8_t  last_save_state;  /* +0x35: Z52_EDIT_SAVE_* for async save tracking */
    uint16_t _pad_st;          /* +0x36 */
    int32_t  status_code;      /* +0x38: structured error/status code */
    uint32_t last_save_key;    /* +0x3C: setting key ID for latest deferred save */
    uint32_t last_save_ver;    /* +0x40: monotonic save version (older notifications ignored) */
    uint32_t _pad_ptr;         /* +0x44 */
    z52_ui_mem_t *ui_mem;      /* +0x48: optional attached dedicated GUI memory pool */
    z52_view_edit_state_t edit;
    z52_view_frame_t frames[Z52_VIEW_STACK_MAX_DEPTH];
} z52_view_stack_t;

_Static_assert(sizeof(z52_view_stack_t) <= 512u, "z52_view_stack_t must stay compact (<= 512 B)");

/* ---- Core ViewStack Lifecycle APIs ---- */

void z52_view_stack_init(
    z52_view_stack_t *vs, uint8_t domain, char drive, uint32_t mount_gen, uint8_t language);
void z52_view_stack_attach_mem(z52_view_stack_t *vs, z52_ui_mem_t *ui_mem);

int z52_view_push(
    z52_view_stack_t *vs, const z52_page_binding_t *binding, uint32_t param);
int z52_view_pop(z52_view_stack_t *vs);
int z52_view_pop_to(
    z52_view_stack_t *vs, const z52_page_binding_t *target_binding, uint32_t target_page_gen);
int z52_view_replace(
    z52_view_stack_t *vs, const z52_page_binding_t *binding, uint32_t param);
const z52_view_frame_t   *z52_view_current(const z52_view_stack_t *vs);
const z52_page_binding_t *z52_view_frame_binding(const z52_view_frame_t *frame);
uint32_t z52_view_refresh(z52_view_stack_t *vs, uint32_t dirty_mask);
void z52_view_reset(z52_view_stack_t *vs, uint32_t reason);
void z52_view_cancel_active_edit(z52_view_stack_t *vs);

/* Page-scoped pool helpers (safe wrappers for page callbacks using top frame's depth & page_gen) */
void *z52_view_page_alloc(
    z52_view_stack_t *vs, const z52_view_frame_t *frame, uint32_t size, uint32_t align);
int   z52_view_page_set_instance(
    z52_view_stack_t *vs, const z52_view_frame_t *frame, void *instance, uint32_t size);
void *z52_view_page_get_instance(
    const z52_view_stack_t *vs, const z52_view_frame_t *frame);

/* Page-gen-bound status / error notice helpers */
void z52_view_set_status(
    z52_view_stack_t *vs, uint32_t page_gen, uint8_t severity, int32_t code);
void z52_view_clear_status(z52_view_stack_t *vs);

/* Async / deferred persistence completion notification (ignores stale older save_ver) */
int z52_view_notify_save_result(
    z52_view_stack_t *vs, uint32_t setting_key, uint32_t save_ver, int rc);

/* Language switch refreshes top page without clearing stack or altering settings */
uint32_t z52_view_on_language_change(z52_view_stack_t *vs, uint8_t new_language);

/* Update top frame selection metadata safely (e.g. from on_enter/on_resume) */
void z52_view_frame_set_list(
    z52_view_frame_t *frame, uint16_t item_count, uint16_t row, uint32_t selected_item_id, uint16_t scroll_top);

/* Wide signed arithmetic helper for bounded/cyclic numeric step calculation */
int32_t z52_view_step_value(
    int32_t current, int32_t delta, int32_t min_val, int32_t max_val, int32_t step, uint8_t cyclic);

/* ---- Native C1.20 input normalization & unified event router ---- */

int z52_view_normalize_fw_event(
    uint32_t fw_event_code,
    int16_t  dial_steps,
    uint8_t  domain,
    uint32_t session_gen,
    uint32_t page_gen,
    uint32_t mount_gen,
    z52_ui_action_t *out_act);

int z52_view_dispatch_event(
    z52_view_stack_t      *vs,
    const z52_ui_action_t *act,
    uint32_t               current_mount_gen);

#endif /* Z52_VIEW_STACK_H */
