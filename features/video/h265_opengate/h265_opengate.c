#include "h265_opengate.h"
#include "z52_mp_disp.h"
#include "z52_w5_dec_cb.h"

typedef uint64_t (*hv_nctg_fn_t)(
    uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3,
    uint64_t a4, uint64_t a5, uint64_t a6, uint64_t a7);

static const uint16_t k_hv_blk_1138[8] = {
    781u, 257u, 262u, 4u, 4u, 4u, 3u, 0u
};
static const uint16_t k_hv_blk_dx[8] = {
    777u, 257u, 262u, 12u, 12u, 12u, 1u, 0u
};
static const uint16_t k_hv_blk_2020[8] = {
    781u, 512u, 1792u, 4u, 4u, 4u, 49u, 0u
};

static inline uint32_t hv_block_eq_const(uint64_t va, const uint16_t exp[8]) {
    for (uint32_t i = 0u; i < 8u; i++) {
        if (hv_rd16(va + (uint64_t)(i * 2u)) != exp[i]) {
            return 0u;
        }
    }
    return 1u;
}

static inline uint32_t hv_block_is_zero(uint64_t va) {
    for (uint32_t i = 0u; i < 8u; i++) {
        if (hv_rd16(va + (uint64_t)(i * 2u)) != 0u) {
            return 0u;
        }
    }
    return 1u;
}

/*
 * Stock og_plan (0x4103D000) reuses REC6 (0x0A029842B8) across multiple
 * readout plans (e.g. 6064x1138 standby LV / FHD 60p, 4000x2256 DX,
 * 2020x1342/672 AF, and cold-boot zero block). Seeing another known stock
 * plan in REC6 before og_plan populates 6064x3432 is normal, not corruption.
 */
static uint32_t hv_rec6_is_known_other_stock(void) {
    uint16_t w  = hv_rd16(FW_OG_REC6_VA + 6ULL);
    uint16_t h0 = hv_rd16(FW_OG_REC6_VA + 0x002ULL);
    uint16_t h1 = hv_rd16(FW_OG_REC6_VA + 0x19EULL);
    uint16_t h2 = hv_rd16(FW_OG_REC6_VA + 0x1F4ULL);
    uint64_t blk = FW_OG_REC6_VA + 0x202ULL;

    if (h0 != h1 || h0 != h2) {
        return 0u;
    }
    if ((w == 6064u || w == 2020u) && h0 == 1138u &&
        hv_block_eq_const(blk, k_hv_blk_1138)) {
        return 1u;
    }
    if (w == 4000u && h0 == 2256u &&
        hv_block_eq_const(blk, k_hv_blk_dx)) {
        return 1u;
    }
    if (w == 2020u && (h0 == 1342u || h0 == 672u) &&
        hv_block_eq_const(blk, k_hv_blk_2020)) {
        return 1u;
    }
    if (w == 6064u && h0 == 3432u && hv_block_is_zero(blk)) {
        return 1u;
    }
    return 0u;
}

static inline uint32_t hv_row_mixed(uint64_t va) {
    uint16_t v = hv_rd16(va);
    return (v == 3432u || v == 4040u) ? 1u : 0u;
}

static inline uint32_t hv_block_mixed(uint64_t va) {
    uint32_t ok = 1u;

    for (uint32_t i = 0u; i < 16u; i += 2u) {
        uint16_t v = hv_rd16(va + i);
        ok &= (v == hv_rd16(FW_OG_BLOCK_STOCK_VA + i) ||
               v == hv_rd16(FW_OG_BLOCK_OPEN_VA + i)) ? 1u : 0u;
    }

    return ok;
}

static inline void hv_copy_block16(uint64_t dst_va, uint64_t src_va) {
    for (uint32_t i = 0u; i < 16u; i += 2u) {
        hv_wr16(dst_va + i, hv_rd16(src_va + i));
    }
}

static void hv_init_if_needed(volatile z52_h265_og_state_t *st) {
    if (st->magic == Z52_H265_OG_MAGIC &&
        st->version == Z52_H265_OG_VERSION) {
        return;
    }

    volatile uint8_t *raw = (volatile uint8_t *)st;

    for (uint32_t i = 0u; i < sizeof(z52_h265_og_state_t); i++) {
        raw[i] = 0u;
    }

    st->version = Z52_H265_OG_VERSION;
    st->mode = Z52_H265_OG_OFF;
    z52_mem_wmb();
    st->magic = Z52_H265_OG_MAGIC;
}

static void hv_sync_from_persist(volatile z52_h265_og_state_t *st) {
    if (__atomic_load_n(&st->persist_loaded, __ATOMIC_ACQUIRE) != 0u) {
        return;
    }

    uint32_t m = Z52_H265_OG_OFF;

    if (z52_setting_read_h265_opengate_mode(&m) ==
        Z52_SETTING_STATUS_VALID) {
        st->mode = (m == Z52_H265_OG_3840_2560)
                       ? Z52_H265_OG_3840_2560
                       : Z52_H265_OG_OFF;

        __atomic_store_n(&st->persist_loaded, 1u, __ATOMIC_RELEASE);

        if (st->mode != Z52_H265_OG_OFF) {
            z52_gate_arm_from_menu();
        }
    }
}

