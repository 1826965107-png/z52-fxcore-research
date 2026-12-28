/*
 * z52_arena.h — Bounded caller-owned local linear Arena allocator primitive.
 *
 * Pure-RO header-only service primitive (zero .data/.bss, zero global heap,
 * zero libc dependency). Callers reserve a deterministic backing buffer via
 * BuildPlan/RamAllocator and own the z52_arena_t state, concurrency discipline,
 * and reclamation lifecycle.
 *
 * Layer constraints:
 *   - Lives in runtime/services/ (not resident Loader core).
 *   - Must NOT depend on runtime/ui/, features/, or target MMIO/ROM addresses.
 */
#ifndef Z52_ARENA_H
#define Z52_ARENA_H

#include <stddef.h>
#include <stdint.h>

#include "z52_mem.h"

#define Z52_ARENA_MAGIC      0x41524E31u /* "ARN1" */
#define Z52_ARENA_MARK_TAG   0x4D524B00u /* "MRK\0" | depth */
#define Z52_ARENA_MAX_SCOPES 16u         /* >= view_stack_max_depth (8) + nested scratch marks */

enum z52_arena_err {
    Z52_ARENA_OK        =  0,
    Z52_ARENA_ERR_ARG   = -1,
    Z52_ARENA_ERR_OOM   = -2,
    Z52_ARENA_ERR_OWNER = -3,
    Z52_ARENA_ERR_STALE = -4,
    Z52_ARENA_ERR_DEPTH = -5,
};

typedef struct z52_arena {
    uint8_t *base;
    uint32_t capacity;
    uint32_t used;
    uint32_t peak;
    uint32_t scope_depth;
    uint32_t fail_count;
    uint32_t alloc_count;
    uint32_t magic;
    uint32_t _pad;
    uint64_t next_scope;
    uint64_t active_scopes[Z52_ARENA_MAX_SCOPES];
} z52_arena_t;

typedef struct z52_arena_mark {
    uint64_t scope_id;
    const z52_arena_t *owner;
    uint32_t offset;
    uint32_t depth_magic;
} z52_arena_mark_t;

#if UINTPTR_MAX == UINT64_MAX
_Static_assert(sizeof(z52_arena_t) == 176u, "z52_arena_t LP64 layout size");
_Static_assert(sizeof(z52_arena_mark_t) == 24u, "z52_arena_mark_t LP64 layout size");
#else
_Static_assert(sizeof(z52_arena_t) <= 176u, "z52_arena_t ILP32 layout bound");
_Static_assert(sizeof(z52_arena_mark_t) <= 24u, "z52_arena_mark_t ILP32 layout bound");
#endif

static inline int z52_arena_is_valid(const z52_arena_t *arena) {
    return (arena != NULL &&
            arena->magic == Z52_ARENA_MAGIC &&
            arena->base != NULL &&
            arena->capacity > 0u &&
            arena->used <= arena->capacity &&
            arena->scope_depth <= Z52_ARENA_MAX_SCOPES &&
            arena->next_scope != 0ULL);
}

static inline int z52_arena_init(z52_arena_t *arena, void *buf, uint32_t capacity) {
    if (!arena || !buf || capacity == 0u) {
        if (arena) {
            z52_mem_zero(arena, sizeof(*arena));
        }
        return Z52_ARENA_ERR_ARG;
    }
    z52_mem_zero(arena, sizeof(*arena));
    arena->base       = (uint8_t *)buf;
    arena->capacity   = capacity;
    arena->next_scope = 1ULL;
    arena->magic      = Z52_ARENA_MAGIC;
    return Z52_ARENA_OK;
}

static inline void *z52_arena_alloc(z52_arena_t *arena, uint32_t size, uint32_t align) {
    if (!z52_arena_is_valid(arena)) {
        return NULL;
    }
    if (size == 0u || align == 0u || (align & (align - 1u)) != 0u) {
        arena->fail_count++;
        return NULL;
    }
    uintptr_t cur_addr = (uintptr_t)arena->base + (uintptr_t)arena->used;
    uint32_t rem = (uint32_t)(cur_addr & (uintptr_t)(align - 1u));
    uint32_t pad = (rem == 0u) ? 0u : (align - rem);
    uint32_t avail = arena->capacity - arena->used;
    if (pad > avail || size > (avail - pad)) {
        arena->fail_count++;
        return NULL;
    }
    uint32_t start = arena->used + pad;
    uint32_t next  = start + size;
    arena->used = next;
    if (next > arena->peak) {
        arena->peak = next;
    }
    arena->alloc_count++;
    return (void *)(arena->base + start);
}

