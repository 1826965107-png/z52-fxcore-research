/*
 * z52_gui_object.c — Single Native GUI Overlay Object Lifecycle Driver (UI v4 Phase 3A-2).
 *
 * Pure read-only code module (ZERO writable .data/.bss, ZERO heap, ZERO libc).
 */
#include "z52_gui_object.h"
#include "z52_mem.h"
#include "fw_platform_backend.h"

/* Cookie placed right after the FW_GUI_OBJ_SIZE native object inside caller's obj_block */
typedef struct z52_gui_obj_cookie {
    uint32_t         magic;
    uint32_t         mount_gen;
    z52_gui_mount_t *mount;
} z52_gui_obj_cookie_t;

#define Z52_GUI_OBJ_TOTAL_MIN  ((uint32_t)((FW_GUI_OBJ_SIZE + 7u) & ~7u) + (uint32_t)sizeof(z52_gui_obj_cookie_t))

static inline z52_gui_obj_cookie_t *obj_cookie(void *native_obj) {
    uint32_t off = (uint32_t)((FW_GUI_OBJ_SIZE + 7u) & ~7u);
    return (z52_gui_obj_cookie_t *)((uint8_t *)native_obj + off);
}

uint32_t z52_gui_obj_min_storage_bytes(void) {
    return Z52_GUI_OBJ_TOTAL_MIN;
}

/* ---- Default C1.20 Native Container Backend ---- */

static int fw_default_container_add(void *ctx, void *container, void *obj) {
    (void)ctx;
    if (!container || !obj) return 0;
#if FW_BE_BARE_METAL
    fw_gui_container_add(container, obj);
#endif
    return 1;
}

static int fw_default_container_remove(void *ctx, void *container, void *obj) {
    (void)ctx;
    if (!container || !obj) return 0;
#if FW_BE_BARE_METAL
    return fw_gui_container_remove(container, obj) ? 1 : 0;
#else
    return 1;
#endif
}

static int fw_default_container_contains(void *ctx, void *container, void *obj) {
    (void)ctx;
    if (!container || !obj) return 0;
#if FW_BE_BARE_METAL
    void *node = NULL;
    fw_gui_container_find_node(container, obj, &node);
    return (node != NULL) ? 1 : 0;
#else
    return 0;
#endif
}

static int fw_default_container_mark_dirty(void *ctx, void *container) {
    (void)ctx;
    if (!container) return 0;
#if FW_BE_BARE_METAL
    return fw_gui_container_mark_dirty(container, 1u) ? 1 : 0;
#else
    return 1;
#endif
}

static const z52_gui_container_ops_t k_default_container_ops = {
    .ctx        = NULL,
    .add        = fw_default_container_add,
    .remove     = fw_default_container_remove,
    .contains   = fw_default_container_contains,
    .mark_dirty = fw_default_container_mark_dirty,
};

static inline const z52_gui_container_ops_t *active_cops(const z52_gui_mount_t *m) {
    return (m && m->cops) ? m->cops : &k_default_container_ops;
}

static uint32_t next_nonzero_mount_gen(uint32_t *counter) {
    (*counter)++;
    if (*counter == 0u) *counter = 1u;
    return *counter;
}

static int handle_matches(const z52_gui_mount_t *m, z52_gui_handle_t h) {
    return (m != NULL &&
            m->magic == Z52_GUI_MOUNT_MAGIC &&
            h.mount_gen != 0u &&
            m->mount_gen == h.mount_gen);
}

void z52_gui_mount_init(z52_gui_mount_t *m) {
    if (!m) return;
    if (m->magic == Z52_GUI_MOUNT_MAGIC) return;
    z52_mem_zero(m, sizeof(*m));
    m->magic    = Z52_GUI_MOUNT_MAGIC;
    m->state    = Z52_GUI_ST_UNMOUNTED;
    m->next_gen = 1u;
}