static inline void hv_clear_session(
    volatile z52_h265_og_state_t *st) {
    st->latch = 0u;
    st->token = 0u;

    /*
     * Preserve active_stop_latch until stock releases Pool 0x50.
     * An already-created 2560-row surface can still reach hv_stop.
     */
}

/*
 * Movie H.265 UHD, 24/25/30p, FX, electronic VR off and Hi-Res Zoom off.
 * force_apply retains its diagnostic bypass semantics.
 */
uint32_t z52_hv_is_eligible(
    volatile const z52_h265_og_state_t *st) {
    if (st->magic != Z52_H265_OG_MAGIC || st->foreign_table != 0u) {
        return 0u;
    }

    if (st->mode != Z52_H265_OG_3840_2560 ||
        !z52_feature_enabled(Z52_FEAT_OPENGATE_H265)) {
        return 0u;
    }

    if (st->force_apply != 0u) {
        return 1u;
    }

    if (st->dx_blocked != 0u || !z52_cam_is_video_mode()) {
        return 0u;
    }

    if (hv_rd32(FW_HV_EFF_IMG_AREA_VA) != FW_HV_EFF_AREA_VIDEO_FX ||
        hv_rd32(FW_HV_EVR_VA) != 0u ||
        hv_rd32(FW_HV_HIRES_ZOOM_VA) != 0u) {
        return 0u;
    }

    uint32_t vft = hv_rd32(FW_HV_VIDEO_FILE_TYPE_VA);
    uint32_t sz;
    uint32_t rate;

    if (vft == FW_HV_VFT_H265_8BIT) {
        sz = hv_rd32(FW_HV_SIZE8_VA);
        rate = hv_rd32(FW_HV_RATE8_VA);
    } else if (vft == FW_HV_VFT_H265_10BIT) {
        sz = hv_rd32(FW_HV_SIZE10_VA);
        rate = hv_rd32(FW_HV_RATE10_VA);
    } else {
        return 0u;
    }

    return (sz == FW_HV_SIZE_UHD && rate >= 6u && rate <= 8u)
               ? 1u
               : 0u;
}

uint32_t z52_hv_session_active(
    volatile const z52_h265_og_state_t *st) {
    if (!z52_hv_is_eligible(st)) {
        return 0u;
    }

    if (st->force_apply != 0u) {
        return 1u;
    }

    if (st->latch == 0u || st->token == 0u) {
        return 0u;
    }

    if (hv_rd8(FW_HV_FLAG_VA) != 1u ||
        hv_rd32(FW_HV_HANDLE_VA) != st->token) {
        return 0u;
    }

    return 1u;
}

static inline uint32_t hv_u16_is_either(uint64_t va, uint16_t a, uint16_t b) {
    uint16_t v = hv_rd16(va);
    return (v == a || v == b) ? 1u : 0u;
}

/*
 * Synchronize the 6 static 6K 3:2 .data geometry words read directly by
 * unhooked ROM ISP/DFE/AF paths (matching nraw_opengate's 6K table set).
 * Tracked via st->geom_swapped so H.265 never clobbers N-RAW ownership.
 */
static void hv_sync_geom_tables(
    volatile z52_h265_og_state_t *st,
    uint32_t enable) {
    if (enable && st->foreign_table != 0u) {
        return;
    }

    if (!enable && st->geom_swapped == 0u) {
        return;
    }

    if (!hv_u16_is_either(FW_OG_RAW_ROWS_VA,     3432u, 4040u) ||
        !hv_u16_is_either(FW_OG_READOUT_ROWS_VA, 3432u, 4040u) ||
        !hv_u16_is_either(FW_OG_ACTIVE_ROWS_VA,  3402u, 4032u) ||
        !hv_u16_is_either(FW_OG_SZ_RECT_ROWS_VA, 3432u, 4040u) ||
        !hv_u16_is_either(FW_OG_SZ_6K_TOP_VA,      14u,    4u) ||
        !hv_u16_is_either(FW_OG_SZ_6K_ROWS_VA,   3402u, 4032u)) {
        st->foreign_table = 1u;
        return;
    }

    hv_wr16(FW_OG_RAW_ROWS_VA,     enable ? 4040u : 3432u);
    hv_wr16(FW_OG_READOUT_ROWS_VA, enable ? 4040u : 3432u);
    hv_wr16(FW_OG_ACTIVE_ROWS_VA,  enable ? 4032u : 3402u);
    hv_wr16(FW_OG_SZ_RECT_ROWS_VA, enable ? 4040u : 3432u);
    hv_wr16(FW_OG_SZ_6K_TOP_VA,    enable ?    4u :   14u);
    hv_wr16(FW_OG_SZ_6K_ROWS_VA,   enable ? 4032u : 3402u);
    z52_mem_wmb();

    st->geom_swapped = enable ? 1u : 0u;
}

