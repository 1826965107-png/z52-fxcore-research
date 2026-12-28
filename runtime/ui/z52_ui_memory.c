#include "z52_ui_memory.h"

/*
 * Dedicated 64 KiB GUI Dynamic Pool Manager implementation (UI v4 Phase 3A-1).
 * Pure-RO (zero writable .data/.bss, zero heap, zero libc).
 */

int z52_ui_mem_is_valid(const z52_ui_mem_t *mem) {
    return (mem != NULL &&
            mem->magic == Z52_UI_MEM_MAGIC &&
            mem->active_depth <= Z52_UI_MEM_MAX_PAGES &&
            mem->published_batch_slot <= Z52_UI_MEM_DRAW_SLOTS);
}

static uint32_t next_nonzero_gen(uint32_t *counter) {
    (*counter)++;
    if (*counter == 0u) {
        *counter = 1u;
    }
    return *counter;
}

int z52_ui_mem_init(
    z52_ui_mem_t *mem,
    void         *pool_base,
    uint32_t      page_arena_size,
    uint32_t      obj_block_size,
    uint32_t      draw_batch_size) {
    if (!mem) {
        return Z52_UI_MEM_ERR_ARG;
    }
    z52_mem_zero(mem, sizeof(*mem));
    mem->published_batch_slot = Z52_UI_MEM_DRAW_SLOTS;
    mem->next_obj_gen         = 1u;
    mem->next_batch_gen       = 1u;

    if (!pool_base) {
        mem->magic         = Z52_UI_MEM_MAGIC;
        mem->pool_attached = 0u;
        return Z52_UI_MEM_OK;
    }

    /* Require 64-byte alignment and non-zero aligned partitions */
    if ((((uintptr_t)pool_base) & (uintptr_t)(Z52_UI_MEM_POOL_ALIGN - 1u)) != 0u) {
        return Z52_UI_MEM_ERR_ARG;
    }
    if (page_arena_size == 0u || obj_block_size == 0u || draw_batch_size == 0u) {
        return Z52_UI_MEM_ERR_ARG;
    }
    if ((page_arena_size & (Z52_UI_MEM_POOL_ALIGN - 1u)) != 0u ||
        (obj_block_size & (Z52_UI_MEM_POOL_ALIGN - 1u)) != 0u ||
        (draw_batch_size & (Z52_UI_MEM_POOL_ALIGN - 1u)) != 0u) {
        return Z52_UI_MEM_ERR_ARG;
    }
    uint32_t obj_per_slot   = obj_block_size / Z52_UI_MEM_OBJ_SLOTS;
    uint32_t batch_per_slot = draw_batch_size / Z52_UI_MEM_DRAW_SLOTS;
    if (obj_per_slot == 0u || (obj_per_slot & (Z52_UI_MEM_POOL_ALIGN - 1u)) != 0u ||
        batch_per_slot == 0u || (batch_per_slot & (Z52_UI_MEM_POOL_ALIGN - 1u)) != 0u) {
        return Z52_UI_MEM_ERR_ARG;
    }
    if (obj_per_slot * Z52_UI_MEM_OBJ_SLOTS != obj_block_size ||
        batch_per_slot * Z52_UI_MEM_DRAW_SLOTS != draw_batch_size) {
        return Z52_UI_MEM_ERR_ARG;
    }
    uint64_t total64 = (uint64_t)page_arena_size + (uint64_t)obj_block_size + (uint64_t)draw_batch_size;
    if (total64 > 0xFFFFFFFFULL) {
        return Z52_UI_MEM_ERR_ARG;
    }

    uint8_t *base = (uint8_t *)pool_base;
    if (z52_arena_init(&mem->page_arena, base, page_arena_size) != Z52_ARENA_OK) {
        return Z52_UI_MEM_ERR_ARG;
    }

    uint8_t *obj_base = base + page_arena_size;
    for (uint32_t i = 0u; i < Z52_UI_MEM_OBJ_SLOTS; i++) {
        mem->obj_slots[i].base  = obj_base + i * obj_per_slot;
        mem->obj_slots[i].size  = obj_per_slot;
        mem->obj_slots[i].state = Z52_UI_OBJ_FREE;
        mem->obj_slots[i].gen   = 0u;
    }

    uint8_t *batch_base = obj_base + obj_block_size;
    for (uint32_t i = 0u; i < Z52_UI_MEM_DRAW_SLOTS; i++) {
        mem->batch_slots[i].base     = batch_base + i * batch_per_slot;
        mem->batch_slots[i].capacity = batch_per_slot;
        mem->batch_slots[i].state    = Z52_UI_BATCH_FREE;
        mem->batch_slots[i].gen      = 0u;
        mem->batch_slots[i].readers  = 0u;
    }

    mem->pool_base     = base;
    mem->pool_size     = (uint32_t)total64;
    mem->pool_attached = 1u;
    mem->magic         = Z52_UI_MEM_MAGIC;
    return Z52_UI_MEM_OK;
}

