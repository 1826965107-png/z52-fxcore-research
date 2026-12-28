#include "z52_w5_dec_cb.h"
#include "z52_mem.h"
#include "z52_pb_bridge_addrs.h"
#include "z52_ram.h"

#ifndef Z52_RAM_W5_DEC_CB_VA
#  error "Z52_RAM_W5_DEC_CB_VA must be provided by generated z52_ram_slots.h"
#endif

#define Z52_W5_DEC_CB_MAGIC 0x57354342u /* "W5CB" */

typedef struct z52_w5_dec_cb_state {
    uint32_t magic;
    uint32_t lock;
    uint64_t owners[Z52_W5_DEC_CB_OWNER_MAX];
} z52_w5_dec_cb_state_t;

_Static_assert(sizeof(z52_w5_dec_cb_state_t) == 24u,
               "z52_w5_dec_cb_state_t size mismatch");
#ifdef Z52_RAM_W5_DEC_CB_SIZE
_Static_assert(sizeof(z52_w5_dec_cb_state_t) <= Z52_RAM_W5_DEC_CB_SIZE,
               "z52_w5_dec_cb_state_t exceeds Z52_RAM_W5_DEC_CB_SIZE");
#endif

static inline volatile z52_w5_dec_cb_state_t *w5cb_state(void) {
    return (volatile z52_w5_dec_cb_state_t *)(uintptr_t)Z52_RAM_W5_DEC_CB_VA;
}

static inline void w5cb_lock(volatile z52_w5_dec_cb_state_t *s) {
    uint32_t spins = 0u;
    while (__atomic_exchange_n(&s->lock, 1u, __ATOMIC_ACQUIRE) != 0u) {
#if defined(__aarch64__)
        __asm__ volatile("yield" ::: "memory");
#endif
        if (++spins >= 100000u) {
            break;
        }
    }
}

static inline void w5cb_unlock(volatile z52_w5_dec_cb_state_t *s) {
    __atomic_store_n(&s->lock, 0u, __ATOMIC_RELEASE);
}

static void w5cb_init_locked(volatile z52_w5_dec_cb_state_t *s) {
    if (s->magic == Z52_W5_DEC_CB_MAGIC) {
        return;
    }
    for (uint32_t i = 0u; i < Z52_W5_DEC_CB_OWNER_MAX; i++) {
        __atomic_store_n(&s->owners[i], 0ULL, __ATOMIC_RELAXED);
    }
    z52_mem_wmb();
    __atomic_store_n(&s->magic, Z52_W5_DEC_CB_MAGIC, __ATOMIC_RELEASE);
}

static void z52_w5_dec_cb_dispatch(uint32_t flags) {
    volatile z52_w5_dec_cb_state_t *s = w5cb_state();
    if (__atomic_load_n(&s->magic, __ATOMIC_ACQUIRE) == Z52_W5_DEC_CB_MAGIC) {
        z52_w5_dec_cb_fn_t fns[Z52_W5_DEC_CB_OWNER_MAX];
        for (uint32_t i = 0u; i < Z52_W5_DEC_CB_OWNER_MAX; i++) {
            fns[i] = (z52_w5_dec_cb_fn_t)(uintptr_t)__atomic_load_n(
                &s->owners[i], __ATOMIC_ACQUIRE);
        }
        for (uint32_t i = 0u; i < Z52_W5_DEC_CB_OWNER_MAX; i++) {
            if (fns[i] != (z52_w5_dec_cb_fn_t)0) {
                fns[i](flags);
            }
        }
    }

    void (*orig)(uint32_t) =
        (void (*)(uint32_t))(uintptr_t)FW_W5_DEC_CB_ORIG_VA;
    orig(flags);
}

int z52_w5_dec_cb_set(uint32_t owner, z52_w5_dec_cb_fn_t fn) {
    if (owner >= Z52_W5_DEC_CB_OWNER_MAX || fn == (z52_w5_dec_cb_fn_t)0) {
        return 0;
    }
    if (z52_mem_to_pa(FW_W5_DEC_CB_SLOT_VA, 8ULL) == 0ULL) {
        return 0;
    }

    volatile z52_w5_dec_cb_state_t *s = w5cb_state();
    w5cb_lock(s);
    w5cb_init_locked(s);

    uint64_t dispatch = (uint64_t)(uintptr_t)&z52_w5_dec_cb_dispatch;
    volatile uint64_t *slot =
        (volatile uint64_t *)(uintptr_t)FW_W5_DEC_CB_SLOT_VA;
    uint64_t expected = FW_W5_DEC_CB_ORIG_VA;
    int ok = 0;

    /* Publish owner callback before exposing dispatcher in FW_W5_DEC_CB_SLOT_VA. */
    __atomic_store_n(&s->owners[owner], (uint64_t)(uintptr_t)fn, __ATOMIC_RELEASE);
    z52_mem_wmb();

    if (__atomic_compare_exchange_n(
            slot, &expected, dispatch, 0,
            __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE) ||
        expected == dispatch) {
        ok = 1;
    } else {
        __atomic_store_n(&s->owners[owner], 0ULL, __ATOMIC_RELEASE);
    }

    w5cb_unlock(s);
    return ok;
}

void z52_w5_dec_cb_clear(uint32_t owner) {
    if (owner >= Z52_W5_DEC_CB_OWNER_MAX) {
        return;
    }

    volatile z52_w5_dec_cb_state_t *s = w5cb_state();
    w5cb_lock(s);
    if (__atomic_load_n(&s->magic, __ATOMIC_ACQUIRE) == Z52_W5_DEC_CB_MAGIC) {
        __atomic_store_n(&s->owners[owner], 0ULL, __ATOMIC_RELEASE);
        uint32_t any = 0u;
        for (uint32_t i = 0u; i < Z52_W5_DEC_CB_OWNER_MAX; i++) {
            if (__atomic_load_n(&s->owners[i], __ATOMIC_ACQUIRE) != 0ULL) {
                any = 1u;
                break;
            }
        }
        if (!any && z52_mem_to_pa(FW_W5_DEC_CB_SLOT_VA, 8ULL) != 0ULL) {
            uint64_t expected = (uint64_t)(uintptr_t)&z52_w5_dec_cb_dispatch;
            volatile uint64_t *slot =
                (volatile uint64_t *)(uintptr_t)FW_W5_DEC_CB_SLOT_VA;
            (void)__atomic_compare_exchange_n(
                slot, &expected, FW_W5_DEC_CB_ORIG_VA, 0,
                __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
        }
    }
    w5cb_unlock(s);
}

uint32_t z52_w5_dec_cb_active_mask(void) {
    volatile z52_w5_dec_cb_state_t *s = w5cb_state();
    if (__atomic_load_n(&s->magic, __ATOMIC_ACQUIRE) != Z52_W5_DEC_CB_MAGIC) {
        return 0u;
    }
    uint32_t mask = 0u;
    for (uint32_t i = 0u; i < Z52_W5_DEC_CB_OWNER_MAX; i++) {
        if (__atomic_load_n(&s->owners[i], __ATOMIC_ACQUIRE) != 0ULL) {
            mask |= (1u << i);
        }
    }
    return mask;
}