/*
 * Coordinate the shared REC6 record without losing ownership when stock
 * og_plan rewrites REC6 back to 3432 + BLOCK_STOCK on subsequent queries.
 */
void z52_hv_sync_rec6(
    volatile z52_h265_og_state_t *st,
    uint32_t enable) {
    if (enable && st->foreign_table != 0u) {
        return;
    }

    if (!enable && st->rec6_swapped == 0u) {
        return;
    }

    /*
     * Validate even an already-swapped record before treating it as
     * usable. Stock og_plan (0x4103D000) rewrites REC6 on every call,
     * so never skip re-applying when enable == 1.
     */
    if (hv_rd16(FW_OG_REC6_VA + 6ULL) != 6064u ||
        !hv_row_mixed(FW_OG_REC6_VA + 0x002ULL) ||
        !hv_row_mixed(FW_OG_REC6_VA + 0x19EULL) ||
        !hv_row_mixed(FW_OG_REC6_VA + 0x1F4ULL) ||
        !hv_block_mixed(FW_OG_REC6_VA + 0x202ULL)) {
        if (hv_rec6_is_known_other_stock()) {
            st->rec6_swapped = 0u;
            return;
        }
        st->foreign_table = 1u;
        return;
    }

    uint16_t rows = enable ? 4040u : 3432u;
    uint64_t blk = enable ? FW_OG_BLOCK_OPEN_VA
                          : FW_OG_BLOCK_STOCK_VA;

    hv_wr16(FW_OG_REC6_VA + 0x002ULL, rows);
    hv_wr16(FW_OG_REC6_VA + 0x19EULL, rows);
    hv_wr16(FW_OG_REC6_VA + 0x1F4ULL, rows);

    hv_copy_block16(FW_OG_REC6_VA + 0x202ULL, blk);
    z52_mem_wmb();

    st->rec6_swapped = enable ? 1u : 0u;
}

/* ---- NCTG Tag 0x101 getter ---- */

static uint64_t z52_hv_nctg_101_wrap(
    uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3,
    uint64_t a4, uint64_t a5, uint64_t a6, uint64_t a7) {
    volatile z52_h265_og_state_t *st = z52_h265_og_state();

    uint32_t valid = hv_dram_ok(a0, 0xF0ULL);
    uint32_t mode = valid ? hv_rd32(a0 + 0x0CULL) : 0u;
    uint32_t proxy = valid ? (uint32_t)hv_rd8(a0 + 0xECULL) : 1u;

    uint64_t stock = __atomic_load_n(
        &st->stock_nctg_101_fn, __ATOMIC_ACQUIRE);

    hv_nctg_fn_t orig = (hv_nctg_fn_t)(uintptr_t)stock;

    uint64_t r = orig
                     ? orig(a0, a1, a2, a3, a4, a5, a6, a7)
                     : 0ULL;

    if (hv_dram_ok(a1, 0xD0ULL) &&
        proxy == 0u &&
        mode == FW_HV_SIZE_UHD &&
        z52_hv_session_active(st) &&
        hv_rd32(a1 + 0xC4ULL) == 0x08700F00u) {
        hv_wr32(a1 + 0xC4ULL, 0x0A000F00u);
        st->nctg_fixes++;
    }

    return r;
}

static void hv_set_nctg_hook(
    volatile z52_h265_og_state_t *st,
    uint32_t enable) {
    uint64_t wrapper = (uint64_t)(uintptr_t)&z52_hv_nctg_101_wrap;

    if (enable) {
        if (st->foreign_table != 0u) {
            return;
        }

        uint64_t cur = hv_rd64(FW_HV_NCTG_101_PTR_VA);

        if (cur == wrapper) {
            st->nctg_swapped =
                (__atomic_load_n(&st->stock_nctg_101_fn,
                                 __ATOMIC_ACQUIRE) != 0ULL)
                    ? 1u
                    : 0u;
            return;
        }

        if (cur != FW_HV_NCTG_101_STOCK_VA) {
            st->nctg_swapped = 0u;
            return;
        }

        /*
         * Publish the original function before exposing the wrapper.
         * The wrapper loads the saved pointer with acquire ordering.
         */
        __atomic_store_n(&st->stock_nctg_101_fn,
                         cur, __ATOMIC_RELEASE);
        z52_mem_wmb();

        hv_wr64(FW_HV_NCTG_101_PTR_VA, wrapper);
        z52_mem_wmb();

        st->nctg_swapped = 1u;
        return;
    }

    /*
     * Restore only a pointer still owned by this wrapper.
     * Keep the saved stock pointer available to callers already inside
     * the wrapper during teardown.
     */
    if (st->nctg_swapped != 0u) {
        uint64_t stock = __atomic_load_n(
            &st->stock_nctg_101_fn, __ATOMIC_ACQUIRE);

        if (hv_rd64(FW_HV_NCTG_101_PTR_VA) == wrapper &&
            stock != 0ULL) {
            hv_wr64(FW_HV_NCTG_101_PTR_VA, stock);
            z52_mem_wmb();
        }
    }

    st->nctg_swapped = 0u;
}