/* ---- Partition 0: Page-scoped linear arena ---- */

int z52_ui_mem_page_begin(z52_ui_mem_t *mem, uint32_t depth, uint32_t page_gen, uint32_t budget_bytes) {
    if (!z52_ui_mem_is_valid(mem) || page_gen == 0u) {
        return Z52_UI_MEM_ERR_ARG;
    }
    if (depth >= Z52_UI_MEM_MAX_PAGES || depth != mem->active_depth) {
        return Z52_UI_MEM_ERR_DEPTH;
    }
    z52_ui_page_slot_t *slot = &mem->pages[depth];
    z52_mem_zero(slot, sizeof(*slot));

    if (mem->pool_attached) {
        if (budget_bytes > 0u && budget_bytes > z52_arena_remaining(&mem->page_arena)) {
            mem->page_arena.fail_count++;
            return Z52_UI_MEM_ERR_OOM;
        }
        int mrc = z52_arena_mark(&mem->page_arena, &slot->mark);
        if (mrc != Z52_ARENA_OK) {
            return (mrc == Z52_ARENA_ERR_DEPTH) ? Z52_UI_MEM_ERR_DEPTH : Z52_UI_MEM_ERR_STATE;
        }
        slot->used_at_enter = z52_arena_used(&mem->page_arena);
    } else if (budget_bytes > 0u) {
        /* Page explicitly requires pool budget but no pool is attached */
        return Z52_UI_MEM_ERR_OOM;
    }

    slot->page_gen     = page_gen;
    slot->budget_bytes = budget_bytes;
    slot->active       = 1u;
    mem->active_depth  = depth + 1u;
    return Z52_UI_MEM_OK;
}

static z52_ui_page_slot_t *verify_top_page(z52_ui_mem_t *mem, uint32_t depth, uint32_t page_gen) {
    if (!z52_ui_mem_is_valid(mem) || page_gen == 0u) {
        return NULL;
    }
    if (mem->active_depth == 0u || depth + 1u != mem->active_depth) {
        return NULL; /* Reject suspended ancestor or out-of-order access */
    }
    z52_ui_page_slot_t *slot = &mem->pages[depth];
    if (!slot->active || slot->page_gen != page_gen) {
        return NULL;
    }
    return slot;
}

void *z52_ui_mem_page_alloc(z52_ui_mem_t *mem, uint32_t depth, uint32_t page_gen, uint32_t size, uint32_t align) {
    z52_ui_page_slot_t *slot = verify_top_page(mem, depth, page_gen);
    if (!slot) {
        return NULL;
    }
    if (!mem->pool_attached) {
        return NULL;
    }
    if (size == 0u || align == 0u || (align & (align - 1u)) != 0u) {
        mem->page_arena.fail_count++;
        return NULL;
    }
    if (slot->budget_bytes > 0u) {
        uintptr_t cur_addr = (uintptr_t)mem->page_arena.base + (uintptr_t)mem->page_arena.used;
        uint32_t rem = (uint32_t)(cur_addr & (uintptr_t)(align - 1u));
        uint32_t pad = (rem == 0u) ? 0u : (align - rem);
        uint32_t page_used = mem->page_arena.used - slot->used_at_enter;
        if (page_used > slot->budget_bytes ||
            pad > (slot->budget_bytes - page_used) ||
            size > (slot->budget_bytes - page_used - pad)) {
            mem->page_arena.fail_count++;
            return NULL;
        }
    }
    return z52_arena_alloc_zero(&mem->page_arena, size, align);
}

int z52_ui_mem_page_set_instance(
    z52_ui_mem_t *mem, uint32_t depth, uint32_t page_gen, void *instance, uint32_t size) {
    z52_ui_page_slot_t *slot = verify_top_page(mem, depth, page_gen);
    if (!slot) {
        return Z52_UI_MEM_ERR_STALE;
    }
    if (instance != NULL) {
        if (!mem->pool_attached || !z52_arena_contains_live(&mem->page_arena, instance, size)) {
            return Z52_UI_MEM_ERR_ARG;
        }
    } else if (size != 0u) {
        return Z52_UI_MEM_ERR_ARG;
    }
    slot->instance      = instance;
    slot->instance_size = size;
    return Z52_UI_MEM_OK;
}

