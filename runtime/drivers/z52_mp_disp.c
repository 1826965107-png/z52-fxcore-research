#include "z52_mp_disp.h"
#include "z52_mem.h"
#include "z52_pb_bridge_addrs.h"
#include "z52_ram.h"

#ifndef Z52_RAM_MP_DISP_VA
#  error "Z52_RAM_MP_DISP_VA must be provided by generated z52_ram_slots.h"
#endif

#include "z52_cam_state.h"
#include "z52_lv_pipe.h"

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

static const uint16_t k_mp_dsq_factor[8] = { 100u, 125u, 130u, 133u, 150u, 160u, 180u, 200u };

static uint32_t mp_dsq_height(uint32_t base_h, uint32_t ratio_idx) {
    if (ratio_idx == 0u || ratio_idx >= 8u) {
        return base_h;
    }
    uint32_t f = k_mp_dsq_factor[ratio_idx];
    return 2u * ((base_h * 50u + f / 2u) / f);
}

static int mp_dsq_lcd_shape_known(uint16_t stride, uint16_t buf_h,
                                  uint16_t x0, uint16_t y0,
                                  uint16_t x1, uint16_t y1) {
    if (stride != 1024u || x0 != 0u || x1 != 1024u) {
        return 0;
    }
    if (buf_h == 576u && y0 == 52u && y1 == 628u) {
        return 1;                       /* stock 16:9 MoviePlay window */
    }
    if (buf_h == 680u && y0 == 0u && y1 == 680u) {
        return 1;                       /* existing 3:2 OpenGate window */
    }
    for (uint32_t base = 0u; base < 2u; base++) {
        uint32_t bh = base ? 680u : 576u;
        uint32_t by = base ? 0u : 52u;
        for (uint32_t r = 1u; r < 8u; r++) {
            uint32_t h = mp_dsq_height(bh, r);
            uint32_t ty = by + (((bh - h) / 2u) & ~1u);
            if (buf_h == (uint16_t)h && y0 == (uint16_t)ty &&
                y1 == (uint16_t)(ty + h)) {
                return 1;               /* one of our reversible outputs */
            }
        }
    }
    return 0;
}

int z52_mp_disp_patch_lcd_rect_ex(
    uint8_t rect[28], uint32_t is_3_2, uint32_t ratio_idx) {
    if (!rect) {
        return 0;
    }
    if (ratio_idx > 7u) {
        return 0;
    }
    uint16_t stride = mp_disp_rd16(rect + FW_MP_DISP_OFF_STRIDE);
    uint16_t buf_h  = mp_disp_rd16(rect + FW_MP_DISP_OFF_BUF_H);
    uint16_t x0     = mp_disp_rd16(rect + FW_MP_DISP_OFF_X0);
    uint16_t y0     = mp_disp_rd16(rect + FW_MP_DISP_OFF_Y0);
    uint16_t x1     = mp_disp_rd16(rect + FW_MP_DISP_OFF_X1);
    uint16_t y1     = mp_disp_rd16(rect + FW_MP_DISP_OFF_Y1);

    if (!mp_dsq_lcd_shape_known(stride, buf_h, x0, y0, x1, y1)) {
        return 0;
    }

    uint32_t base_h = is_3_2 ? 680u : 576u;
    uint32_t base_y = is_3_2 ? 0u : 52u;
    uint32_t out_h = base_h;
    uint32_t out_y = base_y;
    if (ratio_idx != 0u) {
        out_h = mp_dsq_height(base_h, ratio_idx);
        out_y = base_y + (((base_h - out_h) / 2u) & ~1u);
    }
    if (buf_h == (uint16_t)out_h && y0 == (uint16_t)out_y &&
        y1 == (uint16_t)(out_y + out_h)) {
        return 0;
    }
    mp_disp_wr16(rect + FW_MP_DISP_OFF_BUF_H, (uint16_t)out_h);
    mp_disp_wr16(rect + FW_MP_DISP_OFF_Y0,    (uint16_t)out_y);
    mp_disp_wr16(rect + FW_MP_DISP_OFF_Y1,    (uint16_t)(out_y + out_h));
    return 1;
}

int z52_mp_disp_patch_lcd_rect(uint8_t rect[28]) {
    return z52_mp_disp_patch_lcd_rect_ex(rect, 1u, 0u);
}

int z52_mp_disp_patch_pb_cover_rect(
    uint16_t buf_w, uint16_t buf_h,
    uint16_t *dst_x, uint16_t *dst_y,
    uint16_t *dst_w, uint16_t *dst_h) {
    if (!dst_x || !dst_y || !dst_w || !dst_h) {
        return 0;
    }
    /* LCD only (1024x682): leave EVF and HDMI 100% stock. */
    if (buf_w != 1024u || buf_h != 682u) {
        return 0;
    }

    uint16_t x = *dst_x;
    uint16_t y = *dst_y;
    uint16_t w = *dst_w;
    uint16_t h = *dst_h;

    /* Full-screen LCD 16:9 letterbox (0, 52..54, 1024, 574|576) -> (0, 0, 1024, 682).
     * Handles both pre-align (y=52/53, h=576) and post-0x407F7F9C (y=54, h=574). */
    if (x == 0u && w == 1024u && (h == 574u || h == 576u) && y >= 52u && y <= 54u) {
        *dst_x = 0u;
        *dst_y = 0u;
        *dst_w = 1024u;
        *dst_h = 682u;
        return 1;
    }

    /* Overview / Histogram sub-viewport on LCD: expand 16:9 letterbox vertically
     * centered to 3:2, clamped inside [0, buf_h] and even-aligned. */
    if (w >= 160u && w < 1024u && h > 0u &&
        (uint32_t)x + (uint32_t)w <= (uint32_t)buf_w &&
        (uint32_t)y + (uint32_t)h <= (uint32_t)buf_h) {
        int32_t diff = (int32_t)((uint32_t)h * 16u) - (int32_t)((uint32_t)w * 9u);
        if (diff < 0) {
            diff = -diff;
        }
        if (diff > 48) {
            return 0;
        }
        uint32_t new_h = (((uint32_t)w * 2u + 1u) / 3u) & ~1u;
        if (new_h <= (uint32_t)h || new_h > (uint32_t)buf_h) {
            return 0;
        }
        uint32_t delta = new_h - (uint32_t)h;
        uint32_t new_y = ((uint32_t)y >= (delta / 2u)) ? ((uint32_t)y - (delta / 2u)) : 0u;
        if (new_y + new_h > (uint32_t)buf_h) {
            new_y = (uint32_t)buf_h - new_h;
        }
        new_y &= ~1u;
        *dst_y = (uint16_t)new_y;
        *dst_h = (uint16_t)new_h;
        return 1;
    }

    return 0;
}