/*
 * Recover a stale OpenGate slot only while the reservation lock is idle.
 * Claim the lock and recheck the word to avoid overwriting a reservation
 * that started between the initial observation and recovery.
 */
static void hv_recover_idle_slot(
    volatile z52_h265_og_state_t *st) {
    if (__atomic_load_n(&st->resv_in_flight,
                        __ATOMIC_ACQUIRE) != HV_RESV_TX_IDLE ||
        !hv_dram_ok(FW_HV_SLOT_WORD_VA, 4ULL) ||
        hv_rd32(FW_HV_SLOT_WORD_VA) != FW_HV_SLOT_OPEN) {
        return;
    }

    uint32_t expected = HV_RESV_TX_IDLE;

    /* Claim TRANSIENT (2) rather than ARMED (1) so concurrent hv_resv_before
     * never increments resv_contended against a recovery that has no after-hook. */
    if (!__atomic_compare_exchange_n(
            &st->resv_in_flight,
            &expected,
            HV_RESV_TX_TRANSIENT,
            0,
            __ATOMIC_ACQUIRE,
            __ATOMIC_RELAXED)) {
        return;
    }

    if (hv_rd32(FW_HV_SLOT_WORD_VA) == FW_HV_SLOT_OPEN) {
        hv_wr32(FW_HV_SLOT_WORD_VA, FW_HV_SLOT_STOCK);
        z52_mem_wmb();
        st->slot_recoveries++;
    }

    hv_resv_unlock(st);
}

/* ---- In-camera MoviePlay 3840x2560 playback bridge (0 new slots) ---- */

static void hv_pb_restore_w5_cb_now(volatile z52_h265_og_state_t *st);

/*
 * Wave5 MoviePlay decoder pre-open hook (arbitrated via z52_w5_dec_cb).
 *
 * On real Z5 II hardware, DCF/movie_info records 3840x2560 H.265 OpenGate
 * clips as UHD (3840x2160, res_class=2), while MOVFS_P demuxes the true
 * MOV header dimensions into FW_MOVFS_DEMUX_VA (+0x08=w, +0x0C=h) BEFORE
 * Wave5 opens (flags & 1).
 *
 * Slot 77 (hv_rate_1 @ 0x402FDCA8 inside w5_dec_init) pre-sizes Wave5
 * DPB/FBC/FB pools for 3840x2560 and registers this owner callback.
 * When Wave5 opens (flags & 1):
 *   - True 3840x2560 clip: keep W5_DEC_CTX height=2560 (matches HEVC SPS at
 *     0x40C342DC) and align MOVCS_D IMPRSZ crop (0x0A032E19F4) to 3840x2560.
 *   - Normal 3840x2160 clip: restore W5_DEC_CTX height=2160 (matches 16:9 SPS;
 *     allocated pool has ample headroom) and leave stock 3840x2160 crop intact.
 *   - Immediately self-clear OWNER_H265_OG on (flags & 1) or (flags & 0x10).
 * Because FW_W5_DEC_CB_SLOT_VA is arbitrated by z52_w5_dec_cb, even a trailing
 * w5_dec_init call without open (e.g. 0x40727F48 -> 0x40CFAC80 on MoviePlay
 * exit) NEVER blocks live_photo's independent owner slot.
 */
static void hv_pb_w5_dec_cb_pre_open(uint32_t flags) {
    volatile z52_h265_og_state_t *st = z52_h265_og_state();

    if (st->magic != Z52_H265_OG_MAGIC) {
        return;
    }

    if ((flags & 1u) != 0u &&
        __atomic_load_n(&st->pb_w5_hook_installed, __ATOMIC_ACQUIRE) != 0u) {
        if (hv_dram_ok(FW_W5_DEC_CTX_VA, FW_W5_DEC_CTX_HEIGHT_OFF + 4ULL) &&
            hv_dram_ok(FW_MOVFS_DEMUX_VA, FW_MOVFS_DEMUX_H_OFF + 4ULL) &&
            hv_dram_ok(FW_MOVCS_CROP_WH_VA, 4ULL)) {
            uint32_t demux_w = hv_rd32(FW_MOVFS_DEMUX_VA + FW_MOVFS_DEMUX_W_OFF);
            uint32_t demux_h = hv_rd32(FW_MOVFS_DEMUX_VA + FW_MOVFS_DEMUX_H_OFF);
            st->pb_last_demux_wh = ((demux_w & 0xFFFFu) << 16u) | (demux_h & 0xFFFFu);

            if ((hv_rd8(FW_W5_DEC_CTX_VA + FW_W5_DEC_CTX_INIT_OFF) & 1u) != 0u &&
                hv_rd32(FW_W5_DEC_CTX_VA + FW_W5_DEC_CTX_WIDTH_OFF) == 3840u &&
                hv_rd32(FW_W5_DEC_CTX_VA + FW_W5_DEC_CTX_HEIGHT_OFF) == 2560u) {
                if (demux_w == 3840u && demux_h == 2560u) {
                    hv_wr16(FW_MOVCS_CROP_WH_VA, 3840u);
                    hv_wr16(FW_MOVCS_CROP_WH_VA + 2ULL, 2560u);
                    z52_mem_wmb();
                    st->pb_crop_fixes++;
                } else if (demux_w == 3840u && demux_h == 2160u) {
                    hv_wr32(FW_W5_DEC_CTX_VA + FW_W5_DEC_CTX_HEIGHT_OFF, 2160u);
                    z52_mem_wmb();
                }
            }
        }
        /* All work is done on Wave5 Open; clear H265_OG owner immediately. */
        hv_pb_restore_w5_cb_now(st);
    } else if ((flags & 0x10u) != 0u) {
        /* Backup release on Wave5 close in case open was skipped. */
        hv_pb_restore_w5_cb_now(st);
    }
}

