/*
 * z52_gui_object.h — Single Native GUI Overlay Object Lifecycle Driver (UI v4 Phase 3A-2).
 *
 * Pure read-only code module (ZERO writable .data/.bss, ZERO heap, ZERO libc).
 * Layering boundary (03a2_graphics.md):
 *   - Lives in runtime/drivers/; NEVER includes runtime/ui/ or features/.
 *   - Manages the single FXCore native GUI object mounted at the tail of a native
 *     menu list container ([win+0x20]) using Fenestra-inspired safety invariants:
 *       1. Prepare -> verify storage/target -> init base obj with draw disabled.
 *       2. Mount -> reject duplicates -> insert -> verify membership -> enable draw.
 *       3. Draw callback -> validate handle/state/non-reentrant -> acquire batch ref
 *          -> execute via z52_vg -> release ref -> latch first error on fault.
 *       4. Revoke -> idempotent non-blocking close of draw admission.
 *       5. Remove & Reclaim -> verify in_flight_draw == 0 -> remove -> double-check
 *          membership -> quarantine block if removal cannot be confirmed!
 */
#ifndef Z52_GUI_OBJECT_H
#define Z52_GUI_OBJECT_H

#include <stddef.h>
#include <stdint.h>

#include "z52_vg.h"

#define Z52_GUI_MOUNT_MAGIC         0x5A35474Du /* "Z5GM" */
#define Z52_GUI_COOKIE_MAGIC        0x5A354743u /* "Z5GC" */

/* Mount lifecycle states */
#define Z52_GUI_ST_UNMOUNTED        0u
#define Z52_GUI_ST_PREPARED         1u
#define Z52_GUI_ST_MOUNTED          2u
#define Z52_GUI_ST_REVOKED          3u
#define Z52_GUI_ST_QUARANTINED      4u

/* Status / error codes */
#define Z52_GUI_OK                  0
#define Z52_GUI_ERR_ARG             (-1)
#define Z52_GUI_ERR_STATE           (-2)
#define Z52_GUI_ERR_STALE           (-3)
#define Z52_GUI_ERR_DUPLICATE       (-4)
#define Z52_GUI_ERR_INSERT_FAIL     (-5)
#define Z52_GUI_ERR_BUSY            (-6)
#define Z52_GUI_ERR_QUARANTINED     (-7)
#define Z52_GUI_ERR_FAULT           (-8)

/* Versioned handle binding adapter operations to a specific mount instance */
typedef struct z52_gui_handle {
    uint32_t mount_gen;
} z52_gui_handle_t;

/* Adapter-supplied batch consumer hooks (decouples driver from runtime/ui/z52_ui_memory.h) */
typedef struct z52_gui_batch_consumer {
    void *ctx;
    /* Acquire read reference to currently published batch. Returns 1 on valid batch, 0 if none. */
    int  (*acquire)(void *ctx, uint64_t *out_token, const void **out_ptr, uint32_t *out_len);
    /* Release previously acquired read reference (always paired 1:1 with successful acquire). */
    void (*release)(void *ctx, uint64_t token);
} z52_gui_batch_consumer_t;

/* Optional native container ops vtable (NULL => default C1.20 fw_gui_container_* backend;
 * injectable by host unit tests for fault-injection & Fenestra lifecycle verification). */
typedef struct z52_gui_container_ops {
    void *ctx;
    int (*add)(void *ctx, void *container, void *obj);
    int (*remove)(void *ctx, void *container, void *obj);
    int (*contains)(void *ctx, void *container, void *obj);
    int (*mark_dirty)(void *ctx, void *container);
} z52_gui_container_ops_t;

/* Telemetry snapshot for debug diagnostics & resource-reclamation acceptance */
typedef struct z52_gui_stats {
    uint32_t state;
    uint32_t mount_gen;
    uint32_t in_flight_draw;
    uint32_t fault_latched;
    int32_t  first_error;
    uint32_t draw_error_count;
    uint32_t draw_count;
    uint32_t mount_count;
    uint32_t remove_count;
    uint32_t quarantine_count;
} z52_gui_stats_t;

/* Native container/object draw_v2 callback signature */
typedef uint32_t (*z52_gui_draw_fn_t)(void *obj, const int16_t *clip_xyxy, uint32_t (*pred)(void));

