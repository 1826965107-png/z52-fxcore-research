/*
 * z52_ui_memory.h — Dedicated 64 KiB GUI Dynamic Pool Manager (UI v4 Phase 3A-1).
 *
 * Pure read-only code module (ZERO writable .data/.bss, ZERO heap, ZERO libc).
 * Owns the three strictly isolated partitions carved from the BuildPlan-reserved
 * `ui_pool` slot in `patch_ext`:
 *   1. page_arena  (32 KiB) — depth-indexed linear Arena backed by z52_arena.h
 *   2. obj_block   (16 KiB) — 2 x 8 KiB fixed blocks for native GUI object mounts
 *   3. draw_batch  (16 KiB) — 2 x 8 KiB double-buffered vector primitive batches
 *
 * Layer constraints (00_architecture.md):
 *   - Allowed deps: z52_arena.h, z52_mem.h, generated memory/RAM slot bounds.
 *   - Forbidden: ViewStack navigation, business policy, native GUI object calls,
 *     and cross-partition borrowing.
 *   - UI task exclusive (except read-only batch reader release when synchronized
 *     on MenuApp's single-threaded draw path).
 */
#ifndef Z52_UI_MEMORY_H
#define Z52_UI_MEMORY_H

#include <stddef.h>
#include <stdint.h>

#include "z52_arena.h"
#include "z52_mem.h"

#define Z52_UI_MEM_MAGIC            0x5A35554Du /* "Z5UM" */
#define Z52_UI_MEM_MAX_PAGES        8u
#define Z52_UI_MEM_OBJ_SLOTS        2u
#define Z52_UI_MEM_DRAW_SLOTS       2u
#define Z52_UI_MEM_POOL_ALIGN       64u

/* Status / error codes */
#define Z52_UI_MEM_OK               0
#define Z52_UI_MEM_ERR_ARG          (-1)
#define Z52_UI_MEM_ERR_OOM          (-2)
#define Z52_UI_MEM_ERR_STALE        (-3)
#define Z52_UI_MEM_ERR_DEPTH        (-4)
#define Z52_UI_MEM_ERR_BUSY         (-5)
#define Z52_UI_MEM_ERR_STATE        (-6)

/* Native GUI object block lifecycle states */
#define Z52_UI_OBJ_FREE             0u
#define Z52_UI_OBJ_ACTIVE           1u
#define Z52_UI_OBJ_RETIRING         2u
#define Z52_UI_OBJ_QUARANTINED      3u

/* Double-buffered draw batch states */
#define Z52_UI_BATCH_FREE           0u
#define Z52_UI_BATCH_WRITING        1u
#define Z52_UI_BATCH_PUBLISHED      2u
#define Z52_UI_BATCH_RETIRED        3u

typedef struct z52_ui_obj_handle {
    uint32_t slot;
    uint32_t gen;
} z52_ui_obj_handle_t;

typedef struct z52_ui_batch_handle {
    uint32_t slot;
    uint32_t gen;
} z52_ui_batch_handle_t;

typedef struct z52_ui_page_slot {
    z52_arena_mark_t mark;          /* +0x00 (24 B) */
    uint32_t         page_gen;      /* +0x18 */
    uint32_t         budget_bytes;  /* +0x1C: 0 = up to remaining arena */
    uint32_t         used_at_enter; /* +0x20 */
    uint32_t         active;        /* +0x24 */
    void            *instance;      /* +0x28: optional page-scoped instance pointer */
    uint32_t         instance_size; /* +0x30 */
    uint32_t         _pad;          /* +0x34 */
} z52_ui_page_slot_t;

typedef struct z52_ui_obj_slot {
    uint8_t *base;
    uint32_t size;
    uint32_t state;  /* Z52_UI_OBJ_* */
    uint32_t gen;    /* monotonic generation per acquire */
    uint32_t _pad;
} z52_ui_obj_slot_t;

typedef struct z52_ui_batch_slot {
    uint8_t *base;
    uint32_t capacity;
    uint32_t used_bytes;
    uint32_t state;   /* Z52_UI_BATCH_* */
    uint32_t gen;
    uint32_t seq;     /* content sequence matching text & graphics */
    uint32_t readers; /* active draw-callback reader refcount */
} z52_ui_batch_slot_t;

typedef struct z52_ui_mem_stats {
    uint32_t pool_attached;
    uint32_t page_arena_capacity;
    uint32_t page_arena_used;
    uint32_t page_arena_peak;
    uint32_t page_arena_fail_count;
    uint32_t active_page_depth;
    uint32_t obj_mounted;
    uint32_t obj_retiring;
    uint32_t obj_quarantined;
    uint32_t obj_fail_count;
    uint32_t batch_active_readers;
    uint32_t batch_published_seq;
    uint32_t batch_overflow_count;
    uint32_t batch_overflow_max_need;
    uint32_t batch_coalesce_count;
} z52_ui_mem_stats_t;