void *z52_ui_mem_page_get_instance(const z52_ui_mem_t *mem, uint32_t depth, uint32_t page_gen) {
    if (!z52_ui_mem_is_valid(mem) || page_gen == 0u || depth >= mem->active_depth) {
        return NULL;
    }
    const z52_ui_page_slot_t *slot = &mem->pages[depth];
    if (!slot->active || slot->page_gen != page_gen) {
        return NULL;
    }
    return slot->instance;
}

int z52_ui_mem_scratch_mark(z52_ui_mem_t *mem, uint32_t depth, uint32_t page_gen, z52_arena_mark_t *out_mark) {
    if (!out_mark) {
        return Z52_UI_MEM_ERR_ARG;
    }
    z52_ui_page_slot_t *slot = verify_top_page(mem, depth, page_gen);
    if (!slot) {
        z52_mem_zero(out_mark, sizeof(*out_mark));
        return Z52_UI_MEM_ERR_STALE;
    }
    if (!mem->pool_attached) {
        z52_mem_zero(out_mark, sizeof(*out_mark));
        return Z52_UI_MEM_ERR_OOM;
    }
    int rc = z52_arena_mark(&mem->page_arena, out_mark);
    if (rc == Z52_ARENA_OK) return Z52_UI_MEM_OK;
    if (rc == Z52_ARENA_ERR_DEPTH) return Z52_UI_MEM_ERR_DEPTH;
    return Z52_UI_MEM_ERR_STATE;
}

int z52_ui_mem_scratch_rewind(z52_ui_mem_t *mem, uint32_t depth, uint32_t page_gen, z52_arena_mark_t *mark) {
    if (!mark) {
        return Z52_UI_MEM_ERR_ARG;
    }
    z52_ui_page_slot_t *slot = verify_top_page(mem, depth, page_gen);
    if (!slot) {
        return Z52_UI_MEM_ERR_STALE;
    }
    if (!mem->pool_attached) {
        return Z52_UI_MEM_ERR_STATE;
    }
    /* Prevent a scratch rewind from rewinding past this page's own entry mark */
    if (mark->offset < slot->used_at_enter || mark->scope_id == slot->mark.scope_id) {
        return Z52_UI_MEM_ERR_STALE;
    }
    int rc = z52_arena_rewind(&mem->page_arena, mark);
    return (rc == Z52_ARENA_OK) ? Z52_UI_MEM_OK : Z52_UI_MEM_ERR_STALE;
}

int z52_ui_mem_page_end(z52_ui_mem_t *mem, uint32_t depth, uint32_t page_gen) {
    z52_ui_page_slot_t *slot = verify_top_page(mem, depth, page_gen);
    if (!slot) {
        return Z52_UI_MEM_ERR_STALE;
    }
    if (mem->pool_attached) {
        int rc = z52_arena_rewind(&mem->page_arena, &slot->mark);
        if (rc != Z52_ARENA_OK) {
            return Z52_UI_MEM_ERR_STALE;
        }
    }
    z52_mem_zero(slot, sizeof(*slot));
    mem->active_depth = depth;
    return Z52_UI_MEM_OK;
}

int z52_ui_mem_reset_pages(z52_ui_mem_t *mem) {
    if (!z52_ui_mem_is_valid(mem)) {
        return Z52_UI_MEM_ERR_ARG;
    }
    z52_mem_zero(mem->pages, sizeof(mem->pages));
    mem->active_depth = 0u;
    if (mem->pool_attached) {
        (void)z52_arena_reset(&mem->page_arena);
    }
    return Z52_UI_MEM_OK;
}

uint32_t z52_ui_mem_page_used(const z52_ui_mem_t *mem) {
    if (!z52_ui_mem_is_valid(mem) || !mem->pool_attached) {
        return 0u;
    }
    return z52_arena_used(&mem->page_arena);
}

uint32_t z52_ui_mem_page_remaining(const z52_ui_mem_t *mem) {
    if (!z52_ui_mem_is_valid(mem) || !mem->pool_attached) {
        return 0u;
    }
    return z52_arena_remaining(&mem->page_arena);
}

