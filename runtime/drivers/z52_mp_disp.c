#include "z52_mp_disp.h"
#include "z52_pb_bridge_addrs.h"

#ifdef Z52_MP_DISP_HOST_PURE_ONLY
#  include <stddef.h>
#else
#  include "z52_mem.h"
#  include "z52_ram.h"
#  ifndef Z52_RAM_MP_DISP_VA
#    error "Z52_RAM_MP_DISP_VA must be provided by generated z52_ram_slots.h"
#  endif
#endif

static inline uint16_t mp_disp_rd16(const uint8_t *p) {
    if (((uintptr_t)p & 1u) == 0u) {
        return *(const volatile uint16_t *)(const void *)p;
    }
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static inline void mp_disp_wr16(uint8_t *p, uint16_t v) {
    if (((uintptr_t)p & 1u) == 0u) {
        *(volatile uint16_t *)(void *)p = v;
    } else {
        p[0] = (uint8_t)(v & 0xFFu);
        p[1] = (uint8_t)(v >> 8);
    }
}

int z52_mp_disp_patch_lcd_rect(uint8_t rect[28]) {
    if (!rect) {
        return 0;
    }
    /* Match exact stock 16:9 LCD entry[0] geometry regardless of enable flag
     * (entry[0] may be patched while EVF is temporarily active or mid-switch). */
    uint16_t stride = mp_disp_rd16(rect + FW_MP_DISP_OFF_STRIDE);
    uint16_t buf_h  = mp_disp_rd16(rect + FW_MP_DISP_OFF_BUF_H);
    uint16_t x0     = mp_disp_rd16(rect + FW_MP_DISP_OFF_X0);
    uint16_t y0     = mp_disp_rd16(rect + FW_MP_DISP_OFF_Y0);
    uint16_t x1     = mp_disp_rd16(rect + FW_MP_DISP_OFF_X1);
    uint16_t y1     = mp_disp_rd16(rect + FW_MP_DISP_OFF_Y1);

    if (stride != 1024u || buf_h != 576u ||
        x0 != 0u || y0 != 52u || x1 != 1024u || y1 != 628u) {
        return 0;
    }

    mp_disp_wr16(rect + FW_MP_DISP_OFF_BUF_H, 680u);
    mp_disp_wr16(rect + FW_MP_DISP_OFF_Y0,    0u);
    mp_disp_wr16(rect + FW_MP_DISP_OFF_Y1,    680u);
    return 1;
}

#ifndef Z52_MP_DISP_HOST_PURE_ONLY

#define Z52_MP_DISP_MAGIC 0x4D504453u /* "MPDS" */

typedef struct z52_mp_disp_state {
    uint32_t magic;                            /* +0x00 */
    uint32_t lock;                             /* +0x04 */
    uint64_t owners[Z52_MP_DISP_OWNER_MAX];    /* +0x08 (24 B) */
    uint64_t latched;                          /* +0x20: low32=fid, bit32=is_3_2 */
    uint32_t t1_open_hits;                     /* +0x28 */
    uint32_t t1_sw_hits;                       /* +0x2C */
    uint32_t t2_hits;                          /* +0x30 */
    uint32_t lcd_patches;                      /* +0x34 */
    uint32_t reserved[2];                      /* +0x38 (8 B -> 64 B total) */
} z52_mp_disp_state_t;

_Static_assert(sizeof(z52_mp_disp_state_t) == 64u,
               "z52_mp_disp_state_t size mismatch");
#ifdef Z52_RAM_MP_DISP_SIZE
_Static_assert(sizeof(z52_mp_disp_state_t) <= Z52_RAM_MP_DISP_SIZE,
               "z52_mp_disp_state_t exceeds Z52_RAM_MP_DISP_SIZE");
#endif

#ifdef Z52_MP_DISP_HOST_HOOKS
extern void z52_mp_disp_host_task1_orig(uint32_t flags);
extern void z52_mp_disp_host_task2_orig(uint32_t flags);
extern void z52_mp_disp_host_nctg_lock(void *mtx);
extern void z52_mp_disp_host_nctg_unlock(void *mtx);
#  define MP_DISP_CALL_TASK1_ORIG(fl) z52_mp_disp_host_task1_orig(fl)
#  define MP_DISP_CALL_TASK2_ORIG(fl) z52_mp_disp_host_task2_orig(fl)
#  define MP_DISP_NCTG_LOCK(m)        z52_mp_disp_host_nctg_lock(m)
#  define MP_DISP_NCTG_UNLOCK(m)      z52_mp_disp_host_nctg_unlock(m)
#else
#  define MP_DISP_CALL_TASK1_ORIG(fl) \
      (((void (*)(uint32_t))(uintptr_t)FW_MP_TASK1_CB_ORIG_VA)(fl))
#  define MP_DISP_CALL_TASK2_ORIG(fl) \
      (((void (*)(uint32_t))(uintptr_t)FW_MP_TASK2_CB_ORIG_VA)(fl))
#  define MP_DISP_NCTG_LOCK(m) \
      (((void (*)(void *))(uintptr_t)FW_DCF_MUTEX_LOCK_VA)(m))
#  define MP_DISP_NCTG_UNLOCK(m) \
      (((void (*)(void *))(uintptr_t)FW_DCF_MUTEX_UNLOCK_VA)(m))
#endif

static inline volatile z52_mp_disp_state_t *mp_disp_state(void) {
    return (volatile z52_mp_disp_state_t *)(uintptr_t)Z52_RAM_MP_DISP_VA;
}

static inline void mp_disp_lock(volatile z52_mp_disp_state_t *s) {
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

static inline void mp_disp_unlock(volatile z52_mp_disp_state_t *s) {
    __atomic_store_n(&s->lock, 0u, __ATOMIC_RELEASE);
}

static void mp_disp_init_locked(volatile z52_mp_disp_state_t *s) {
    if (s->magic == Z52_MP_DISP_MAGIC) {
        return;
    }
    for (uint32_t i = 0u; i < Z52_MP_DISP_OWNER_MAX; i++) {
        __atomic_store_n(&s->owners[i], 0ULL, __ATOMIC_RELAXED);
    }
    __atomic_store_n(&s->latched, 0ULL, __ATOMIC_RELAXED);
    s->t1_open_hits = 0u;
    s->t1_sw_hits   = 0u;
    s->t2_hits      = 0u;
    s->lcd_patches  = 0u;
    s->reserved[0]  = 0u;
    s->reserved[1]  = 0u;
    z52_mem_wmb();
    __atomic_store_n(&s->magic, Z52_MP_DISP_MAGIC, __ATOMIC_RELEASE);
}

static inline void mp_disp_try_patch_lcd(volatile z52_mp_disp_state_t *s) {
    if (z52_mem_to_pa(FW_MP_DISP_RECTS_VA, FW_MP_DISP_ENTRY_BYTES) == 0ULL) {
        return;
    }
    if (z52_mp_disp_patch_lcd_rect((uint8_t *)(uintptr_t)FW_MP_DISP_RECTS_VA)) {
        z52_mem_wmb();
        (void)__atomic_add_fetch(&s->lcd_patches, 1u, __ATOMIC_RELAXED);
    }
}

static void z52_mp_disp_task1_dispatch(uint32_t flags) {
    volatile z52_mp_disp_state_t *s = mp_disp_state();
    if (__atomic_load_n(&s->magic, __ATOMIC_ACQUIRE) == Z52_MP_DISP_MAGIC) {
        uint32_t pending = 0u;
        if (z52_mem_to_pa(FW_MP_TASK1_PENDING_VA, 4ULL) != 0ULL) {
            pending = *(const volatile uint32_t *)(uintptr_t)FW_MP_TASK1_PENDING_VA;
        }
        uint32_t mask = flags | pending;

        if ((mask & FW_MP_TASK1_BIT_OPEN) != 0u) {
            (void)__atomic_add_fetch(&s->t1_open_hits, 1u, __ATOMIC_RELAXED);
            uint32_t cur_fid = 0u;
            uint16_t info_w  = 0u;
            uint16_t info_h  = 0u;
            if (z52_mem_to_pa(FW_PB_CUR_FID_VA, 4ULL) != 0ULL) {
                cur_fid = *(const volatile uint32_t *)(uintptr_t)FW_PB_CUR_FID_VA;
            }
            if (z52_mem_to_pa(FW_MP_MOVIE_INFO_VA, FW_MP_MOVIE_INFO_H_OFF + 2ULL) != 0ULL) {
                const volatile uint8_t *mi =
                    (const volatile uint8_t *)(uintptr_t)FW_MP_MOVIE_INFO_VA;
                info_w = *(const volatile uint16_t *)(const volatile void *)(mi + FW_MP_MOVIE_INFO_W_OFF);
                info_h = *(const volatile uint16_t *)(const volatile void *)(mi + FW_MP_MOVIE_INFO_H_OFF);
            }

            uint32_t is_3_2 = 0u;
            if (cur_fid != 0u) {
                for (uint32_t i = 0u; i < Z52_MP_DISP_OWNER_MAX; i++) {
                    z52_mp_disp_query_fn_t fn =
                        (z52_mp_disp_query_fn_t)(uintptr_t)__atomic_load_n(
                            &s->owners[i], __ATOMIC_ACQUIRE);
                    if (fn != (z52_mp_disp_query_fn_t)0 && fn(cur_fid, info_w, info_h) != 0) {
                        is_3_2 = 1u;
                        break;
                    }
                }
            }

            uint64_t packed = (uint64_t)cur_fid | (is_3_2 ? (1ULL << 32) : 0ULL);
            __atomic_store_n(&s->latched, packed, __ATOMIC_RELEASE);

            if (is_3_2) {
                mp_disp_try_patch_lcd(s);
            }
        } else if ((mask & FW_MP_TASK1_BIT_DISP_SW) != 0u) {
            (void)__atomic_add_fetch(&s->t1_sw_hits, 1u, __ATOMIC_RELAXED);
            uint64_t packed = __atomic_load_n(&s->latched, __ATOMIC_ACQUIRE);
            uint32_t l_fid  = (uint32_t)packed;
            uint32_t l_32   = (uint32_t)(packed >> 32);
            if (l_32 != 0u && l_fid != 0u &&
                z52_mem_to_pa(FW_PB_CUR_FID_VA, 4ULL) != 0ULL &&
                *(const volatile uint32_t *)(uintptr_t)FW_PB_CUR_FID_VA == l_fid) {
                mp_disp_try_patch_lcd(s);
            }
        }
    }

    MP_DISP_CALL_TASK1_ORIG(flags);
}

static void z52_mp_disp_task2_dispatch(uint32_t flags) {
    volatile z52_mp_disp_state_t *s = mp_disp_state();
    if (__atomic_load_n(&s->magic, __ATOMIC_ACQUIRE) == Z52_MP_DISP_MAGIC) {
        uint64_t packed = __atomic_load_n(&s->latched, __ATOMIC_ACQUIRE);
        uint32_t l_fid  = (uint32_t)packed;
        uint32_t l_32   = (uint32_t)(packed >> 32);
        if (l_32 != 0u && l_fid != 0u &&
            z52_mem_to_pa(FW_PB_CUR_FID_VA, 4ULL) != 0ULL &&
            *(const volatile uint32_t *)(uintptr_t)FW_PB_CUR_FID_VA == l_fid) {
            (void)__atomic_add_fetch(&s->t2_hits, 1u, __ATOMIC_RELAXED);
            mp_disp_try_patch_lcd(s);
        }
    }

    MP_DISP_CALL_TASK2_ORIG(flags);
}

int z52_mp_disp_set(uint32_t owner, z52_mp_disp_query_fn_t fn) {
    if (owner >= Z52_MP_DISP_OWNER_MAX || fn == (z52_mp_disp_query_fn_t)0) {
        return 0;
    }
    if (z52_mem_to_pa(FW_MP_TASK1_CB_SLOT_VA, 8ULL) == 0ULL ||
        z52_mem_to_pa(FW_MP_TASK2_CB_SLOT_VA, 8ULL) == 0ULL) {
        return 0;
    }

    volatile z52_mp_disp_state_t *s = mp_disp_state();
    uint64_t fn_va = (uint64_t)(uintptr_t)fn;
    uint64_t d1    = (uint64_t)(uintptr_t)&z52_mp_disp_task1_dispatch;
    uint64_t d2    = (uint64_t)(uintptr_t)&z52_mp_disp_task2_dispatch;
    volatile uint64_t *slot1 = (volatile uint64_t *)(uintptr_t)FW_MP_TASK1_CB_SLOT_VA;
    volatile uint64_t *slot2 = (volatile uint64_t *)(uintptr_t)FW_MP_TASK2_CB_SLOT_VA;

    /* Lock-free fast path when this owner & both dispatchers are already live. */
    if (__atomic_load_n(&s->magic, __ATOMIC_ACQUIRE) == Z52_MP_DISP_MAGIC &&
        __atomic_load_n(&s->owners[owner], __ATOMIC_ACQUIRE) == fn_va &&
        __atomic_load_n(slot1, __ATOMIC_ACQUIRE) == d1 &&
        __atomic_load_n(slot2, __ATOMIC_ACQUIRE) == d2) {
        return 1;
    }

    mp_disp_lock(s);
    mp_disp_init_locked(s);

    uint64_t prev_owner = __atomic_load_n(&s->owners[owner], __ATOMIC_RELAXED);
    __atomic_store_n(&s->owners[owner], fn_va, __ATOMIC_RELEASE);
    z52_mem_wmb();

    uint64_t exp1 = FW_MP_TASK1_CB_ORIG_VA;
    int cas1 = __atomic_compare_exchange_n(
        slot1, &exp1, d1, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
    int ok1 = (cas1 || exp1 == d1) ? 1 : 0;

    int ok2 = 0;
    if (ok1) {
        uint64_t exp2 = FW_MP_TASK2_CB_ORIG_VA;
        int cas2 = __atomic_compare_exchange_n(
            slot2, &exp2, d2, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
        ok2 = (cas2 || exp2 == d2) ? 1 : 0;
        if (!ok2 && cas1) {
            /* Roll back Task 1 cleanly if Task 2 slot was foreign/unready. */
            uint64_t rb = d1;
            (void)__atomic_compare_exchange_n(
                slot1, &rb, FW_MP_TASK1_CB_ORIG_VA, 0,
                __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
        }
    }

    if (!ok1 || !ok2) {
        __atomic_store_n(&s->owners[owner], prev_owner, __ATOMIC_RELEASE);
    }

    mp_disp_unlock(s);
    return (ok1 && ok2) ? 1 : 0;
}

void z52_mp_disp_clear(uint32_t owner) {
    if (owner >= Z52_MP_DISP_OWNER_MAX) {
        return;
    }

    volatile z52_mp_disp_state_t *s = mp_disp_state();
    if (__atomic_load_n(&s->magic, __ATOMIC_ACQUIRE) != Z52_MP_DISP_MAGIC) {
        return;
    }

    mp_disp_lock(s);
    if (__atomic_load_n(&s->magic, __ATOMIC_ACQUIRE) == Z52_MP_DISP_MAGIC) {
        __atomic_store_n(&s->owners[owner], 0ULL, __ATOMIC_RELEASE);
        uint32_t any = 0u;
        for (uint32_t i = 0u; i < Z52_MP_DISP_OWNER_MAX; i++) {
            if (__atomic_load_n(&s->owners[i], __ATOMIC_ACQUIRE) != 0ULL) {
                any = 1u;
                break;
            }
        }
        if (!any) {
            __atomic_store_n(&s->latched, 0ULL, __ATOMIC_RELEASE);
            uint8_t mp_act = 1u;
            if (z52_mem_to_pa(FW_PB_MOVIEPLAY_ACTIVE_VA, 1ULL) != 0ULL) {
                mp_act = *(const volatile uint8_t *)(uintptr_t)FW_PB_MOVIEPLAY_ACTIVE_VA;
            }
            /* Respect P-PB-01: never mutate worker callback pointers while MoviePlay is active. */
            if (mp_act == 0u) {
                if (z52_mem_to_pa(FW_MP_TASK1_CB_SLOT_VA, 8ULL) != 0ULL) {
                    uint64_t exp1 = (uint64_t)(uintptr_t)&z52_mp_disp_task1_dispatch;
                    volatile uint64_t *slot1 =
                        (volatile uint64_t *)(uintptr_t)FW_MP_TASK1_CB_SLOT_VA;
                    (void)__atomic_compare_exchange_n(
                        slot1, &exp1, FW_MP_TASK1_CB_ORIG_VA, 0,
                        __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
                }
                if (z52_mem_to_pa(FW_MP_TASK2_CB_SLOT_VA, 8ULL) != 0ULL) {
                    uint64_t exp2 = (uint64_t)(uintptr_t)&z52_mp_disp_task2_dispatch;
                    volatile uint64_t *slot2 =
                        (volatile uint64_t *)(uintptr_t)FW_MP_TASK2_CB_SLOT_VA;
                    (void)__atomic_compare_exchange_n(
                        slot2, &exp2, FW_MP_TASK2_CB_ORIG_VA, 0,
                        __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
                }
            }
        }
    }
    mp_disp_unlock(s);
}

uint32_t z52_mp_disp_active_mask(void) {
    volatile z52_mp_disp_state_t *s = mp_disp_state();
    if (__atomic_load_n(&s->magic, __ATOMIC_ACQUIRE) != Z52_MP_DISP_MAGIC) {
        return 0u;
    }
    uint32_t mask = 0u;
    for (uint32_t i = 0u; i < Z52_MP_DISP_OWNER_MAX; i++) {
        if (__atomic_load_n(&s->owners[i], __ATOMIC_ACQUIRE) != 0ULL) {
            mask |= (1u << i);
        }
    }
    return mask;
}

int z52_mp_disp_read_nctg_snapshot(
    uint32_t cur_fid,
    uint32_t *out_tag101_wh,
    uint16_t *out_proxy_flag,
    uint16_t *out_orig_w,
    uint16_t *out_orig_h,
    uint8_t  *out_proxy_valid) {
    if (cur_fid == 0u) {
        return 0;
    }
    if (z52_mem_to_pa(FW_NCTG_MUTEX_VA, 8ULL) == 0ULL ||
        z52_mem_to_pa(FW_NCTG_CACHE_FID_VA, 4ULL) == 0ULL ||
        z52_mem_to_pa(FW_NCTG_PARSED_VA, FW_NCTG_PROXY_VALID_OFF + 1ULL) == 0ULL) {
        return 0;
    }

    void *mtx = (void *)(uintptr_t)FW_NCTG_MUTEX_VA;
    int hit = 0;

    MP_DISP_NCTG_LOCK(mtx);
    uint32_t cached_fid = *(const volatile uint32_t *)(uintptr_t)FW_NCTG_CACHE_FID_VA;
    if (cached_fid == cur_fid) {
        const volatile uint8_t *base =
            (const volatile uint8_t *)(uintptr_t)FW_NCTG_PARSED_VA;
        if (out_tag101_wh) {
            *out_tag101_wh = *(const volatile uint32_t *)(const volatile void *)(
                base + FW_NCTG_TAG101_WH_OFF);
        }
        if (out_proxy_flag) {
            *out_proxy_flag = *(const volatile uint16_t *)(const volatile void *)(
                base + FW_NCTG_PROXY_FLAG_OFF);
        }
        if (out_orig_w) {
            *out_orig_w = *(const volatile uint16_t *)(const volatile void *)(
                base + FW_NCTG_PROXY_ORIG_W_OFF);
        }
        if (out_orig_h) {
            *out_orig_h = *(const volatile uint16_t *)(const volatile void *)(
                base + FW_NCTG_PROXY_ORIG_H_OFF);
        }
        if (out_proxy_valid) {
            *out_proxy_valid = base[FW_NCTG_PROXY_VALID_OFF];
        }
        hit = 1;
    }
    MP_DISP_NCTG_UNLOCK(mtx);
    return hit;
}

#endif /* !Z52_MP_DISP_HOST_PURE_ONLY */