/* Native container draw callback trampoline (+0xB0) */
uint32_t z52_gui_obj_dispatch_draw(void *native_obj, const int16_t *clip_xyxy, uint32_t (*pred)(void)) {
    (void)pred;
    if (!native_obj) return 0u;
    const z52_gui_obj_cookie_t *ck = obj_cookie(native_obj);
    if (ck->magic != Z52_GUI_COOKIE_MAGIC || !ck->mount) {
        return 0u;
    }
    z52_gui_mount_t *m = ck->mount;
    if (m->magic != Z52_GUI_MOUNT_MAGIC ||
        m->state != Z52_GUI_ST_MOUNTED ||
        m->mount_gen != ck->mount_gen ||
        m->native_obj != native_obj ||
        !m->draw_enabled ||
        m->fault_latched) {
        return 0u;
    }
    /* Non-reentrant guard: never recurse or re-enter draw callback */
    if (m->in_flight_draw != 0u) {
        return 0u;
    }
    if (!m->consumer.acquire || !m->consumer.release) {
        return 0u;
    }

    m->in_flight_draw++;

    uint64_t    token     = 0ULL;
    const void *batch_ptr = NULL;
    uint32_t    batch_len = 0u;
    if (m->consumer.acquire(m->consumer.ctx, &token, &batch_ptr, &batch_len) && batch_ptr && batch_len >= sizeof(z52_vg_batch_hdr_t)) {
        const z52_vg_batch_hdr_t *hdr = (const z52_vg_batch_hdr_t *)batch_ptr;
        /* Verify batch belongs to THIS mount generation before consuming */
        if (hdr->magic == Z52_VG_BATCH_MAGIC && hdr->mount_gen == m->mount_gen) {
            z52_vg_rect_t native_clip;
            const z52_vg_rect_t *clip_ptr = NULL;
            if (clip_xyxy) {
                native_clip.x0 = clip_xyxy[0];
                native_clip.y0 = clip_xyxy[1];
                native_clip.x1 = clip_xyxy[2];
                native_clip.y1 = clip_xyxy[3];
                clip_ptr = &native_clip;
            }
            z52_vg_exec_result_t res;
            int rc = z52_vg_execute_batch(batch_ptr, batch_len, clip_ptr, m->vg_ops, &res);
            if (rc != Z52_VG_OK) {
                /* Latch first error & stop drawing cleanly; never touch text/viewport/settings */
                m->draw_error_count++;
                if (!m->fault_latched) {
                    m->fault_latched = 1u;
                    m->first_error   = rc;
                }
                m->draw_enabled = 0u;
            } else {
                m->draw_count++;
            }
        }
        m->consumer.release(m->consumer.ctx, token);
    }

    m->in_flight_draw--;
    return 1u;
}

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
    z52_gui_handle_t               *out_handle) {
    if (out_handle) out_handle->mount_gen = 0u;
    if (!m || !window || !container || !obj_storage || !consumer || !consumer->acquire || !consumer->release) {
        return Z52_GUI_ERR_ARG;
    }
    if (obj_storage_size < Z52_GUI_OBJ_TOTAL_MIN || (((uintptr_t)obj_storage) & 7u) != 0u) {
        return Z52_GUI_ERR_ARG;
    }
    z52_gui_mount_init(m);
    if (m->state == Z52_GUI_ST_QUARANTINED) {
        /* Refuse to remount while an unconfirmed old object is quarantined */
        return Z52_GUI_ERR_QUARANTINED;
    }
    if (m->state != Z52_GUI_ST_UNMOUNTED) {
        return Z52_GUI_ERR_STATE;
    }

    uint32_t gen = next_nonzero_mount_gen(&m->next_gen);

    int16_t rect[4] = { 0, 0, 0x7FFF, 0x7FFF };
    if (initial_bounds && !z52_vg_rect_is_empty(initial_bounds)) {
        rect[0] = initial_bounds->x0;
        rect[1] = initial_bounds->y0;
        rect[2] = initial_bounds->x1;
        rect[3] = initial_bounds->y1;
        m->bounds = *initial_bounds;
    } else {
        m->bounds.x0 = rect[0];
        m->bounds.y0 = rect[1];
        m->bounds.x1 = rect[2];
        m->bounds.y1 = rect[3];
    }

    /* Initialize native GUI object with draw_enabled = 0 so synchronous draw during insert is inert */
    fw_be_gui_obj_init(obj_storage, FW_GUI_OBJ_FXCORE_ID, rect, z52_gui_obj_dispatch_draw);
    z52_gui_obj_cookie_t *ck = obj_cookie(obj_storage);
    ck->magic     = Z52_GUI_COOKIE_MAGIC;
    ck->mount_gen = gen;
    ck->mount     = m;

    m->state           = Z52_GUI_ST_PREPARED;
    m->mount_gen       = gen;
    m->page_id         = page_id;
    m->draw_enabled    = 0u;
    m->in_flight_draw  = 0u;
    m->fault_latched   = 0u;
    m->first_error     = Z52_VG_OK;
    m->window          = window;
    m->container       = container;
    m->native_obj      = obj_storage;
    m->native_obj_size = obj_storage_size;
    m->exposed         = 0u;
    m->was_mounted     = 0u;
    m->consumer        = *consumer;
    m->cops            = cops;
    m->vg_ops          = vg_ops;
    z52_mem_wmb();

    if (out_handle) out_handle->mount_gen = gen;
    return Z52_GUI_OK;
}