static void hv_pb_restore_w5_cb_now(volatile z52_h265_og_state_t *st) {
    z52_w5_dec_cb_clear(Z52_W5_DEC_CB_OWNER_H265_OG);
    st->pb_idle_ticks = 0u;
    __atomic_store_n(&st->pb_w5_hook_installed, 0u, __ATOMIC_RELEASE);
}

void z52_hv_pb_install_w5_cb(volatile z52_h265_og_state_t *st) {
    if (z52_w5_dec_cb_set(Z52_W5_DEC_CB_OWNER_H265_OG, hv_pb_w5_dec_cb_pre_open)) {
        st->pb_idle_ticks = 0u;
        __atomic_store_n(&st->pb_w5_hook_installed, 1u, __ATOMIC_RELEASE);
    }
}

/*
 * Fallback cleanup when returning to LiveView (0x41013668) in case MoviePlay
 * aborted before Wave5 close (flags & 0x10). Strictly respects P-PB-01:
 * never touch FW_W5_DEC_CB_SLOT_VA while mp_act != 0 or vdi_base != 0.
 */
static void hv_pb_tick_sync(volatile z52_h265_og_state_t *st) {
    if (__atomic_load_n(&st->pb_w5_hook_installed, __ATOMIC_ACQUIRE) == 0u) {
        return;
    }

    uint32_t mp_act = hv_dram_ok(FW_PB_MOVIEPLAY_ACTIVE_VA, 1ULL)
                          ? (uint32_t)hv_rd8(FW_PB_MOVIEPLAY_ACTIVE_VA)
                          : 0u;
    uint64_t vdi_base = hv_dram_ok(FW_W5_VDI_BASE_VA, 8ULL)
                            ? hv_rd64(FW_W5_VDI_BASE_VA)
                            : 0ULL;

    if (mp_act != 0u || vdi_base != 0ULL) {
        st->pb_idle_ticks = 0u;
        return;
    }

    if (st->pb_idle_ticks < 3u) {
        st->pb_idle_ticks++;
    } else {
        hv_pb_restore_w5_cb_now(st);
    }
}

static int hv_mp_disp_is_3_2(uint32_t cur_fid, uint16_t info_w, uint16_t info_h) {
    if (!z52_feature_enabled(Z52_FEAT_OPENGATE_H265)) {
        return 0;
    }
    if ((cur_fid & 0xFu) != FW_DCF_EXT_MOV) {
        return 0;
    }
    if (info_w != 3840u || info_h != 2160u) {
        return 0;
    }
    uint32_t tag101_wh = 0u;
    uint16_t proxy_flag = 1u;
    if (!z52_mp_disp_read_nctg_snapshot(
            cur_fid, &tag101_wh, &proxy_flag,
            (uint16_t *)0, (uint16_t *)0, (uint8_t *)0)) {
        return 0;
    }
    return (tag101_wh == 0x0A000F00u && proxy_flag == 0u) ? 1 : 0;
}

static void hv_sync_mp_disp(void) {
    if (z52_feature_enabled(Z52_FEAT_OPENGATE_H265)) {
        (void)z52_mp_disp_set(Z52_MP_DISP_OWNER_H265_OG, hv_mp_disp_is_3_2);
    } else {
        z52_mp_disp_clear(Z52_MP_DISP_OWNER_H265_OG);
    }
}

void z52_hv_init(void) {
    hv_init_if_needed(z52_h265_og_state());
    hv_sync_mp_disp();
}