int z52_mp_disp_patch_pb_cover_rect_ex(
    uint16_t buf_w, uint16_t buf_h,
    uint16_t *dst_x, uint16_t *dst_y,
    uint16_t *dst_w, uint16_t *dst_h,
    uint32_t is_3_2, uint32_t ratio_idx) {
    if (ratio_idx == 0u) {
        return is_3_2 ? z52_mp_disp_patch_pb_cover_rect(
                            buf_w, buf_h, dst_x, dst_y, dst_w, dst_h) : 0;
    }
    if (ratio_idx > 7u || !dst_x || !dst_y || !dst_w || !dst_h) {
        return 0;
    }
    if (buf_w != 1024u || buf_h != 682u) {
        return 0;                       /* LCD only; EVF/HDMI stay stock */
    }
    uint16_t x = *dst_x;
    uint16_t y = *dst_y;
    uint16_t w = *dst_w;
    uint16_t h = *dst_h;
    if (!(x == 0u && w == 1024u && (h == 574u || h == 576u) &&
          y >= 52u && y <= 54u)) {
        return 0;                       /* full-screen video cover only */
    }
    uint32_t base_h = is_3_2 ? 682u : 576u;
    uint32_t out_h = mp_dsq_height(base_h, ratio_idx);
    if (out_h == 0u || out_h >= 682u) {
        return 0;
    }
    uint32_t out_y = ((682u - out_h) / 2u) & ~1u;
    *dst_x = 0u;
    *dst_y = (uint16_t)out_y;
    *dst_w = 1024u;
    *dst_h = (uint16_t)out_h;
    return 1;
}

#define Z52_MP_DISP_MAGIC 0x4D504453u /* "MPDS" */

typedef struct z52_mp_disp_state {
    uint32_t magic;                            /* +0x00 */
    uint32_t lock;                             /* +0x04 */
    uint64_t owners[Z52_MP_DISP_OWNER_MAX];    /* +0x08 (24 B) */
    uint64_t desq_fn;                          /* +0x20 optional ratio callback */
    uint64_t latched;                          /* +0x28: fid + is_3_2 + ratio */
    uint32_t t1_open_hits;                     /* +0x30 */
    uint32_t t1_sw_hits;                       /* +0x34 */
    uint32_t t2_hits;                          /* +0x38 */
    uint32_t lcd_patches;                      /* +0x3C */
    uint32_t desq_lcd_patches;                 /* +0x40 */
    uint32_t desq_pb_patches;                  /* +0x44 */
    uint16_t pb_cover_hits;                    /* +0x48 */
    uint16_t pb_cover_patches;                 /* +0x4A */
    uint16_t pb_cover_lut_grades;              /* +0x4C */
    uint8_t  pb_lut_owner;                     /* +0x4E */
    uint8_t  pad;                              /* +0x4F */
    uint8_t  reserved[0x30];                   /* +0x50..+0x7F */
} z52_mp_disp_state_t;

_Static_assert(sizeof(z52_mp_disp_state_t) == 128u,
               "z52_mp_disp_state_t size mismatch");
#ifdef Z52_RAM_MP_DISP_SIZE
_Static_assert(sizeof(z52_mp_disp_state_t) <= Z52_RAM_MP_DISP_SIZE,
               "z52_mp_disp_state_t exceeds Z52_RAM_MP_DISP_SIZE");
#endif

#ifdef Z52_MP_DISP_HOST_HOOKS
extern void    z52_mp_disp_host_task1_orig(uint32_t flags);
extern void    z52_mp_disp_host_task2_orig(uint32_t flags);
extern void    z52_mp_disp_host_pb_dec_orig(void *msg);
extern void    z52_mp_disp_host_nctg_lock(void *mtx);
extern void    z52_mp_disp_host_nctg_unlock(void *mtx);
extern int32_t z52_mp_disp_host_nctg_load(uint32_t kind, uint32_t ext, uint32_t fid, uint16_t wh[2]);
#  define MP_DISP_CALL_TASK1_ORIG(fl)  z52_mp_disp_host_task1_orig(fl)
#  define MP_DISP_CALL_TASK2_ORIG(fl)  z52_mp_disp_host_task2_orig(fl)
#  define MP_DISP_CALL_PB_DEC_ORIG(m)  z52_mp_disp_host_pb_dec_orig(m)
#  define MP_DISP_NCTG_LOCK(m)         z52_mp_disp_host_nctg_lock(m)
#  define MP_DISP_NCTG_UNLOCK(m)       z52_mp_disp_host_nctg_unlock(m)
#  define MP_DISP_NCTG_LOAD(k,e,f,wh)  z52_mp_disp_host_nctg_load((k), (e), (f), (wh))
#  define MP_DISP_TO_CACHEABLE(a, l)   z52_mem_to_pa((a), (l))
#else
#  define MP_DISP_CALL_TASK1_ORIG(fl) \
      (((void (*)(uint32_t))(uintptr_t)FW_MP_TASK1_CB_ORIG_VA)(fl))
#  define MP_DISP_CALL_TASK2_ORIG(fl) \
      (((void (*)(uint32_t))(uintptr_t)FW_MP_TASK2_CB_ORIG_VA)(fl))
#  define MP_DISP_CALL_PB_DEC_ORIG(m) \
      (((void (*)(void *))(uintptr_t)FW_PB_DEC_CB_ORIG_VA)(m))