int z52_gui_obj_mount(z52_gui_mount_t *m, z52_gui_handle_t handle) {
    if (!handle_matches(m, handle)) return Z52_GUI_ERR_STALE;
    if (m->state != Z52_GUI_ST_PREPARED) return Z52_GUI_ERR_STATE;

    const z52_gui_container_ops_t *ops = active_cops(m);
    if (!ops->add || !ops->contains) return Z52_GUI_ERR_ARG;

    /* Prevent duplicate registration */
    if (ops->contains(ops->ctx, m->container, m->native_obj)) {
        return Z52_GUI_ERR_DUPLICATE;
    }

    /* Keep draw_enabled == 0 during insertion so a synchronous draw inside add() is a safe no-op */
    m->draw_enabled = 0u;
    z52_mem_wmb();

    int add_ok = ops->add(ops->ctx, m->container, m->native_obj);
    int present = ops->contains(ops->ctx, m->container, m->native_obj);
    if (!add_ok || !present) {
        if (present) {
            /* Insertion reported failure yet object is in container -> treat as exposed & revoke */
            m->exposed = 1u;
            m->state   = Z52_GUI_ST_REVOKED;
            return Z52_GUI_ERR_INSERT_FAIL;
        }
        /* Confirmed NOT present -> safe for caller to release obj_block cleanly */
        fw_be_gui_obj_set_draw_cb(m->native_obj, NULL);
        z52_gui_obj_cookie_t *ck = obj_cookie(m->native_obj);
        ck->magic     = 0u;
        ck->mount_gen = 0u;
        ck->mount     = NULL;
        m->state      = Z52_GUI_ST_UNMOUNTED;
        m->mount_gen  = 0u;
        m->window     = NULL;
        m->container  = NULL;
        m->native_obj = NULL;
        m->exposed    = 0u;
        m->was_mounted = 0u;
        return Z52_GUI_ERR_INSERT_FAIL;
    }

    m->state        = Z52_GUI_ST_MOUNTED;
    m->exposed      = 1u;
    m->was_mounted  = 1u;
    m->draw_enabled = 1u;
    m->mount_count++;
    fw_be_gui_obj_mark_dirty(m->native_obj, 1u);
    z52_mem_wmb();
    return Z52_GUI_OK;
}