void z52_hv_tick(void) {
    volatile z52_h265_og_state_t *st = z52_h265_og_state();

    hv_init_if_needed(st);
    hv_sync_from_persist(st);
    hv_recover_idle_slot(st);
    hv_pb_tick_sync(st);
    hv_sync_mp_disp();

    uint32_t vft = hv_rd32(FW_HV_VIDEO_FILE_TYPE_VA);
    uint32_t in_h265_video =
        hv_is_h265_vft(vft) &&
        (st->force_apply != 0u || z52_cam_is_video_mode());
    uint32_t active = in_h265_video && z52_hv_session_active(st);

    if (!in_h265_video) {
        st->window_og = 0u;
    }

    if (!active) {
        /*
         * Distinguish a transient Pool 0x50 release while an eligible H.265
         * 3:2 pipe is reopening (LV_MODE == 8) or closed for menu/playback
         * (LV_MODE != 8) from a genuine OFF/DX/format/stock-pool exit.
         * Never revert geom_tables/REC6 or inject a spurious replan mid-reopen.
         */
        uint32_t transient_release =
            (in_h265_video && z52_hv_is_eligible(st) &&
             hv_rd8(FW_HV_FLAG_VA) == 0u) ? 1u : 0u;

        if (transient_release && hv_rd32(FW_OG_LV_MODE_VA) == FW_HV_LV_MODE_VIDEO) {
            /* Pipe reopen in progress in steady video LV: hold tables steady. */
        } else {
            if (!transient_release &&
                (st->rec6_swapped != 0u || st->geom_swapped != 0u ||
                 st->applied_og != 0u)) {
                if (st->replan_needed == 0u ||
                    st->replan_mark == 2u) {
                    hv_request_replan(st);
                }
            }

            if (transient_release) {
                st->applied_og = 0u;
            }

            hv_clear_session(st);
            hv_sync_geom_tables(st, 0u);
            z52_hv_sync_rec6(st, 0u);
            hv_set_nctg_hook(st, 0u);
        }
    } else {
        /*
         * Force mode may synchronously acquire tables for diagnostics.
         * Normal LiveView acquisition is handled by lv_apply.
         */
        if (st->force_apply != 0u) {
            hv_sync_geom_tables(st, 1u);
            z52_hv_sync_rec6(st, 1u);
        }

        if (st->foreign_table != 0u ||
            (st->applied_og == 0u && st->rec6_swapped == 0u)) {
            hv_set_nctg_hook(st, 0u);
        } else {
            hv_set_nctg_hook(st, 1u);
        }
    }

    if (hv_rd8(FW_HV_FLAG_VA) == 0u &&
        !z52_hv_session_active(st)) {
        st->active_stop_latch = 0u;
    }
}

uint32_t z52_hv_menu_get(void) {
    volatile z52_h265_og_state_t *st = z52_h265_og_state();

    hv_init_if_needed(st);
    hv_sync_from_persist(st);

    return (st->mode == Z52_H265_OG_3840_2560)
               ? Z52_H265_OG_3840_2560
               : Z52_H265_OG_OFF;
}

int z52_hv_menu_pick(uint32_t idx) {
    volatile z52_h265_og_state_t *st = z52_h265_og_state();

    hv_init_if_needed(st);

    uint32_t next = (idx == Z52_H265_OG_3840_2560)
                        ? Z52_H265_OG_3840_2560
                        : Z52_H265_OG_OFF;

    if (next != st->mode || next != st->applied_og) {
        hv_request_replan(st);
    }

    /*
     * A menu selection carries no resolved image-area information.
     * Retain the DX guard across OFF/ON toggles until a configuration
     * observation establishes the effective crop.
     */
    st->mode = next;

    __atomic_store_n(&st->persist_loaded, 1u, __ATOMIC_RELEASE);

    if (next != Z52_H265_OG_OFF) {
        z52_gate_arm_from_menu();
    }

    (void)z52_setting_set_h265_opengate_mode(next);
    return 0;
}

/* ---- LiveView compare and apply ---- */

void z52_hv_compare_before(uint64_t *regs) {
    volatile z52_h265_og_state_t *st = z52_h265_og_state();

    if (st->magic != Z52_H265_OG_MAGIC) {
        return;
    }

    uint32_t cpu = (z52_rtos_cpu_id() & 3u);
    st->compare_mark[cpu] = 0u;

    uint64_t old = regs[0];
    uint64_t next = regs[1];

    if (st->force_apply != 0u ||
        !z52_cam_is_video_mode() ||
        !hv_dram_ok(old, FW_HV_CFG_SPAN_BYTES) ||
        !hv_dram_ok(next, FW_HV_CFG_SPAN_BYTES) ||
        hv_rd32(old) != 1u || hv_rd32(next) != 1u ||
        hv_rd32(old + 4ULL) != 0u || hv_rd32(next + 4ULL) != 0u) {
        return;
    }

    uint32_t vft0 = hv_rd32(old + FW_HV_CFG_VFT_OFF);
    uint32_t vft1 = hv_rd32(next + FW_HV_CFG_VFT_OFF);

    if (!hv_is_h265_vft(vft0) || vft0 != vft1 ||
        hv_rd32(old + FW_HV_CFG_SIZE_OFF) != hv_rd32(next + FW_HV_CFG_SIZE_OFF) ||
        hv_rd32(old + FW_HV_CFG_RATE_OFF) != hv_rd32(next + FW_HV_CFG_RATE_OFF)) {
        return;
    }

    /* The incoming configuration contains the next resolved crop. */
    hv_refresh_dx_blocked(st, next);

    uint32_t want = z52_hv_session_active(st);

    /*
     * Permit one eligible menu-triggered replan before reservation.
     * A stock apply consumes that request even if the pool stays held.
     * A subsequent latch or loss of ownership changes the desired state.
     */
    if ((want != st->applied_og) ||
        (st->replan_needed != 0u &&
         (z52_hv_is_eligible(st) ||
          st->applied_og != 0u ||
          st->rec6_swapped != 0u))) {
        st->compare_mark[cpu] = (uint8_t)(want + 1u);
    }
}