/* ---- Partition 1: Fixed-size native GUI object blocks ---- */

int z52_ui_mem_obj_acquire(
    z52_ui_mem_t *mem, z52_ui_obj_handle_t *out_handle, void **out_ptr, uint32_t *out_size) {
    if (!z52_ui_mem_is_valid(mem) || !out_handle || !out_ptr) {
        return Z52_UI_MEM_ERR_ARG;
    }
    out_handle->slot = 0u;
    out_handle->gen  = 0u;
    *out_ptr         = NULL;
    if (out_size) *out_size = 0u;

    if (!mem->pool_attached) {
        mem->obj_fail_count++;
        return Z52_UI_MEM_ERR_OOM;
    }
    for (uint32_t i = 0u; i < Z52_UI_MEM_OBJ_SLOTS; i++) {
        z52_ui_obj_slot_t *s = &mem->obj_slots[i];
        if (s->state == Z52_UI_OBJ_FREE && s->base != NULL && s->size > 0u) {
            s->state         = Z52_UI_OBJ_ACTIVE;
            s->gen           = next_nonzero_gen(&mem->next_obj_gen);
            z52_mem_zero(s->base, s->size);
            out_handle->slot = i;
            out_handle->gen  = s->gen;
            *out_ptr         = s->base;
            if (out_size) *out_size = s->size;
            return Z52_UI_MEM_OK;
        }
    }
    mem->obj_fail_count++;
    return Z52_UI_MEM_ERR_BUSY;
}

static z52_ui_obj_slot_t *lookup_obj(z52_ui_mem_t *mem, z52_ui_obj_handle_t h) {
    if (!z52_ui_mem_is_valid(mem) || !mem->pool_attached) return NULL;
    if (h.slot >= Z52_UI_MEM_OBJ_SLOTS || h.gen == 0u) return NULL;
    z52_ui_obj_slot_t *s = &mem->obj_slots[h.slot];
    if (s->gen != h.gen) return NULL;
    return s;
}

int z52_ui_mem_obj_retire(z52_ui_mem_t *mem, z52_ui_obj_handle_t handle) {
    z52_ui_obj_slot_t *s = lookup_obj(mem, handle);
    if (!s) return Z52_UI_MEM_ERR_STALE;
    if (s->state != Z52_UI_OBJ_ACTIVE) return Z52_UI_MEM_ERR_STATE;
    s->state = Z52_UI_OBJ_RETIRING;
    return Z52_UI_MEM_OK;
}

int z52_ui_mem_obj_release(z52_ui_mem_t *mem, z52_ui_obj_handle_t handle) {
    z52_ui_obj_slot_t *s = lookup_obj(mem, handle);
    if (!s) return Z52_UI_MEM_ERR_STALE;
    if (s->state != Z52_UI_OBJ_ACTIVE && s->state != Z52_UI_OBJ_RETIRING) {
        return Z52_UI_MEM_ERR_STATE; /* Quarantined blocks cannot be casually released */
    }
    s->state = Z52_UI_OBJ_FREE;
    s->gen   = 0u;
    return Z52_UI_MEM_OK;
}

int z52_ui_mem_obj_quarantine(z52_ui_mem_t *mem, z52_ui_obj_handle_t handle) {
    z52_ui_obj_slot_t *s = lookup_obj(mem, handle);
    if (!s) return Z52_UI_MEM_ERR_STALE;
    if (s->state == Z52_UI_OBJ_FREE) return Z52_UI_MEM_ERR_STATE;
    s->state = Z52_UI_OBJ_QUARANTINED;
    return Z52_UI_MEM_OK;
}

int z52_ui_mem_obj_recover(z52_ui_mem_t *mem, z52_ui_obj_handle_t handle) {
    z52_ui_obj_slot_t *s = lookup_obj(mem, handle);
    if (!s) return Z52_UI_MEM_ERR_STALE;
    if (s->state != Z52_UI_OBJ_QUARANTINED) return Z52_UI_MEM_ERR_STATE;
    s->state = Z52_UI_OBJ_FREE;
    s->gen   = 0u;
    return Z52_UI_MEM_OK;
}

/* ---- Partition 2: Double-buffered vector draw batches ---- */