int z52_gui_obj_notify_batch(z52_gui_mount_t *m, z52_gui_handle_t handle, const z52_vg_rect_t *bounds) {
    if (!handle_matches(m, handle)) return Z52_GUI_ERR_STALE;
    if (m->state != Z52_GUI_ST_MOUNTED) return Z52_GUI_ERR_STATE;
    if (m->fault_latched) return Z52_GUI_ERR_FAULT;

    if (bounds && !z52_vg_rect_is_empty(bounds)) {
        m->bounds = *bounds;
        int16_t rect[4] = { bounds->x0, bounds->y0, bounds->x1, bounds->y1 };
        fw_be_gui_obj_set_rect(m->native_obj, rect);
    }
    m->draw_enabled = 1u;
    fw_be_gui_obj_mark_dirty(m->native_obj, 1u);
    z52_mem_wmb();
    return Z52_GUI_OK;
}

static void restore_container_draw_if_wrapped(z52_gui_mount_t *m, int target_valid) {
    if (!m || !m->saved_container_draw) return;
#if FW_BE_BARE_METAL
    if (target_valid && m->cops == NULL && m->container != NULL) {
        fw_be_gui_obj_set_draw_cb(m->container, (fw_be_gui_draw_fn_t)m->saved_container_draw);
        z52_mem_wmb();
    }
#else
    (void)target_valid;
#endif
    m->saved_container_draw = NULL;
}

void z52_gui_obj_install_container_draw_wrap(
    z52_gui_mount_t *m, z52_gui_handle_t handle, z52_gui_draw_fn_t wrap_fn) {
    if (!handle_matches(m, handle) || m->state != Z52_GUI_ST_MOUNTED || !wrap_fn) {
        return;
    }
#if FW_BE_BARE_METAL
    if (m->cops != NULL || !m->container || m->saved_container_draw != NULL) {
        return;
    }
    z52_gui_draw_fn_t cur = *(const volatile z52_gui_draw_fn_t *)((const uint8_t *)m->container + FW_GUI_OBJ_DRAW_V2_OFF);
    if (cur && cur != wrap_fn) {
        m->saved_container_draw = cur;
        z52_mem_wmb();
        fw_be_gui_obj_set_draw_cb(m->container, (fw_be_gui_draw_fn_t)wrap_fn);
        z52_mem_wmb();
    }
#else
    (void)wrap_fn;
#endif
}

z52_gui_draw_fn_t z52_gui_obj_saved_container_draw(const z52_gui_mount_t *m) {
    if (!m || m->magic != Z52_GUI_MOUNT_MAGIC) return NULL;
    return m->saved_container_draw;
}

int z52_gui_obj_revoke(z52_gui_mount_t *m, z52_gui_handle_t handle) {
    if (!handle_matches(m, handle)) return Z52_GUI_ERR_STALE;
    if (m->state == Z52_GUI_ST_UNMOUNTED) return Z52_GUI_OK;
    if (m->state == Z52_GUI_ST_QUARANTINED) return Z52_GUI_ERR_QUARANTINED;

    /* Non-blocking idempotent revoke: disable draw admission immediately */
    m->draw_enabled = 0u;
    if (m->native_obj) {
        fw_be_gui_obj_mark_dirty(m->native_obj, 0u);
    }
    if (m->state == Z52_GUI_ST_MOUNTED) {
        m->state = Z52_GUI_ST_REVOKED;
    }
    z52_mem_wmb();
    return Z52_GUI_OK;
}