void z52_hv_compare_after(uint64_t *regs) {
    volatile z52_h265_og_state_t *st = z52_h265_og_state();

    if (st->magic != Z52_H265_OG_MAGIC) {
        return;
    }

    uint32_t cpu = (z52_rtos_cpu_id() & 3u);
    uint8_t mark = st->compare_mark[cpu];

    st->compare_mark[cpu] = 0u;

    /*
     * Only override lv_compare (0 -> 1) in steady-state video LiveView
     * (FW_OG_LV_MODE_VA == 8u). Overriding during menu exit / pipe mode
     * transitions bypasses 0x40F4F11C -> 0x41033BA4 -> 0x40F4F368, leaving
     * pipe 5 open against video target 7 (0x40E6CD98 error 0x39 black screen).
     */
    if (mark == 0u ||
        (regs[0] & 1ULL) != 0ULL ||
        mark == st->replan_mark ||
        !z52_cam_is_video_mode() ||
        hv_rd32(FW_OG_LV_MODE_VA) != FW_HV_LV_MODE_VIDEO ||
        hv_rd32(FW_OG_LV_PHASE_VA) == 3u) {
        return;
    }

    st->replan_mark = mark;
    st->replan_requests++;
    regs[0] = 1ULL;
}

/*
 * Slot 18 (pb_key_decode, sole ROM caller 0x40F4D10C -> 0x40EA2CD0 -> 0x40F068E0):
 * Runs inside lv_build_cfg (0x40F4C504) during steady-state video LiveView
 * (LV_MODE == 8, w21 == 1) with x0 = &{ lv_cfg, ... } and x1 = lv_cfg + 0x368.
 *
 * Twenty instructions later at 0x40F4D160, lv_build_cfg reads [lv_cfg + 0xCFC]
 * (its only remaining reader in ROM). Setting [lv_cfg + 0xCFC] = 1 makes stock
 * choose [lv_cfg + 0x0C] = 0 (full 6K oversampled readout, matching recording)
 * and [lv_cfg + 0x08] = 2 (plan 6 -> 6064x4040 via og_plan/sens_copy/size_6k),
 * keeping all downstream ISP/AF paths in lockstep for true 3:2 standby preview.
 */
void z52_hv_standby_cfg_before(uint64_t *regs) {
    volatile z52_h265_og_state_t *st = z52_h265_og_state();

    hv_init_if_needed(st);
    hv_sync_from_persist(st);

    if (st->foreign_table != 0u) {
        return;
    }

    uint64_t arg0 = regs[0];
    uint64_t out_ptr = regs[1];
    if (out_ptr < FW_HV_CFG_HRZ_OFF) {
        return;
    }

    uint64_t cfg = out_ptr - FW_HV_CFG_HRZ_OFF;
    if (!hv_dram_ok(cfg, FW_HV_CFG_OVERSAMPLE_OFF + 4ULL) ||
        !hv_dram_ok(arg0, 8ULL) ||
        hv_rd64(arg0) != cfg) {
        return;
    }

    if (hv_rd32(cfg) != 1u || hv_rd32(cfg + 4ULL) != 0u) {
        return;
    }

    uint32_t vft = hv_rd32(cfg + FW_HV_CFG_VFT_OFF);
    if (!hv_is_h265_vft(vft)) {
        return;
    }

    hv_refresh_dx_blocked(st, cfg);

    if (!z52_hv_is_eligible(st)) {
        return;
    }

    if (st->force_apply == 0u) {
        uint32_t eff_area = hv_rd32(cfg + FW_HV_CFG_EFF_AREA_OFF);
        uint32_t sz = hv_rd32(cfg + FW_HV_CFG_SIZE_OFF);
        uint32_t rate = hv_rd32(cfg + FW_HV_CFG_RATE_OFF);
        if (eff_area != FW_HV_EFF_AREA_VIDEO_FX ||
            sz != FW_HV_SIZE_UHD ||
            rate < 6u || rate > 8u) {
            return;
        }
    }

    hv_wr32(cfg + FW_HV_CFG_OVERSAMPLE_OFF, 1u);
    st->standby_fixes++;
}

/*
 * Priority 40, before nraw_opengate at priority 50.
 * Release shared ownership when leaving H.265 or video mode.
 * Photo mode may retain the previous movie file type.
 */