static inline void *z52_arena_alloc_zero(z52_arena_t *arena, uint32_t size, uint32_t align) {
    void *p = z52_arena_alloc(arena, size, align);
    if (p) {
        z52_mem_zero(p, (size_t)size);
    }
    return p;
}

static inline int z52_arena_mark(z52_arena_t *arena, z52_arena_mark_t *out_mark) {
    if (!out_mark) {
        return Z52_ARENA_ERR_ARG;
    }
    if (!z52_arena_is_valid(arena)) {
        z52_mem_zero(out_mark, sizeof(*out_mark));
        return Z52_ARENA_ERR_STALE;
    }
    if (arena->scope_depth >= Z52_ARENA_MAX_SCOPES || arena->next_scope == UINT64_MAX) {
        z52_mem_zero(out_mark, sizeof(*out_mark));
        arena->fail_count++;
        return Z52_ARENA_ERR_DEPTH;
    }
    uint32_t d = arena->scope_depth;
    uint64_t sid = arena->next_scope++;
    arena->active_scopes[d] = sid;
    arena->scope_depth = d + 1u;
    out_mark->scope_id    = sid;
    out_mark->owner       = arena;
    out_mark->offset      = arena->used;
    out_mark->depth_magic = Z52_ARENA_MARK_TAG | d;
    return Z52_ARENA_OK;
}

static inline int z52_arena_rewind(z52_arena_t *arena, z52_arena_mark_t *mark) {
    if (!z52_arena_is_valid(arena) || !mark) {
        return Z52_ARENA_ERR_ARG;
    }
    if ((mark->depth_magic & 0xFFFFFF00u) != Z52_ARENA_MARK_TAG || mark->scope_id == 0ULL) {
        return Z52_ARENA_ERR_STALE;
    }
    if (mark->owner != arena) {
        return Z52_ARENA_ERR_OWNER;
    }
    uint32_t d = mark->depth_magic & 0xFFu;
    if (d >= arena->scope_depth ||
        arena->active_scopes[d] != mark->scope_id ||
        mark->offset > arena->used) {
        return Z52_ARENA_ERR_STALE;
    }
    arena->used = mark->offset;
    for (uint32_t i = d; i < arena->scope_depth; i++) {
        arena->active_scopes[i] = 0ULL;
    }
    arena->scope_depth = d;
    mark->depth_magic = 0u;
    mark->scope_id = 0ULL;
    return Z52_ARENA_OK;
}

static inline int z52_arena_reset(z52_arena_t *arena) {
    if (!z52_arena_is_valid(arena)) {
        return Z52_ARENA_ERR_ARG;
    }
    arena->used = 0u;
    for (uint32_t i = 0u; i < arena->scope_depth; i++) {
        arena->active_scopes[i] = 0ULL;
    }
    arena->scope_depth = 0u;
    if (arena->next_scope != UINT64_MAX) {
        arena->next_scope++;
    }
    return Z52_ARENA_OK;
}

static inline int z52_arena_reset_zero(z52_arena_t *arena) {
    int rc = z52_arena_reset(arena);
    if (rc == Z52_ARENA_OK) {
        z52_mem_zero(arena->base, (size_t)arena->capacity);
    }
    return rc;
}

static inline uint32_t z52_arena_used(const z52_arena_t *arena) {
    return z52_arena_is_valid(arena) ? arena->used : 0u;
}

static inline uint32_t z52_arena_remaining(const z52_arena_t *arena) {
    return z52_arena_is_valid(arena) ? (arena->capacity - arena->used) : 0u;
}

static inline uint32_t z52_arena_peak(const z52_arena_t *arena) {
    return z52_arena_is_valid(arena) ? arena->peak : 0u;
}

static inline uint32_t z52_arena_fail_count(const z52_arena_t *arena) {
    return z52_arena_is_valid(arena) ? arena->fail_count : 0u;
}

static inline int z52_arena_contains_live(const z52_arena_t *arena, const void *ptr, uint32_t size) {
    if (!z52_arena_is_valid(arena) || !ptr || size == 0u) {
        return 0;
    }
    uintptr_t base = (uintptr_t)arena->base;
    uintptr_t p    = (uintptr_t)ptr;
    if (p < base) {
        return 0;
    }
    uintptr_t off = p - base;
    if (off > (uintptr_t)arena->used) {
        return 0;
    }
    return (uintptr_t)size <= ((uintptr_t)arena->used - off);
}

#endif /* Z52_ARENA_H */