/* Caller-owned mount control block (zero static writable globals; lives in caller's RAM) */
typedef struct z52_gui_mount {
    uint32_t                 magic;
    uint32_t                 state;            /* Z52_GUI_ST_* */
    uint32_t                 mount_gen;        /* Monotonic non-zero handle identity */
    uint32_t                 next_gen;         /* Next generation counter */
    uint32_t                 page_id;
    uint32_t                 draw_enabled;
    uint32_t                 in_flight_draw;
    uint32_t                 fault_latched;
    int32_t                  first_error;
    uint32_t                 draw_error_count;
    uint32_t                 draw_count;
    uint32_t                 mount_count;
    uint32_t                 remove_count;
    uint32_t                 quarantine_count;
    void                    *window;
    void                    *container;
    void                    *native_obj;
    uint32_t                 native_obj_size;
    uint8_t                  exposed;          /* 1 once native_obj was exposed to container */
    uint8_t                  was_mounted;      /* 1 once mount completed and bumped mount_count */
    uint8_t                  _pad0[2];
    z52_vg_rect_t            bounds;
    z52_gui_batch_consumer_t consumer;
    const z52_gui_container_ops_t *cops;       /* NULL => C1.20 native container ops */
    const z52_vg_ops_t      *vg_ops;           /* NULL => C1.20 synchronous GRAPHIC VG ops */
    z52_gui_draw_fn_t        saved_container_draw; /* Saved native container->draw_v2 while mounted */
} z52_gui_mount_t;

/* Initialize caller-owned mount control block (idempotent if already initialized). */
void z52_gui_mount_init(z52_gui_mount_t *m);

/* Stage 1: Prepare native GUI object inside caller's obj_block (draw stays disabled).
 * If this fails, object was never exposed to firmware and caller may release obj_block directly. */
int z52_gui_obj_prepare(
    z52_gui_mount_t                *m,
    void                           *window,
    void                           *container,
    uint32_t                        page_id,
    void                           *obj_storage,
    uint32_t                        obj_storage_size,
    const z52_vg_rect_t            *initial_bounds,
    const z52_gui_batch_consumer_t *consumer,
    const z52_gui_container_ops_t  *cops,
    const z52_vg_ops_t             *vg_ops,
    z52_gui_handle_t               *out_handle);

/* Stage 2: Insert prepared object into container, verify unique membership, enable draw. */
int z52_gui_obj_mount(z52_gui_mount_t *m, z52_gui_handle_t handle);

/* Stage 3: Update bounds & mark native GUI object dirty for next container draw pass. */
int z52_gui_obj_notify_batch(z52_gui_mount_t *m, z52_gui_handle_t handle, const z52_vg_rect_t *bounds);

/* Optional: Wrap native container->draw_v2 while mounted (bare-metal default backend only;
 * automatically restored on revoke / remove_and_reclaim). Ensures native partial repaints
 * (e.g. touchscreen focus moves) always re-composite the overlay on top of sibling rows. */
void z52_gui_obj_install_container_draw_wrap(
    z52_gui_mount_t *m, z52_gui_handle_t handle, z52_gui_draw_fn_t wrap_fn);
z52_gui_draw_fn_t z52_gui_obj_saved_container_draw(const z52_gui_mount_t *m);

/* Stage 4: Idempotent non-blocking revoke of draw admission (safe to call repeatedly). */
int z52_gui_obj_revoke(z52_gui_mount_t *m, z52_gui_handle_t handle);

/* Stage 5 & 6: Remove from container (only if in_flight_draw == 0) and double-check membership.
 * Returns Z52_GUI_OK if confirmed removed (caller may release obj_block).
 * Returns Z52_GUI_ERR_QUARANTINED if object is still present in container (caller MUST quarantine obj_block!).
 * Returns Z52_GUI_ERR_BUSY if a draw callback is currently in flight. */
int z52_gui_obj_remove_and_reclaim(z52_gui_mount_t *m, z52_gui_handle_t handle, int target_valid);

/* Invoke draw callback directly (used by native container trampoline and host tests). */
uint32_t z52_gui_obj_dispatch_draw(void *native_obj, const int16_t *clip_xyxy, uint32_t (*pred)(void));

/* Query telemetry snapshot */
void z52_gui_obj_get_stats(const z52_gui_mount_t *m, z52_gui_stats_t *out);

/* Return minimum required storage size in bytes for obj_storage. */
uint32_t z52_gui_obj_min_storage_bytes(void);

#endif /* Z52_GUI_OBJECT_H */