int z52_ui_mem_batch_begin_write(
    z52_ui_mem_t *mem, z52_ui_batch_handle_t *out_handle, void **out_ptr, uint32_t *out_cap) {
    if (!z52_ui_mem_is_valid(mem) || !out_handle || !out_ptr) {
        return Z52_UI_MEM_ERR_ARG;
    }
    out_handle->slot = 0u;
    out_handle->gen  = 0u;
    *out_ptr         = NULL;
    if (out_cap) *out_cap = 0u;

    if (!mem->pool_attached) {
        return Z52_UI_MEM_ERR_OOM;
    }
    for (uint32_t i = 0u; i < Z52_UI_MEM_DRAW_SLOTS; i++) {
        z52_ui_batch_slot_t *b = &mem->batch_slots[i];
        if (b->state == Z52_UI_BATCH_FREE && b->readers == 0u && b->base != NULL) {
            b->state         = Z52_UI_BATCH_WRITING;
            b->gen           = next_nonzero_gen(&mem->next_batch_gen);
            b->used_bytes    = 0u;
            b->seq           = 0u;
            out_handle->slot = i;
            out_handle->gen  = b->gen;
            *out_ptr         = b->base;
            if (out_cap) *out_cap = b->capacity;
            return Z52_UI_MEM_OK;
        }
    }
    /* All buffers are currently published/in-flight -> coalesce refresh instead of overwriting */
    mem->pending_refresh_merge = 1u;
    mem->batch_coalesce_count++;
    return Z52_UI_MEM_ERR_BUSY;
}

static z52_ui_batch_slot_t *lookup_batch(z52_ui_mem_t *mem, z52_ui_batch_handle_t h) {
    if (!z52_ui_mem_is_valid(mem) || !mem->pool_attached) return NULL;
    if (h.slot >= Z52_UI_MEM_DRAW_SLOTS || h.gen == 0u) return NULL;
    z52_ui_batch_slot_t *b = &mem->batch_slots[h.slot];
    if (b->gen != h.gen) return NULL;
    return b;
}

int z52_ui_mem_batch_publish(
    z52_ui_mem_t *mem, z52_ui_batch_handle_t handle, uint32_t used_bytes, uint32_t seq) {
    z52_ui_batch_slot_t *b = lookup_batch(mem, handle);
    if (!b) return Z52_UI_MEM_ERR_STALE;
    if (b->state != Z52_UI_BATCH_WRITING) return Z52_UI_MEM_ERR_STATE;
    if (used_bytes > b->capacity) {
        /* Reject oversized batch without touching currently published batch */
        (void)z52_ui_mem_batch_discard(mem, handle, used_bytes);
        return Z52_UI_MEM_ERR_OOM;
    }

    /* Retire previous published batch (free immediately if 0 readers) */
    if (mem->published_batch_slot < Z52_UI_MEM_DRAW_SLOTS &&
        mem->published_batch_slot != handle.slot) {
        z52_ui_batch_slot_t *prev = &mem->batch_slots[mem->published_batch_slot];
        if (prev->readers == 0u) {
            prev->state      = Z52_UI_BATCH_FREE;
            prev->gen        = 0u;
            prev->used_bytes = 0u;
            prev->seq        = 0u;
        } else {
            prev->state = Z52_UI_BATCH_RETIRED;
        }
    }

    b->used_bytes             = used_bytes;
    b->seq                    = seq;
    b->state                  = Z52_UI_BATCH_PUBLISHED;
    mem->published_batch_slot = handle.slot;
    mem->pending_refresh_merge = 0u;
    z52_mem_wmb();
    return Z52_UI_MEM_OK;
}

int z52_ui_mem_batch_discard(
    z52_ui_mem_t *mem, z52_ui_batch_handle_t handle, uint32_t needed_bytes) {
    z52_ui_batch_slot_t *b = lookup_batch(mem, handle);
    if (!b) return Z52_UI_MEM_ERR_STALE;
    if (b->state != Z52_UI_BATCH_WRITING) return Z52_UI_MEM_ERR_STATE;
    if (needed_bytes > b->capacity) {
        mem->batch_overflow_count++;
        if (needed_bytes > mem->batch_overflow_max_need) {
            mem->batch_overflow_max_need = needed_bytes;
        }
    }
    b->state      = Z52_UI_BATCH_FREE;
    b->gen        = 0u;
    b->used_bytes = 0u;
    b->seq        = 0u;
    return Z52_UI_MEM_OK;
}