int z52_gui_obj_remove_and_reclaim(z52_gui_mount_t *m, z52_gui_handle_t handle, int target_valid) {
    if (!handle_matches(m, handle)) return Z52_GUI_ERR_STALE;
    if (m->state == Z52_GUI_ST_UNMOUNTED) return Z52_GUI_OK;
    if (m->state == Z52_GUI_ST_QUARANTINED) return Z52_GUI_ERR_QUARANTINED;

    /* Ensure draw admission is closed first */
    m->draw_enabled = 0u;
    if (m->native_obj) {
        fw_be_gui_obj_mark_dirty(m->native_obj, 0u);
    }
    restore_container_draw_if_wrapped(m, target_valid);
    z52_mem_wmb();

    /* Never remove or free while a draw callback is still executing */
    if (m->in_flight_draw != 0u) {
        m->state = Z52_GUI_ST_REVOKED;
        return Z52_GUI_ERR_BUSY;
    }

    const z52_gui_container_ops_t *ops = active_cops(m);
    if (!m->exposed) {
        /* Never inserted into container -> safe direct reclaim without touching container or quarantining */
        if (m->native_obj) {
            fw_be_gui_obj_set_draw_cb(m->native_obj, NULL);
            z52_gui_obj_cookie_t *ck = obj_cookie(m->native_obj);
            ck->magic = 0u;
            ck->mount_gen = 0u;
            ck->mount = NULL;
        }
        m->state           = Z52_GUI_ST_UNMOUNTED;
        m->mount_gen       = 0u;
        m->window          = NULL;
        m->container       = NULL;
        m->native_obj      = NULL;
        m->native_obj_size = 0u;
        m->was_mounted     = 0u;
        return Z52_GUI_OK;
    }

    /* Exposed to container: must confirm removal from container */
    if (target_valid && m->container && m->native_obj && ops->remove && ops->contains) {
        (void)ops->remove(ops->ctx, m->container, m->native_obj);
        if (ops->contains(ops->ctx, m->container, m->native_obj)) {
            /* Removal could NOT be confirmed -> quarantine block permanently (Fenestra invariant) */
            m->state = Z52_GUI_ST_QUARANTINED;
            m->quarantine_count++;
            z52_mem_wmb();
            return Z52_GUI_ERR_QUARANTINED;
        }
        /* Valid target confirmed removed: request native repaint of the vacated graphic region */
        if (ops->mark_dirty) {
            (void)ops->mark_dirty(ops->ctx, m->container);
        }
    } else if (!target_valid) {
        /* Target container is already invalid/torn down -> cannot safely dereference container,
         * and cannot prove native list doesn't still reference the pointer -> quarantine! */
        m->state = Z52_GUI_ST_QUARANTINED;
        m->quarantine_count++;
        z52_mem_wmb();
        return Z52_GUI_ERR_QUARANTINED;
    }

    /* Confirmed removed and zero in-flight draws -> clear callback & cookie, allow block release */
    if (m->native_obj) {
        fw_be_gui_obj_set_draw_cb(m->native_obj, NULL);
        z52_gui_obj_cookie_t *ck = obj_cookie(m->native_obj);
        ck->magic     = 0u;
        ck->mount_gen = 0u;
        ck->mount     = NULL;
    }
    if (m->was_mounted) {
        m->remove_count++;
    }
    m->state           = Z52_GUI_ST_UNMOUNTED;
    m->mount_gen       = 0u;
    m->window          = NULL;
    m->container       = NULL;
    m->native_obj      = NULL;
    m->native_obj_size = 0u;
    m->exposed         = 0u;
    m->was_mounted     = 0u;
    z52_mem_wmb();
    return Z52_GUI_OK;
}

void z52_gui_obj_get_stats(const z52_gui_mount_t *m, z52_gui_stats_t *out) {
    if (!out) return;
    z52_mem_zero(out, sizeof(*out));
    if (!m || m->magic != Z52_GUI_MOUNT_MAGIC) return;
    out->state            = m->state;
    out->mount_gen        = m->mount_gen;
    out->in_flight_draw   = m->in_flight_draw;
    out->fault_latched    = m->fault_latched;
    out->first_error      = m->first_error;
    out->draw_error_count = m->draw_error_count;
    out->draw_count       = m->draw_count;
    out->mount_count      = m->mount_count;
    out->remove_count     = m->remove_count;
    out->quarantine_count = m->quarantine_count;
}