void z52_hv_apply_release(uint64_t *regs) {
    volatile z52_h265_og_state_t *st = z52_h265_og_state();

    hv_init_if_needed(st);
    hv_sync_from_persist(st);

    if (!hv_dram_ok(regs[0], FW_HV_CFG_SPAN_BYTES)) {
        return;
    }

    uint32_t vft = hv_rd32(regs[0] + FW_HV_CFG_VFT_OFF);

    if (!hv_is_h265_vft(vft) ||
        (st->force_apply == 0u && !z52_cam_is_video_mode())) {
        hv_clear_session(st);

        hv_sync_geom_tables(st, 0u);
        z52_hv_sync_rec6(st, 0u);
        hv_set_nctg_hook(st, 0u);

        st->dx_blocked = 0u;
        st->window_og = 0u;
        st->applied_og = 0u;
        st->replan_mark = 0u;
        st->replan_needed = 0u;
        return;
    }

    hv_refresh_dx_blocked(st, regs[0]);
}

/*
 * Priority 60, after nraw_opengate at priority 50.
 * Commit the actual REC6 result before clearing the pending replan.
 * An eligible configuration without a latched pool stays at stock 16:9.
 */
void z52_hv_apply_acquire(uint64_t *regs) {
    volatile z52_h265_og_state_t *st = z52_h265_og_state();

    hv_init_if_needed(st);
    hv_sync_from_persist(st);

    if (!hv_dram_ok(regs[0], FW_HV_CFG_SPAN_BYTES) ||
        st->force_apply != 0u) {
        return;
    }

    uint32_t vft = hv_rd32(regs[0] + FW_HV_CFG_VFT_OFF);

    if (!hv_is_h265_vft(vft) || !z52_cam_is_video_mode()) {
        return;
    }

    hv_refresh_dx_blocked(st, regs[0]);

    uint32_t want = z52_hv_session_active(st);
    uint32_t cfg_oversampled =
        (hv_rd8(regs[0] + FW_HV_CFG_STANDBY_OFF) == 0u) ? 1u : 0u;
    uint32_t want_geom = (want && cfg_oversampled) ? 1u : 0u;

    if (!want) {
        hv_clear_session(st);
    }

    hv_sync_geom_tables(st, want_geom);
    z52_hv_sync_rec6(st, want_geom);

    if (want && st->foreign_table != 0u) {
        hv_sync_geom_tables(st, 0u);
        z52_hv_sync_rec6(st, 0u);
        hv_set_nctg_hook(st, 0u);
        hv_clear_session(st);
        st->applied_og = 0u;
    } else {
        hv_set_nctg_hook(st, want);
        st->applied_og = want_geom;
    }

    st->replan_mark = 0u;
    st->replan_needed = 0u;
}

/* ---- LCD and EVF monitor window ---- */

void z52_hv_view_mask_before(uint64_t *regs) {
    volatile z52_h265_og_state_t *st = z52_h265_og_state();

    if (st->magic != Z52_H265_OG_MAGIC) {
        return;
    }

    uint32_t vft = hv_rd32(FW_HV_VIDEO_FILE_TYPE_VA);
    uint32_t in_h265_video =
        hv_is_h265_vft(vft) &&
        (st->force_apply != 0u || z52_cam_is_video_mode());

    if (!in_h265_video) {
        st->window_og = 0u;
        return;
    }

    if (hv_rd8(FW_HV_FLAG_VA) == 0u &&
        hv_rd32(FW_OG_LV_MODE_VA) == FW_HV_LV_MODE_VIDEO &&
        z52_hv_is_eligible(st) &&
        st->applied_og != 0u) {
        return;
    }

    uint32_t open =
        (z52_hv_session_active(st) &&
         (st->rec6_swapped != 0u || st->applied_og != 0u)) ? 1u : 0u;

    if (open != st->window_og) {
        regs[24] |= 8ULL;
    }
}

void z52_hv_window_before(uint64_t *regs) {
    volatile z52_h265_og_state_t *st = z52_h265_og_state();

    if (st->magic != Z52_H265_OG_MAGIC) {
        return;
    }

    uint32_t vft = hv_rd32(FW_HV_VIDEO_FILE_TYPE_VA);
    uint32_t in_h265_video =
        hv_is_h265_vft(vft) &&
        (st->force_apply != 0u || z52_cam_is_video_mode());

    /*
     * Photo mode can supply regs[1] == 0 while the movie file type
     * still indicates H.265. Clear ownership before filtering arguments.
     */
    if (!in_h265_video) {
        st->window_og = 0u;
        return;
    }

    if ((uint32_t)regs[0] > 2u ||
        (uint32_t)regs[1] != 1u) {
        return;
    }

    /*
     * The view pass precedes og_plan inside fw_lv_apply. applied_og is only
     * set when lv_cfg+0x0C==0 (full oversampled plan 6 -> 6064x4040), so
     * checking (rec6_swapped || applied_og) switches LCD/EVF to 3:2 in
     * lockstep with the first 6064x4040 frame while keeping 16:9 for plan 3.
     */
    uint32_t open =
        (z52_hv_session_active(st) &&
         (st->rec6_swapped != 0u || st->applied_og != 0u)) ? 1u : 0u;

    if (open) {
        regs[1] = 0ULL;
        st->window_fixes++;
    }

    st->window_og = open;
}