int z52_ui_mem_batch_unpublish(z52_ui_mem_t *mem) {
    if (!z52_ui_mem_is_valid(mem)) return Z52_UI_MEM_ERR_ARG;
    if (mem->published_batch_slot >= Z52_UI_MEM_DRAW_SLOTS) {
        return Z52_UI_MEM_OK;
    }
    z52_ui_batch_slot_t *b = &mem->batch_slots[mem->published_batch_slot];
    mem->published_batch_slot = Z52_UI_MEM_DRAW_SLOTS;
    if (b->readers == 0u) {
        b->state      = Z52_UI_BATCH_FREE;
        b->gen        = 0u;
        b->used_bytes = 0u;
        b->seq        = 0u;
    } else {
        b->state = Z52_UI_BATCH_RETIRED;
    }
    return Z52_UI_MEM_OK;
}

int z52_ui_mem_batch_acquire_read(
    z52_ui_mem_t *mem, z52_ui_batch_handle_t *out_handle,
    const void **out_ptr, uint32_t *out_len, uint32_t *out_seq) {
    if (!z52_ui_mem_is_valid(mem) || !out_handle || !out_ptr) {
        return Z52_UI_MEM_ERR_ARG;
    }
    out_handle->slot = 0u;
    out_handle->gen  = 0u;
    *out_ptr         = NULL;
    if (out_len) *out_len = 0u;
    if (out_seq) *out_seq = 0u;

    if (!mem->pool_attached || mem->published_batch_slot >= Z52_UI_MEM_DRAW_SLOTS) {
        return Z52_UI_MEM_ERR_STATE;
    }
    z52_ui_batch_slot_t *b = &mem->batch_slots[mem->published_batch_slot];
    if (b->state != Z52_UI_BATCH_PUBLISHED || b->gen == 0u) {
        return Z52_UI_MEM_ERR_STATE;
    }
    b->readers++;
    out_handle->slot = mem->published_batch_slot;
    out_handle->gen  = b->gen;
    *out_ptr         = b->base;
    if (out_len) *out_len = b->used_bytes;
    if (out_seq) *out_seq = b->seq;
    return Z52_UI_MEM_OK;
}

int z52_ui_mem_batch_release_read(z52_ui_mem_t *mem, z52_ui_batch_handle_t handle) {
    z52_ui_batch_slot_t *b = lookup_batch(mem, handle);
    if (!b) return Z52_UI_MEM_ERR_STALE;
    if (b->readers == 0u) return Z52_UI_MEM_ERR_STATE;
    b->readers--;
    if (b->readers == 0u && b->state == Z52_UI_BATCH_RETIRED) {
        b->state      = Z52_UI_BATCH_FREE;
        b->gen        = 0u;
        b->used_bytes = 0u;
        b->seq        = 0u;
    }
    return Z52_UI_MEM_OK;
}

void z52_ui_mem_get_stats(const z52_ui_mem_t *mem, z52_ui_mem_stats_t *out) {
    if (!out) return;
    z52_mem_zero(out, sizeof(*out));
    if (!z52_ui_mem_is_valid(mem)) return;

    out->pool_attached     = mem->pool_attached;
    out->active_page_depth = mem->active_depth;
    if (mem->pool_attached) {
        out->page_arena_capacity   = mem->page_arena.capacity;
        out->page_arena_used       = z52_arena_used(&mem->page_arena);
        out->page_arena_peak       = z52_arena_peak(&mem->page_arena);
        out->page_arena_fail_count = z52_arena_fail_count(&mem->page_arena);
    }
    for (uint32_t i = 0u; i < Z52_UI_MEM_OBJ_SLOTS; i++) {
        uint32_t st = mem->obj_slots[i].state;
        if (st == Z52_UI_OBJ_ACTIVE)      out->obj_mounted++;
        else if (st == Z52_UI_OBJ_RETIRING)    out->obj_retiring++;
        else if (st == Z52_UI_OBJ_QUARANTINED) out->obj_quarantined++;
    }
    out->obj_fail_count = mem->obj_fail_count;

    for (uint32_t i = 0u; i < Z52_UI_MEM_DRAW_SLOTS; i++) {
        out->batch_active_readers += mem->batch_slots[i].readers;
    }
    if (mem->published_batch_slot < Z52_UI_MEM_DRAW_SLOTS) {
        out->batch_published_seq = mem->batch_slots[mem->published_batch_slot].seq;
    }
    out->batch_overflow_count    = mem->batch_overflow_count;
    out->batch_overflow_max_need = mem->batch_overflow_max_need;
    out->batch_coalesce_count    = mem->batch_coalesce_count;
}