typedef struct z52_ui_mem {
    uint32_t magic;
    uint32_t pool_attached;
    uint8_t *pool_base;
    uint32_t pool_size;
    uint32_t active_depth;
    uint32_t next_obj_gen;
    uint32_t next_batch_gen;
    uint32_t obj_fail_count;
    uint32_t batch_overflow_count;
    uint32_t batch_overflow_max_need;
    uint32_t batch_coalesce_count;
    uint32_t published_batch_slot;  /* Z52_UI_MEM_DRAW_SLOTS when none published */
    uint32_t pending_refresh_merge; /* 1 if write failed due to all batches in use */
    z52_arena_t         page_arena;
    z52_ui_page_slot_t  pages[Z52_UI_MEM_MAX_PAGES];
    z52_ui_obj_slot_t   obj_slots[Z52_UI_MEM_OBJ_SLOTS];
    z52_ui_batch_slot_t batch_slots[Z52_UI_MEM_DRAW_SLOTS];
} z52_ui_mem_t;

/* Initialize GUI memory manager over caller-provided 64-byte aligned pool backing.
 * Passing pool_base == NULL attaches a zero-capacity pool (zero-alloc pages still work,
 * while any pool allocation fails cleanly with Z52_UI_MEM_ERR_OOM). */
int z52_ui_mem_init(
    z52_ui_mem_t *mem,
    void         *pool_base,
    uint32_t      page_arena_size,
    uint32_t      obj_block_size,
    uint32_t      draw_batch_size);

int z52_ui_mem_is_valid(const z52_ui_mem_t *mem);

/* ---- Partition 0: Page-scoped linear arena (32 KiB) ---- */

int   z52_ui_mem_page_begin(z52_ui_mem_t *mem, uint32_t depth, uint32_t page_gen, uint32_t budget_bytes);
void *z52_ui_mem_page_alloc(z52_ui_mem_t *mem, uint32_t depth, uint32_t page_gen, uint32_t size, uint32_t align);
int   z52_ui_mem_page_set_instance(
    z52_ui_mem_t *mem, uint32_t depth, uint32_t page_gen, void *instance, uint32_t size);
void *z52_ui_mem_page_get_instance(const z52_ui_mem_t *mem, uint32_t depth, uint32_t page_gen);
int   z52_ui_mem_scratch_mark(z52_ui_mem_t *mem, uint32_t depth, uint32_t page_gen, z52_arena_mark_t *out_mark);
int   z52_ui_mem_scratch_rewind(z52_ui_mem_t *mem, uint32_t depth, uint32_t page_gen, z52_arena_mark_t *mark);
int   z52_ui_mem_page_end(z52_ui_mem_t *mem, uint32_t depth, uint32_t page_gen);

/* Reset ONLY the page_arena partition (safe on forced exit while obj_block / draw_batch still retire). */
int   z52_ui_mem_reset_pages(z52_ui_mem_t *mem);

uint32_t z52_ui_mem_page_used(const z52_ui_mem_t *mem);
uint32_t z52_ui_mem_page_remaining(const z52_ui_mem_t *mem);

/* ---- Partition 1: Fixed-size native GUI object blocks (16 KiB = 2 x 8 KiB) ---- */

int z52_ui_mem_obj_acquire(
    z52_ui_mem_t *mem, z52_ui_obj_handle_t *out_handle, void **out_ptr, uint32_t *out_size);
int z52_ui_mem_obj_retire(z52_ui_mem_t *mem, z52_ui_obj_handle_t handle);
int z52_ui_mem_obj_release(z52_ui_mem_t *mem, z52_ui_obj_handle_t handle);
int z52_ui_mem_obj_quarantine(z52_ui_mem_t *mem, z52_ui_obj_handle_t handle);
int z52_ui_mem_obj_recover(z52_ui_mem_t *mem, z52_ui_obj_handle_t handle);

/* ---- Partition 2: Double-buffered vector draw batches (16 KiB = 2 x 8 KiB) ---- */

int z52_ui_mem_batch_begin_write(
    z52_ui_mem_t *mem, z52_ui_batch_handle_t *out_handle, void **out_ptr, uint32_t *out_cap);
int z52_ui_mem_batch_publish(
    z52_ui_mem_t *mem, z52_ui_batch_handle_t handle, uint32_t used_bytes, uint32_t seq);
int z52_ui_mem_batch_discard(
    z52_ui_mem_t *mem, z52_ui_batch_handle_t handle, uint32_t needed_bytes);
int z52_ui_mem_batch_unpublish(z52_ui_mem_t *mem);
int z52_ui_mem_batch_acquire_read(
    z52_ui_mem_t *mem, z52_ui_batch_handle_t *out_handle,
    const void **out_ptr, uint32_t *out_len, uint32_t *out_seq);
int z52_ui_mem_batch_release_read(z52_ui_mem_t *mem, z52_ui_batch_handle_t handle);

/* Diagnostics & telemetry snapshot (usable by debug tools and host/QEMU tests) */
void z52_ui_mem_get_stats(const z52_ui_mem_t *mem, z52_ui_mem_stats_t *out);

#endif /* Z52_UI_MEMORY_H */