#  define MP_DISP_NCTG_LOCK(m) \
      (((void (*)(void *))(uintptr_t)FW_DCF_MUTEX_LOCK_VA)(m))
#  define MP_DISP_NCTG_UNLOCK(m) \
      (((void (*)(void *))(uintptr_t)FW_DCF_MUTEX_UNLOCK_VA)(m))
#  define MP_DISP_NCTG_LOAD(k,e,f,wh) \
      (((int32_t (*)(uint32_t, uint32_t, uint32_t, uint16_t *))(uintptr_t)FW_NCTG_LOAD_PREVIEW_DIMS_VA)((k), (e), (f), (wh)))
#  define MP_DISP_TO_CACHEABLE(a, l)   z52_mem_to_cacheable((a), (l))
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
    __atomic_store_n(&s->desq_fn, 0ULL, __ATOMIC_RELAXED);
    __atomic_store_n(&s->latched, 0ULL, __ATOMIC_RELAXED);
    s->t1_open_hits        = 0u;
    s->t1_sw_hits          = 0u;
    s->t2_hits             = 0u;
    s->lcd_patches         = 0u;
    s->desq_lcd_patches    = 0u;
    s->desq_pb_patches     = 0u;
    s->pb_cover_hits       = 0u;
    s->pb_cover_patches    = 0u;
    s->pb_cover_lut_grades = 0u;
    s->pb_lut_owner        = 0u;
    s->pad                 = 0u;
    for (uint32_t i = 0u; i < (uint32_t)sizeof(s->reserved); i++) {
        s->reserved[i] = 0u;
    }
    z52_mem_wmb();
    __atomic_store_n(&s->magic, Z52_MP_DISP_MAGIC, __ATOMIC_RELEASE);
}

static uint32_t mp_disp_query_owners(
    volatile z52_mp_disp_state_t *s,
    uint32_t cur_fid, uint16_t info_w, uint16_t info_h) {
    if (cur_fid == 0u) {
        return 0u;
    }
    for (uint32_t i = 0u; i < Z52_MP_DISP_OWNER_MAX; i++) {
        z52_mp_disp_query_fn_t fn =
            (z52_mp_disp_query_fn_t)(uintptr_t)__atomic_load_n(
                &s->owners[i], __ATOMIC_ACQUIRE);
        if (fn != (z52_mp_disp_query_fn_t)0 && fn(cur_fid, info_w, info_h) != 0) {
            return 1u;
        }
    }
    return 0u;
}

static inline uint32_t mp_disp_ratio(volatile z52_mp_disp_state_t *s) {
    z52_mp_disp_ratio_fn_t fn = (z52_mp_disp_ratio_fn_t)(uintptr_t)
        __atomic_load_n(&s->desq_fn, __ATOMIC_ACQUIRE);
    if (fn == (z52_mp_disp_ratio_fn_t)0) {
        return 0u;
    }
    uint32_t r = fn();
    return r <= 7u ? r : 0u;
}

