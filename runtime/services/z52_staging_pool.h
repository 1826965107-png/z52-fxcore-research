#ifndef Z52_STAGING_POOL_H
#define Z52_STAGING_POOL_H

#include <stddef.h>
#include <stdint.h>

#include "z52_memory_map_gen.h"
#include "z52_ram_slots.h"

/*
 * Layer-2 exclusive ownership arbitration for the shared large staging RAM
 * window (Z52_SD_STAGING_VA, 2,048 KiB in cave_secondary patch_ext).
 *
 * Feature-specific non-zero owner IDs (Z52_STAGE_OWNER_<NAME>) are allocated
 * deterministically by BuildPlan from Feature.staging_owners and emitted into
 * gen/z52_ram_slots.h + patch_manifest.json (single source of truth).
 */

#if !defined(Z52_RAM_STAGING_ARB_VA) || !defined(Z52_RAM_STAGING_ARB_SIZE)
#error "z52_staging_pool.h requires a BuildPlan-allocated staging_arb RAM slot"
#endif

#define Z52_STAGE_OWNER_NONE     0u

typedef struct z52_staging_arb {
    uint32_t owner;
    uint32_t acquire_count;
    uint32_t busy_count;
    uint32_t reserved[13];
} z52_staging_arb_t;

_Static_assert(sizeof(z52_staging_arb_t) == 64u, "z52_staging_arb_t must be 64 B");
_Static_assert(sizeof(z52_staging_arb_t) <= Z52_RAM_STAGING_ARB_SIZE,
               "staging_arb slot budget exceeded");

static inline volatile z52_staging_arb_t *z52_staging_arb(void) {
    return (volatile z52_staging_arb_t *)(uintptr_t)Z52_RAM_STAGING_ARB_VA;
}

static inline uint8_t *z52_staging_pool_ptr(void) {
    return (uint8_t *)(uintptr_t)Z52_SD_STAGING_VA;
}

static inline uint32_t z52_staging_pool_size(void) {
    return (uint32_t)Z52_SD_STAGING_SIZE;
}

static inline uint32_t z52_staging_owner_load(void) {
    return __atomic_load_n(&z52_staging_arb()->owner, __ATOMIC_ACQUIRE);
}

static inline int z52_staging_try_acquire(uint32_t owner) {
    if (owner == Z52_STAGE_OWNER_NONE) {
        return 0;
    }
    volatile z52_staging_arb_t *arb = z52_staging_arb();
    uint32_t none = Z52_STAGE_OWNER_NONE;
    if (__atomic_compare_exchange_n(
            &arb->owner, &none, owner, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        __atomic_add_fetch(&arb->acquire_count, 1u, __ATOMIC_RELAXED);
        return 1;
    }
    __atomic_add_fetch(&arb->busy_count, 1u, __ATOMIC_RELAXED);
    return 0;
}

static inline int z52_staging_try_acquire_or_owned(uint32_t owner) {
    if (owner == Z52_STAGE_OWNER_NONE) {
        return 0;
    }
    volatile z52_staging_arb_t *arb = z52_staging_arb();
    if (__atomic_load_n(&arb->owner, __ATOMIC_ACQUIRE) == owner) {
        return 1;
    }
    uint32_t none = Z52_STAGE_OWNER_NONE;
    if (__atomic_compare_exchange_n(
            &arb->owner, &none, owner, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        __atomic_add_fetch(&arb->acquire_count, 1u, __ATOMIC_RELAXED);
        return 1;
    }
    __atomic_add_fetch(&arb->busy_count, 1u, __ATOMIC_RELAXED);
    return 0;
}

static inline void z52_staging_release(uint32_t owner) {
    if (owner == Z52_STAGE_OWNER_NONE) {
        return;
    }
    volatile z52_staging_arb_t *arb = z52_staging_arb();
    uint32_t expected = owner;
    (void)__atomic_compare_exchange_n(
        &arb->owner, &expected, Z52_STAGE_OWNER_NONE,
        0, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED);
}

#endif /* Z52_STAGING_POOL_H */