static inline void mp_disp_try_patch_lcd(
    volatile z52_mp_disp_state_t *s, uint32_t is_3_2, uint32_t ratio) {
    if (z52_mem_to_pa(FW_MP_DISP_RECTS_VA, FW_MP_DISP_ENTRY_BYTES) == 0ULL) {
        return;
    }
    if (z52_mp_disp_patch_lcd_rect_ex(
            (uint8_t *)(uintptr_t)FW_MP_DISP_RECTS_VA, is_3_2, ratio)) {
        z52_mem_wmb();
        (void)__atomic_add_fetch(&s->lcd_patches, 1u, __ATOMIC_RELAXED);
        if (ratio != 0u) {
            (void)__atomic_add_fetch(&s->desq_lcd_patches, 1u, __ATOMIC_RELAXED);
        }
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

            uint32_t is_3_2 = mp_disp_query_owners(s, cur_fid, info_w, info_h);
            uint32_t ratio = mp_disp_ratio(s);
            uint64_t mode = (is_3_2 ? 1ULL : 0ULL) | ((uint64_t)ratio << 1);
            uint64_t packed = (uint64_t)cur_fid | (mode << 32);
            __atomic_store_n(&s->latched, packed, __ATOMIC_RELEASE);

            if (is_3_2 || ratio != 0u) {
                mp_disp_try_patch_lcd(s, is_3_2, ratio);
            }
        } else if ((mask & FW_MP_TASK1_BIT_DISP_SW) != 0u) {
            (void)__atomic_add_fetch(&s->t1_sw_hits, 1u, __ATOMIC_RELAXED);
            uint64_t packed = __atomic_load_n(&s->latched, __ATOMIC_ACQUIRE);
            uint32_t l_fid  = (uint32_t)packed;
            uint32_t l_mode = (uint32_t)(packed >> 32);
            if (l_mode != 0u && l_fid != 0u &&
                z52_mem_to_pa(FW_PB_CUR_FID_VA, 4ULL) != 0ULL &&
                *(const volatile uint32_t *)(uintptr_t)FW_PB_CUR_FID_VA == l_fid) {
                mp_disp_try_patch_lcd(s, l_mode & 1u, (l_mode >> 1) & 7u);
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
        uint32_t l_mode = (uint32_t)(packed >> 32);
        if (l_mode != 0u && l_fid != 0u &&
            z52_mem_to_pa(FW_PB_CUR_FID_VA, 4ULL) != 0ULL &&
            *(const volatile uint32_t *)(uintptr_t)FW_PB_CUR_FID_VA == l_fid) {
            (void)__atomic_add_fetch(&s->t2_hits, 1u, __ATOMIC_RELAXED);
            mp_disp_try_patch_lcd(s, l_mode & 1u, (l_mode >> 1) & 7u);
        }
    }

    MP_DISP_CALL_TASK2_ORIG(flags);
}

static void mp_disp_grade_pb_cover_post(
    volatile z52_mp_disp_state_t *s,
    volatile uint8_t *req,
    uint32_t cur_fid,
    uint32_t ext) {
    if (__atomic_load_n(&s->pb_lut_owner, __ATOMIC_ACQUIRE) == 0u) {
        return;
    }
    if (!z52_cam_is_video_mode() ||
        z52_lv_pipe_fc_active() ||
        z52_lv_pipe_pb_lut_inhibited()) {
        return;
    }
    uint64_t log_va = z52_core_ram()->lv.log_lut_va;
    if (log_va == 0ULL || (log_va & 3ULL) != 0ULL) {
        return;
    }
    const z52_video_3dlut_t *v3d = (const z52_video_3dlut_t *)(uintptr_t)log_va;
    if (v3d->magic != Z52_V3D_MAGIC || v3d->grid != Z52_V3D_GRID) {
        return;
    }

    /* Confirm decode succeeded into 8-bit NV12 for this exact file_id. */
    if (*(const volatile uint32_t *)(const volatile void *)(req + FW_PB_DEC_REQ_FID_OFF) != cur_fid ||
        *(const volatile uint8_t  *)(const volatile void *)(req + FW_PB_DEC_REQ_ERR_OFF) != 0u ||
        *(const volatile uint32_t *)(const volatile void *)(req + FW_PB_DEC_REQ_PIXFMT_OFF) != 0u) {
        return;
    }

    /* Verify Log clip via NCTG (N-Log / S-Log3 / Log3G10); populate cache once on miss. */
    z52_mp_disp_nctg_t nctg;
    int have_nctg = z52_mp_disp_read_nctg_snapshot(cur_fid, &nctg);
    if (!have_nctg) {
        uint16_t tmp_wh[2] = { 0u, 0u };
        if (MP_DISP_NCTG_LOAD(FW_NCTG_LOAD_KIND_NCTH, ext, cur_fid, tmp_wh) != 0) {
            have_nctg = z52_mp_disp_read_nctg_snapshot(cur_fid, &nctg);
        }
    }
    if (!have_nctg || nctg.is_log == 0u) {
        return;
    }

    uint64_t y_buf  = *(const volatile uint64_t *)(const volatile void *)(req + FW_PB_DEC_REQ_YBUF_OFF);
    uint64_t uv_buf = *(const volatile uint64_t *)(const volatile void *)(req + FW_PB_DEC_REQ_UVBUF_OFF);
    uint16_t buf_w  = *(const volatile uint16_t *)(const volatile void *)(req + FW_PB_DEC_REQ_BUFW_OFF);
    uint16_t buf_h  = *(const volatile uint16_t *)(const volatile void *)(req + FW_PB_DEC_REQ_BUFH_OFF);
    uint16_t dst_x  = *(const volatile uint16_t *)(const volatile void *)(req + FW_PB_DEC_REQ_DSTX_OFF);
    uint16_t dst_y  = *(const volatile uint16_t *)(const volatile void *)(req + FW_PB_DEC_REQ_DSTY_OFF);
    uint16_t dst_w  = *(const volatile uint16_t *)(const volatile void *)(req + FW_PB_DEC_REQ_DSTW_OFF);
    uint16_t dst_h  = *(const volatile uint16_t *)(const volatile void *)(req + FW_PB_DEC_REQ_DSTH_OFF);

    uint32_t stride = ((uint32_t)buf_w + 63u) & ~63u;
    if (buf_w < 32u || buf_h < 32u || stride > 2048u ||
        uv_buf != y_buf + (uint64_t)stride * (uint64_t)buf_h) {
        return;
    }

    /* Even-align interior destination rect so black letterbox bars are never touched. */
    uint32_t rx = ((uint32_t)dst_x + 1u) & ~1u;
    uint32_t ry = ((uint32_t)dst_y + 1u) & ~1u;
    uint32_t x1 = ((uint32_t)dst_x + (uint32_t)dst_w) & ~1u;
    uint32_t y1 = ((uint32_t)dst_y + (uint32_t)dst_h) & ~1u;
    if (x1 > (uint32_t)buf_w || y1 > (uint32_t)buf_h || x1 <= rx || y1 <= ry) {
        return;
    }
    uint32_t rw = x1 - rx;
    uint32_t rh = y1 - ry;
    if (rw < 32u || rh < 32u) {
        return;
    }

    uint64_t y_row_addr  = y_buf + (uint64_t)ry * (uint64_t)stride;
    uint64_t uv_row_addr = uv_buf + (uint64_t)(ry >> 1) * (uint64_t)stride;
    uint64_t y_bytes     = (uint64_t)rh * (uint64_t)stride;
    uint64_t uv_bytes    = (uint64_t)(rh >> 1) * (uint64_t)stride;
    if (y_row_addr < y_buf || uv_row_addr < uv_buf) {
        return;
    }
    uint64_t y_va  = MP_DISP_TO_CACHEABLE(y_row_addr, y_bytes);
    uint64_t uv_va = MP_DISP_TO_CACHEABLE(uv_row_addr, uv_bytes);
    if (!y_va || !uv_va) {
        return;
    }

    z52_lv_pipe_apply_video_3dlut(
        (uint8_t *)(uintptr_t)y_va + rx,
        (uint8_t *)(uintptr_t)uv_va + rx,
        rw, rh, stride, stride, 1, v3d);
    (void)__atomic_add_fetch(&s->pb_cover_lut_grades, 1u, __ATOMIC_RELAXED);
}

static void z52_mp_disp_pb_dec_dispatch(void *msg) {
    volatile z52_mp_disp_state_t *s = mp_disp_state();
    int      post_lut_ok = 0;
    volatile uint8_t *post_req = (volatile uint8_t *)0;
    uint32_t post_fid = 0u;
    uint32_t post_ext = 0u;

    if (msg != (void *)0 &&
        __atomic_load_n(&s->magic, __ATOMIC_ACQUIRE) == Z52_MP_DISP_MAGIC &&
        z52_mem_to_pa((uintptr_t)msg, FW_PB_DEC_MSG_REQ_OFF + 8ULL) != 0ULL) {
        const volatile uint8_t *m = (const volatile uint8_t *)msg;
        uint32_t msg_id = *(const volatile uint32_t *)(const volatile void *)(m + FW_PB_DEC_MSG_ID_OFF);
        if (msg_id == FW_PB_DEC_MSG_RENDER || msg_id == FW_PB_DEC_MSG_RENDER_ALT) {
            uint64_t req_va = *(const volatile uint64_t *)(const volatile void *)(m + FW_PB_DEC_MSG_REQ_OFF);
            if ((req_va & 7ULL) == 0ULL &&
                z52_mem_to_pa((uintptr_t)req_va, FW_PB_DEC_REQ_IMGINFO_OFF + 8ULL) != 0ULL) {
                volatile uint8_t *req = (volatile uint8_t *)(uintptr_t)req_va;
                uint32_t req_mode = *(const volatile uint32_t *)(const volatile void *)(req + FW_PB_DEC_REQ_MODE_OFF);
                uint32_t cur_fid  = *(const volatile uint32_t *)(const volatile void *)(req + FW_PB_DEC_REQ_FID_OFF);
                uint32_t req_ext  = *(const volatile uint32_t *)(const volatile void *)(req + FW_PB_DEC_REQ_EXT_OFF);
                uint32_t ext      = cur_fid & 0xFu;

                if ((msg_id == FW_PB_DEC_MSG_RENDER || req_mode != 2u) &&
                    cur_fid != 0u &&
                    req_ext == ext &&
                    (ext == FW_DCF_EXT_MOV || ext == FW_DCF_EXT_NEV || ext == FW_DCF_EXT_MP4)) {
                    post_lut_ok = 1;
                    post_req    = req;
                    post_fid    = cur_fid;
                    post_ext    = ext;

                    uint16_t buf_w   = *(const volatile uint16_t *)(const volatile void *)(req + FW_PB_DEC_REQ_BUFW_OFF);
                    uint16_t buf_h   = *(const volatile uint16_t *)(const volatile void *)(req + FW_PB_DEC_REQ_BUFH_OFF);
                    uint64_t info_va = *(const volatile uint64_t *)(const volatile void *)(req + FW_PB_DEC_REQ_IMGINFO_OFF);

                    if (buf_w == 1024u && buf_h == 682u &&
                        (info_va & 3ULL) == 0ULL &&
                        z52_mem_to_pa((uintptr_t)info_va, FW_PB_IMGINFO_PREVH_OFF + 2ULL) != 0ULL) {
                        const volatile uint8_t *ii = (const volatile uint8_t *)(uintptr_t)info_va;
                        uint16_t prev_w = *(const volatile uint16_t *)(const volatile void *)(ii + FW_PB_IMGINFO_PREVW_OFF);
                        uint16_t prev_h = *(const volatile uint16_t *)(const volatile void *)(ii + FW_PB_IMGINFO_PREVH_OFF);
                        /* Accept both NCM2 (1920x1080) and NCM1 (640x360) 16:9 anamorphic previews. */
                        if ((prev_w == 1920u && prev_h == 1080u) ||
                            (prev_w == 640u  && prev_h == 360u)) {
                            uint16_t orig_x = *(const volatile uint16_t *)(const volatile void *)(req + FW_PB_DEC_REQ_DSTX_OFF);
                            uint16_t orig_y = *(const volatile uint16_t *)(const volatile void *)(req + FW_PB_DEC_REQ_DSTY_OFF);
                            uint16_t orig_w = *(const volatile uint16_t *)(const volatile void *)(req + FW_PB_DEC_REQ_DSTW_OFF);
                            uint16_t orig_h = *(const volatile uint16_t *)(const volatile void *)(req + FW_PB_DEC_REQ_DSTH_OFF);
                            uint16_t cand_x = orig_x, cand_y = orig_y;
                            uint16_t cand_w = orig_w, cand_h = orig_h;
                            /* Dry-run rect check first so already-3:2/zoomed/non-16:9 rects do zero NCTG work. */
                            if (z52_mp_disp_patch_pb_cover_rect(buf_w, buf_h, &cand_x, &cand_y, &cand_w, &cand_h)) {
                                (void)__atomic_add_fetch(&s->pb_cover_hits, 1u, __ATOMIC_RELAXED);
                                uint16_t info_w = *(const volatile uint16_t *)(const volatile void *)(ii + FW_PB_IMGINFO_ORIGW_OFF);
                                uint16_t info_h = *(const volatile uint16_t *)(const volatile void *)(ii + FW_PB_IMGINFO_ORIGH_OFF);

                                uint32_t is_3_2 = mp_disp_query_owners(s, cur_fid, info_w, info_h);
                                uint32_t ratio = mp_disp_ratio(s);
                                if (!is_3_2 &&
                                    z52_mem_to_pa(FW_NCTG_CACHE_FID_VA, 4ULL) != 0ULL &&
                                    *(const volatile uint32_t *)(uintptr_t)FW_NCTG_CACHE_FID_VA != cur_fid) {
                                    /* Fast-browse NCTG cache miss: populate via stock mutex-safe NCTH loader once. */
                                    uint16_t tmp_wh[2] = { 0u, 0u };
                                    if (MP_DISP_NCTG_LOAD(FW_NCTG_LOAD_KIND_NCTH, ext, cur_fid, tmp_wh) != 0) {
                                        is_3_2 = mp_disp_query_owners(s, cur_fid, info_w, info_h);
                                    }
                                }

                                if (is_3_2 || ratio != 0u) {
                                    uint16_t out_x = orig_x, out_y = orig_y;
                                    uint16_t out_w = orig_w, out_h = orig_h;
                                    int patched = 0;
                                    if (ratio != 0u) {
                                        patched = z52_mp_disp_patch_pb_cover_rect_ex(
                                            buf_w, buf_h, &out_x, &out_y, &out_w, &out_h,
                                            is_3_2, ratio);
                                    } else if (is_3_2) {
                                        patched = z52_mp_disp_patch_pb_cover_rect(
                                            buf_w, buf_h, &out_x, &out_y, &out_w, &out_h);
                                    }
                                    if (!patched) {
                                        goto pb_rect_done;
                                    }
                                    *(volatile uint16_t *)(volatile void *)(req + FW_PB_DEC_REQ_DSTX_OFF) = out_x;
                                    *(volatile uint16_t *)(volatile void *)(req + FW_PB_DEC_REQ_DSTY_OFF) = out_y;
                                    *(volatile uint16_t *)(volatile void *)(req + FW_PB_DEC_REQ_DSTW_OFF) = out_w;
                                    *(volatile uint16_t *)(volatile void *)(req + FW_PB_DEC_REQ_DSTH_OFF) = out_h;
                                    z52_mem_wmb();
                                    (void)__atomic_add_fetch(&s->pb_cover_patches, 1u, __ATOMIC_RELAXED);
                                    if (ratio != 0u) {
                                        (void)__atomic_add_fetch(&s->desq_pb_patches, 1u, __ATOMIC_RELAXED);
                                    }
                                }
                            }
                        }
                    }
                }
            }
        }
    }
pb_rect_done:

    MP_DISP_CALL_PB_DEC_ORIG(msg);

    if (post_lut_ok) {
        mp_disp_grade_pb_cover_post(s, post_req, post_fid, post_ext);
    }
}

int z52_mp_disp_set(uint32_t owner, z52_mp_disp_query_fn_t fn) {
    if (owner >= Z52_MP_DISP_OWNER_MAX || fn == (z52_mp_disp_query_fn_t)0) {
        return 0;
    }
    if (z52_mem_to_pa(FW_MP_TASK1_CB_SLOT_VA, 8ULL) == 0ULL ||
        z52_mem_to_pa(FW_MP_TASK2_CB_SLOT_VA, 8ULL) == 0ULL ||
        z52_mem_to_pa(FW_PB_DEC_CB_SLOT_VA,   8ULL) == 0ULL) {
        return 0;
    }

    volatile z52_mp_disp_state_t *s = mp_disp_state();
    uint64_t fn_va = (uint64_t)(uintptr_t)fn;
    uint64_t d1    = (uint64_t)(uintptr_t)&z52_mp_disp_task1_dispatch;
    uint64_t d2    = (uint64_t)(uintptr_t)&z52_mp_disp_task2_dispatch;
    uint64_t d3    = (uint64_t)(uintptr_t)&z52_mp_disp_pb_dec_dispatch;
    volatile uint64_t *slot1 = (volatile uint64_t *)(uintptr_t)FW_MP_TASK1_CB_SLOT_VA;
    volatile uint64_t *slot2 = (volatile uint64_t *)(uintptr_t)FW_MP_TASK2_CB_SLOT_VA;
    volatile uint64_t *slot3 = (volatile uint64_t *)(uintptr_t)FW_PB_DEC_CB_SLOT_VA;

    /* Lock-free fast path when this owner & all three dispatchers are already live. */
    if (__atomic_load_n(&s->magic, __ATOMIC_ACQUIRE) == Z52_MP_DISP_MAGIC &&
        __atomic_load_n(&s->owners[owner], __ATOMIC_ACQUIRE) == fn_va &&
        __atomic_load_n(slot1, __ATOMIC_ACQUIRE) == d1 &&
        __atomic_load_n(slot2, __ATOMIC_ACQUIRE) == d2 &&
        __atomic_load_n(slot3, __ATOMIC_ACQUIRE) == d3) {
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

    int cas2 = 0, ok2 = 0;
    if (ok1) {
        uint64_t exp2 = FW_MP_TASK2_CB_ORIG_VA;
        cas2 = __atomic_compare_exchange_n(
            slot2, &exp2, d2, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
        ok2 = (cas2 || exp2 == d2) ? 1 : 0;
    }

    int ok3 = 0;
    if (ok1 && ok2) {
        uint64_t exp3 = FW_PB_DEC_CB_ORIG_VA;
        int cas3 = __atomic_compare_exchange_n(
            slot3, &exp3, d3, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
        ok3 = (cas3 || exp3 == d3) ? 1 : 0;
    }

    if (!(ok1 && ok2 && ok3)) {
        if (cas2) {
            uint64_t rb2 = d2;
            (void)__atomic_compare_exchange_n(
                slot2, &rb2, FW_MP_TASK2_CB_ORIG_VA, 0,
                __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
        }
        if (cas1) {
            uint64_t rb1 = d1;
            (void)__atomic_compare_exchange_n(
                slot1, &rb1, FW_MP_TASK1_CB_ORIG_VA, 0,
                __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
        }
        __atomic_store_n(&s->owners[owner], prev_owner, __ATOMIC_RELEASE);
    }

    mp_disp_unlock(s);
    return (ok1 && ok2 && ok3) ? 1 : 0;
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
        if (!any && __atomic_load_n(&s->desq_fn, __ATOMIC_ACQUIRE) == 0ULL) {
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
                if (__atomic_load_n(&s->pb_lut_owner, __ATOMIC_ACQUIRE) == 0u &&
                    z52_mem_to_pa(FW_PB_DEC_CB_SLOT_VA, 8ULL) != 0ULL) {
                    uint64_t exp3 = (uint64_t)(uintptr_t)&z52_mp_disp_pb_dec_dispatch;
                    volatile uint64_t *slot3 =
                        (volatile uint64_t *)(uintptr_t)FW_PB_DEC_CB_SLOT_VA;
                    (void)__atomic_compare_exchange_n(
                        slot3, &exp3, FW_PB_DEC_CB_ORIG_VA, 0,
                        __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
                }
            }
        }
    }
    mp_disp_unlock(s);
}

int z52_mp_disp_set_desqueeze(z52_mp_disp_ratio_fn_t fn) {
    if (fn == (z52_mp_disp_ratio_fn_t)0) {
        return 0;
    }
    if (z52_mem_to_pa(FW_MP_TASK1_CB_SLOT_VA, 8ULL) == 0ULL ||
        z52_mem_to_pa(FW_MP_TASK2_CB_SLOT_VA, 8ULL) == 0ULL ||
        z52_mem_to_pa(FW_PB_DEC_CB_SLOT_VA,   8ULL) == 0ULL) {
        return 0;
    }

    volatile z52_mp_disp_state_t *s = mp_disp_state();
    uint64_t fn_va = (uint64_t)(uintptr_t)fn;
    uint64_t d1    = (uint64_t)(uintptr_t)&z52_mp_disp_task1_dispatch;
    uint64_t d2    = (uint64_t)(uintptr_t)&z52_mp_disp_task2_dispatch;
    uint64_t d3    = (uint64_t)(uintptr_t)&z52_mp_disp_pb_dec_dispatch;
    volatile uint64_t *slot1 = (volatile uint64_t *)(uintptr_t)FW_MP_TASK1_CB_SLOT_VA;
    volatile uint64_t *slot2 = (volatile uint64_t *)(uintptr_t)FW_MP_TASK2_CB_SLOT_VA;
    volatile uint64_t *slot3 = (volatile uint64_t *)(uintptr_t)FW_PB_DEC_CB_SLOT_VA;

    if (__atomic_load_n(&s->magic, __ATOMIC_ACQUIRE) == Z52_MP_DISP_MAGIC &&
        __atomic_load_n(&s->desq_fn, __ATOMIC_ACQUIRE) == fn_va &&
        __atomic_load_n(slot1, __ATOMIC_ACQUIRE) == d1 &&
        __atomic_load_n(slot2, __ATOMIC_ACQUIRE) == d2 &&
        __atomic_load_n(slot3, __ATOMIC_ACQUIRE) == d3) {
        return 1;
    }

    mp_disp_lock(s);
    mp_disp_init_locked(s);
    uint64_t prev_fn = __atomic_load_n(&s->desq_fn, __ATOMIC_RELAXED);
    __atomic_store_n(&s->desq_fn, fn_va, __ATOMIC_RELEASE);
    z52_mem_wmb();

    uint64_t exp1 = FW_MP_TASK1_CB_ORIG_VA;
    int cas1 = __atomic_compare_exchange_n(
        slot1, &exp1, d1, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
    int ok1 = (cas1 || exp1 == d1) ? 1 : 0;

    int cas2 = 0, ok2 = 0;
    if (ok1) {
        uint64_t exp2 = FW_MP_TASK2_CB_ORIG_VA;
        cas2 = __atomic_compare_exchange_n(
            slot2, &exp2, d2, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
        ok2 = (cas2 || exp2 == d2) ? 1 : 0;
    }

    int cas3 = 0, ok3 = 0;
    if (ok1 && ok2) {
        uint64_t exp3 = FW_PB_DEC_CB_ORIG_VA;
        cas3 = __atomic_compare_exchange_n(
            slot3, &exp3, d3, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
        ok3 = (cas3 || exp3 == d3) ? 1 : 0;
    }

    if (!(ok1 && ok2 && ok3)) {
        if (cas2) {
            uint64_t rb2 = d2;
            (void)__atomic_compare_exchange_n(
                slot2, &rb2, FW_MP_TASK2_CB_ORIG_VA, 0,
                __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
        }
        if (cas1) {
            uint64_t rb1 = d1;
            (void)__atomic_compare_exchange_n(
                slot1, &rb1, FW_MP_TASK1_CB_ORIG_VA, 0,
                __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
        }
        __atomic_store_n(&s->desq_fn, prev_fn, __ATOMIC_RELEASE);
    }

    mp_disp_unlock(s);
    return (ok1 && ok2 && ok3) ? 1 : 0;
}

void z52_mp_disp_clear_desqueeze(void) {
    volatile z52_mp_disp_state_t *s = mp_disp_state();
    if (__atomic_load_n(&s->magic, __ATOMIC_ACQUIRE) != Z52_MP_DISP_MAGIC) {
        return;
    }
    mp_disp_lock(s);
    if (__atomic_load_n(&s->magic, __ATOMIC_ACQUIRE) == Z52_MP_DISP_MAGIC) {
        __atomic_store_n(&s->desq_fn, 0ULL, __ATOMIC_RELEASE);
        uint64_t old = __atomic_load_n(&s->latched, __ATOMIC_ACQUIRE);
        __atomic_store_n(&s->latched, old & ~(7ULL << 33), __ATOMIC_RELEASE);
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
            if (mp_act == 0u) {
                if (z52_mem_to_pa(FW_MP_TASK1_CB_SLOT_VA, 8ULL) != 0ULL) {
                    uint64_t exp1 = (uint64_t)(uintptr_t)&z52_mp_disp_task1_dispatch;
                    volatile uint64_t *slot1 = (volatile uint64_t *)(uintptr_t)FW_MP_TASK1_CB_SLOT_VA;
                    (void)__atomic_compare_exchange_n(
                        slot1, &exp1, FW_MP_TASK1_CB_ORIG_VA, 0,
                        __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
                }
                if (z52_mem_to_pa(FW_MP_TASK2_CB_SLOT_VA, 8ULL) != 0ULL) {
                    uint64_t exp2 = (uint64_t)(uintptr_t)&z52_mp_disp_task2_dispatch;
                    volatile uint64_t *slot2 = (volatile uint64_t *)(uintptr_t)FW_MP_TASK2_CB_SLOT_VA;
                    (void)__atomic_compare_exchange_n(
                        slot2, &exp2, FW_MP_TASK2_CB_ORIG_VA, 0,
                        __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
                }
                if (__atomic_load_n(&s->pb_lut_owner, __ATOMIC_ACQUIRE) == 0u &&
                    z52_mem_to_pa(FW_PB_DEC_CB_SLOT_VA, 8ULL) != 0ULL) {
                    uint64_t exp3 = (uint64_t)(uintptr_t)&z52_mp_disp_pb_dec_dispatch;
                    volatile uint64_t *slot3 = (volatile uint64_t *)(uintptr_t)FW_PB_DEC_CB_SLOT_VA;
                    (void)__atomic_compare_exchange_n(
                        slot3, &exp3, FW_PB_DEC_CB_ORIG_VA, 0,
                        __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
                }
            }
        }
    }
    mp_disp_unlock(s);
}

int z52_mp_disp_set_pb_lut_owner(int enable) {
    volatile z52_mp_disp_state_t *s = mp_disp_state();
    uint64_t d3 = (uint64_t)(uintptr_t)&z52_mp_disp_pb_dec_dispatch;

    if (enable) {
        if (z52_mem_to_pa(FW_PB_DEC_CB_SLOT_VA, 8ULL) == 0ULL) {
            return 0;
        }
        volatile uint64_t *slot3 = (volatile uint64_t *)(uintptr_t)FW_PB_DEC_CB_SLOT_VA;
        if (__atomic_load_n(&s->magic, __ATOMIC_ACQUIRE) == Z52_MP_DISP_MAGIC &&
            __atomic_load_n(&s->pb_lut_owner, __ATOMIC_ACQUIRE) != 0u &&
            __atomic_load_n(slot3, __ATOMIC_ACQUIRE) == d3) {
            return 1;
        }

        mp_disp_lock(s);
        mp_disp_init_locked(s);
        uint8_t prev = __atomic_load_n(&s->pb_lut_owner, __ATOMIC_RELAXED);
        __atomic_store_n(&s->pb_lut_owner, 1u, __ATOMIC_RELEASE);
        z52_mem_wmb();

        uint64_t exp3 = FW_PB_DEC_CB_ORIG_VA;
        int cas3 = __atomic_compare_exchange_n(
            slot3, &exp3, d3, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
        int ok3 = (cas3 || exp3 == d3) ? 1 : 0;
        if (!ok3) {
            __atomic_store_n(&s->pb_lut_owner, prev, __ATOMIC_RELEASE);
        }
        mp_disp_unlock(s);
        return ok3;
    }

    if (__atomic_load_n(&s->magic, __ATOMIC_ACQUIRE) != Z52_MP_DISP_MAGIC) {
        return 1;
    }
    mp_disp_lock(s);
    if (__atomic_load_n(&s->magic, __ATOMIC_ACQUIRE) == Z52_MP_DISP_MAGIC) {
        __atomic_store_n(&s->pb_lut_owner, 0u, __ATOMIC_RELEASE);
        uint32_t any = 0u;
        for (uint32_t i = 0u; i < Z52_MP_DISP_OWNER_MAX; i++) {
            if (__atomic_load_n(&s->owners[i], __ATOMIC_ACQUIRE) != 0ULL) {
                any = 1u;
                break;
            }
        }
        if (!any && __atomic_load_n(&s->desq_fn, __ATOMIC_ACQUIRE) == 0ULL) {
            uint8_t mp_act = 1u;
            if (z52_mem_to_pa(FW_PB_MOVIEPLAY_ACTIVE_VA, 1ULL) != 0ULL) {
                mp_act = *(const volatile uint8_t *)(uintptr_t)FW_PB_MOVIEPLAY_ACTIVE_VA;
            }
            if (mp_act == 0u && z52_mem_to_pa(FW_PB_DEC_CB_SLOT_VA, 8ULL) != 0ULL) {
                uint64_t exp3 = d3;
                volatile uint64_t *slot3 =
                    (volatile uint64_t *)(uintptr_t)FW_PB_DEC_CB_SLOT_VA;
                (void)__atomic_compare_exchange_n(
                    slot3, &exp3, FW_PB_DEC_CB_ORIG_VA, 0,
                    __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
            }
        }
    }
    mp_disp_unlock(s);
    return 1;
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

int z52_mp_disp_read_nctg_snapshot(uint32_t cur_fid, z52_mp_disp_nctg_t *out) {
    if (cur_fid == 0u || !out) {
        return 0;
    }
    if (z52_mem_to_pa(FW_NCTG_MUTEX_VA, 8ULL) == 0ULL ||
        z52_mem_to_pa(FW_NCTG_CACHE_FID_VA, 4ULL) == 0ULL ||
        z52_mem_to_pa(FW_NCTG_PARSED_VA, FW_NCTG_PC_NAME_OFF + 20ULL) == 0ULL) {
        return 0;
    }

    void *mtx = (void *)(uintptr_t)FW_NCTG_MUTEX_VA;
    int hit = 0;

    MP_DISP_NCTG_LOCK(mtx);
    uint32_t cached_fid = *(const volatile uint32_t *)(uintptr_t)FW_NCTG_CACHE_FID_VA;
    if (cached_fid == cur_fid) {
        const volatile uint8_t *base =
            (const volatile uint8_t *)(uintptr_t)FW_NCTG_PARSED_VA;
        uint32_t tone_tag = *(const volatile uint32_t *)(const volatile void *)(base + FW_NCTG_TONE_TAG_OFF);
        out->tag101_wh   = *(const volatile uint32_t *)(const volatile void *)(base + FW_NCTG_TAG101_WH_OFF);
        out->tone_tag    = tone_tag;
        out->main_w      = *(const volatile uint16_t *)(const volatile void *)(base + FW_NCTG_MAIN_W_OFF);
        out->main_h      = *(const volatile uint16_t *)(const volatile void *)(base + FW_NCTG_MAIN_H_OFF);
        out->proxy_flag  = *(const volatile uint16_t *)(const volatile void *)(base + FW_NCTG_PROXY_FLAG_OFF);
        out->orig_w      = *(const volatile uint16_t *)(const volatile void *)(base + FW_NCTG_PROXY_ORIG_W_OFF);
        out->orig_h      = *(const volatile uint16_t *)(const volatile void *)(base + FW_NCTG_PROXY_ORIG_H_OFF);
        out->proxy_valid = base[FW_NCTG_PROXY_VALID_OFF];
        out->is_log      = (uint8_t)z52_nctg_is_log_clip_raw(tone_tag, base + FW_NCTG_PC_NAME_OFF);
        hit = 1;
    }
    MP_DISP_NCTG_UNLOCK(mtx);
    return hit;
}
