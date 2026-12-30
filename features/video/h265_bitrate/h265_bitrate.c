#include "h265_bitrate.h"

#ifndef Z52_H265_BITRATE_HOST_STANDALONE
#include "z52_view_stack.h"
#endif

/* ---- Pure C tier table, key filter & 36 B rate-row scaler ---- */

static inline uint16_t hb_rd_u16_le(const uint8_t *p) {
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8u));
}

static inline uint32_t hb_rd_u32_le(const uint8_t *p) {
    return (uint32_t)p[0]
        | ((uint32_t)p[1] << 8u)
        | ((uint32_t)p[2] << 16u)
        | ((uint32_t)p[3] << 24u);
}

static inline void hb_wr_u32_le(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8u) & 0xFFu);
    p[2] = (uint8_t)((v >> 16u) & 0xFFu);
    p[3] = (uint8_t)((v >> 24u) & 0xFFu);
}

uint32_t z52_h265_bitrate_tier_pct(uint32_t tier) {
    static const uint8_t k_tier_pct[Z52_H265_BITRATE_TIER_COUNT] = {
        100u, 60u, 45u, 30u, 20u
    };
    return (tier < Z52_H265_BITRATE_TIER_COUNT) ? (uint32_t)k_tier_pct[tier] : 100u;
}

uint32_t z52_h265_bitrate_step_from_tier(uint32_t tier) {
    if (tier >= Z52_H265_BITRATE_TIER_COUNT) {
        return Z52_H265_BITRATE_TIER_COUNT - 1u;
    }
    return (Z52_H265_BITRATE_TIER_COUNT - 1u) - tier;
}

uint32_t z52_h265_bitrate_tier_from_step(uint32_t step) {
    if (step >= Z52_H265_BITRATE_TIER_COUNT) {
        return Z52_H265_BITRATE_STOCK;
    }
    return (Z52_H265_BITRATE_TIER_COUNT - 1u) - step;
}

int z52_h265_bitrate_key_eligible(
    uint32_t k0, uint32_t k1, uint32_t k2, uint32_t lv_mode, uint32_t playback_mode) {
    /* Never touch MoviePlay decoder queries (LV_MODE == 11). */
    if (lv_mode == playback_mode) {
        return 0;
    }
    /* Match ONLY H.265 (k0 == 1), 8/10-bit (k1 <= 1), non-8K size classes (k2 in {0, 2, 3}). */
    if (k0 != 1u || k1 > 1u) {
        return 0;
    }
    if (k2 != 0u && k2 != 2u && k2 != 3u) {
        return 0;
    }
    return 1;
}

int z52_h265_bitrate_compute_row(
    const uint8_t row[Z52_H265_RATE_ROW_BYTES], uint32_t tier, uint32_t *out_bps) {
    if (!row || tier < 1u || tier >= Z52_H265_BITRATE_TIER_COUNT) {
        return 0;
    }

    uint32_t codec  = hb_rd_u32_le(row + Z52_H265_RATE_ROW_CODEC_OFF);
    uint16_t depth  = hb_rd_u16_le(row + Z52_H265_RATE_ROW_DEPTH_OFF);
    uint16_t width  = hb_rd_u16_le(row + Z52_H265_RATE_ROW_WIDTH_OFF);
    uint32_t height = hb_rd_u32_le(row + Z52_H265_RATE_ROW_HEIGHT_OFF);
    uint32_t orig   = hb_rd_u32_le(row + Z52_H265_RATE_ROW_BPS_OFF);

    if (codec != 1u) {
        return 0;
    }
    if (depth != 8u && depth != 10u) {
        return 0;
    }
    if (!((width == 3840u && (height == 2160u || height == 2560u)) ||
          (width == 1920u && height == 1080u))) {
        return 0;
    }
    if (orig < Z52_H265_BITRATE_BPS_MIN || orig > Z52_H265_BITRATE_BPS_MAX_IN) {
        return 0;
    }

    uint32_t share = z52_h265_bitrate_tier_pct(tier);
    if (share >= 100u) {
        return 0;
    }

    uint64_t scaled = ((uint64_t)orig * (uint64_t)share) / 100ULL;
    if (scaled < (uint64_t)Z52_H265_BITRATE_BPS_MIN ||
        scaled > (uint64_t)Z52_H265_BITRATE_BPS_MAX_OUT) {
        return 0;
    }

    if (out_bps) {
        *out_bps = (uint32_t)scaled;
    }
    return 1;
}

int z52_h265_bitrate_scale_row(
    uint8_t row[Z52_H265_RATE_ROW_BYTES], uint32_t tier, uint32_t *out_bps) {
    uint32_t scaled = 0u;
    if (!z52_h265_bitrate_compute_row(row, tier, &scaled)) {
        return 0;
    }
    hb_wr_u32_le(row + Z52_H265_RATE_ROW_BPS_OFF, scaled);
    if (out_bps) {
        *out_bps = scaled;
    }
    return 1;
}

void z52_h265_bitrate_eval_before(
    volatile z52_h265_bitrate_state_t *st,
    uint32_t cpu,
    int      armed,
    int      feat_enabled,
    uint32_t lv_mode,
    uint32_t playback_mode,
    int      key_ok,
    uint32_t k0,
    uint32_t k1,
    uint32_t k2,
    uint64_t dst_va,
    int      dst_ok) {
    if (!st || st->magic != Z52_H265_BITRATE_MAGIC) {
        return;
    }

    uint32_t slot = cpu & 3u;
    uint32_t tier = st->tier;
    uint32_t ok   = 0u;

    if (tier >= 1u &&
        tier < Z52_H265_BITRATE_TIER_COUNT &&
        armed != 0 &&
        feat_enabled != 0 &&
        key_ok != 0 &&
        dst_ok != 0 &&
        dst_va != 0ULL &&
        z52_h265_bitrate_key_eligible(k0, k1, k2, lv_mode, playback_mode)) {
        ok = 1u;
    }

    st->rate_match[slot]     = (uint8_t)ok;
    st->saved_rate_dst[slot] = ok ? dst_va : 0ULL;
}

int z52_h265_bitrate_eval_after(
    volatile z52_h265_bitrate_state_t *st,
    uint32_t cpu,
    int      armed,
    int      feat_enabled,
    uint8_t *dst_row,
    uint64_t expected_dst_va,
    uint32_t *out_bps) {
    if (!st || st->magic != Z52_H265_BITRATE_MAGIC) {
        return 0;
    }

    uint32_t slot = cpu & 3u;
    uint32_t ok   = st->rate_match[slot];
    uint64_t dst  = st->saved_rate_dst[slot];

    st->rate_match[slot]     = 0u;
    st->saved_rate_dst[slot] = 0ULL;

    if (ok == 0u || dst == 0ULL || !dst_row) {
        return 0;
    }
    if (expected_dst_va != 0ULL && dst != expected_dst_va) {
        return 0;
    }

    uint32_t tier = st->tier;
    if (tier < 1u ||
        tier >= Z52_H265_BITRATE_TIER_COUNT ||
        armed == 0 ||
        feat_enabled == 0) {
        return 0;
    }

    uint32_t scaled = 0u;
    if (!z52_h265_bitrate_scale_row(dst_row, tier, &scaled)) {
        return 0;
    }

    (void)__atomic_add_fetch(&st->rate_fixes, 1u, __ATOMIC_RELAXED);
    if (out_bps) {
        *out_bps = scaled;
    }
    return 1;
}

#ifndef Z52_H265_BITRATE_HOST_STANDALONE

#define Z52_H265_BITRATE_SYNC_DIV   32u

static inline uint32_t hb_dram_ok(uint64_t va, uint64_t len) {
    return z52_mem_to_pa((uintptr_t)va, (size_t)len) != 0ULL ? 1u : 0u;
}

static void hb_init_if_needed(volatile z52_h265_bitrate_state_t *st) {
    if (st->magic == Z52_H265_BITRATE_MAGIC &&
        st->version == Z52_H265_BITRATE_VERSION) {
        return;
    }

    z52_mem_zero_vol(st, sizeof(*st));
    st->version = Z52_H265_BITRATE_VERSION;
    st->tier = Z52_H265_BITRATE_STOCK;
    z52_mem_wmb();
    st->magic = Z52_H265_BITRATE_MAGIC;
}

static void hb_drop_pending_cfg(volatile z52_h265_bitrate_state_t *st) {
    st->cfg_pending       = 0u;
    st->cfg_pending_drive = 0u;
    st->cfg_pending_gen   = 0u;
}

static void hb_mark_pending_cfg(volatile z52_h265_bitrate_state_t *st) {
    char pdrv = '\0';
    uint32_t pgen = 0u;
    if (!z52_card_cfg_resolve_loader_vol(NULL, &pdrv, &pgen) ||
        pdrv == '\0' || pdrv == 'Q' || (pgen & 1u) == 0u) {
        hb_drop_pending_cfg(st);
        return;
    }
    st->cfg_pending_drive = (uint8_t)pdrv;
    st->cfg_pending_gen   = pgen;
    st->cfg_pending       = 1u;
}

/*
 * Synchronize SD-persisted tier from single-owner card_cfg (Z52/CFG0/1.BIN).
 * Zero SD I/O on fast path once synced for the active (drive, mount_gen); safe
 * across cardless boots, recording, card eject/swap, and corrupt/newer CFG
 * (never cross-card writes, never overwrites locked/corrupt CFG).
 */
static void hb_sync_card_cfg(volatile z52_h265_bitrate_state_t *st, int force_now) {
    if (st->cfg_pending != 0u) {
        char pdrv = (char)st->cfg_pending_drive;
        if (pdrv == '\0' || pdrv == 'Q' || (st->cfg_pending_gen & 1u) == 0u ||
            z52_fs_mount_gen(pdrv) != st->cfg_pending_gen) {
            hb_drop_pending_cfg(st);
            z52_mem_wmb();
        }
    }

    if (st->cfg_drive != 0u && st->cfg_loaded_gen != 0u &&
        z52_fs_mount_gen((char)st->cfg_drive) == st->cfg_loaded_gen) {
        if (st->cfg_pending == 0u || z52_fs_is_recording_active()) {
            return;
        }
    }

    if (!z52_fs_is_mounted()) {
        if (st->cfg_drive != 0u || st->cfg_loaded_gen != 0u || st->cfg_pending != 0u) {
            (void)z52_asset_cfg_ensure_loaded(z52_asset_svc_global(), NULL);
            st->cfg_drive      = 0u;
            st->cfg_loaded_gen = 0u;
            hb_drop_pending_cfg(st);
            z52_mem_wmb();
        }
        return;
    }

    if (z52_fs_is_recording_active()) {
        return;
    }

    if (!force_now && st->cfg_synced_once != 0u && st->cfg_loaded_gen == 0u) {
        uint8_t d = (uint8_t)(st->cfg_sync_div + 1u);
        if (d < Z52_H265_BITRATE_SYNC_DIV) {
            st->cfg_sync_div = d;
            return;
        }
        st->cfg_sync_div = 0u;
    }

    z52_asset_svc_ctx_t *svc = z52_asset_svc_global();
    int32_t lrc = z52_asset_cfg_ensure_loaded(svc, NULL);
    st->cfg_synced_once = 1u;
    if (lrc != Z52_ASSET_OK) {
        st->cfg_drive      = 0u;
        st->cfg_loaded_gen = 0u;
        if (lrc == Z52_ASSET_ERR_STALE_MOUNT) {
            hb_drop_pending_cfg(st);
        }
        z52_mem_wmb();
        return;
    }

#ifdef Z52_RAM_CARD_CFG_VA
    z52_card_cfg_ctx_t *cfg = z52_card_cfg_global();
    if (cfg && z52_asset_cfg_try_lock(svc)) {
        int      cfg_ok   = (cfg->magic == Z52_CARD_CFG_CTX_MAGIC) ? 1 : 0;
        uint8_t  cfg_drv  = cfg_ok ? cfg->drive : 0u;
        uint32_t cfg_gen  = cfg_ok ? cfg->bound_mount_gen : 0u;
        uint8_t  cfg_tier = cfg_ok ? z52_setting_get_h265_bitrate_tier(cfg) : Z52_H265_BITRATE_STOCK;
        z52_asset_cfg_unlock(svc);

        if (cfg_ok) {
            if (st->cfg_pending != 0u &&
                (cfg_drv != st->cfg_pending_drive || cfg_gen != st->cfg_pending_gen)) {
                hb_drop_pending_cfg(st);
            }

            if (st->cfg_pending != 0u) {
                uint8_t want = (st->tier < Z52_H265_BITRATE_TIER_COUNT)
                                   ? st->tier
                                   : Z52_H265_BITRATE_STOCK;
                int32_t crc = z52_asset_cfg_commit_u8(
                    svc, Z52_SET_ID_H265_BITRATE_TIER, want, NULL);
                if (crc != Z52_ASSET_ERR_RECORDING) {
                    hb_drop_pending_cfg(st);
                }
            } else {
                st->tier = (cfg_tier < Z52_H265_BITRATE_TIER_COUNT)
                               ? cfg_tier
                               : Z52_H265_BITRATE_STOCK;
            }

            if (st->tier != Z52_H265_BITRATE_STOCK) {
                z52_gate_arm_from_menu();
            }

            st->cfg_drive      = cfg_drv;
            st->cfg_loaded_gen = cfg_gen;
            z52_mem_wmb();
        }
    }
#endif
}

/* ---- Lifecycle & declarative ChoiceWidget callbacks ---- */

void z52_h265_bitrate_init(void) {
    hb_init_if_needed(z52_h265_bitrate_state());
}

void z52_h265_bitrate_tick(void) {
    volatile z52_h265_bitrate_state_t *st = z52_h265_bitrate_state();
    hb_init_if_needed(st);
    (void)z52_asset_cfg_flush_if_dirty(z52_asset_svc_global(), NULL);
    hb_sync_card_cfg(st, 0);
}

uint32_t z52_h265_bitrate_menu_get(void) {
    volatile z52_h265_bitrate_state_t *st = z52_h265_bitrate_state();
    hb_init_if_needed(st);
    hb_sync_card_cfg(st, 1);
    uint32_t t = st->tier;
    return (t < Z52_H265_BITRATE_TIER_COUNT) ? t : Z52_H265_BITRATE_STOCK;
}

int z52_h265_bitrate_menu_pick(uint32_t idx) {
    if (idx >= Z52_H265_BITRATE_TIER_COUNT) {
        return Z52_COMMIT_ERR_REJECTED;
    }

    volatile z52_h265_bitrate_state_t *st = z52_h265_bitrate_state();
    hb_init_if_needed(st);
    hb_sync_card_cfg(st, 1);

    st->tier = (uint8_t)idx;
    z52_mem_wmb();

    if (idx != Z52_H265_BITRATE_STOCK) {
        z52_gate_arm_from_menu();
    }

    z52_asset_svc_ctx_t *svc = z52_asset_svc_global();
    int32_t crc = z52_asset_cfg_commit_u8(
        svc, Z52_SET_ID_H265_BITRATE_TIER, (uint8_t)idx, NULL);
    if (crc == Z52_ASSET_OK) {
        hb_drop_pending_cfg(st);
#ifdef Z52_RAM_CARD_CFG_VA
        z52_card_cfg_ctx_t *cfg = z52_card_cfg_global();
        if (cfg && z52_asset_cfg_try_lock(svc)) {
            if (cfg->magic == Z52_CARD_CFG_CTX_MAGIC) {
                st->cfg_drive      = cfg->drive;
                st->cfg_loaded_gen = cfg->bound_mount_gen;
            }
            z52_asset_cfg_unlock(svc);
        }
#endif
        z52_mem_wmb();
        return Z52_COMMIT_OK;
    }
    if (crc == Z52_ASSET_ERR_RECORDING) {
        hb_mark_pending_cfg(st);
        z52_mem_wmb();
        return Z52_COMMIT_APPLIED_PENDING;
    }
    /* No card / QSD2 read-only / locked corrupt or newer CFG: applied in RAM for current session */
    return Z52_COMMIT_OK;
}

uint32_t z52_h265_bitrate_step_get(void) {
    return z52_h265_bitrate_step_from_tier(z52_h265_bitrate_menu_get());
}

int z52_h265_bitrate_step_set(uint32_t step) {
    if (step >= Z52_H265_BITRATE_TIER_COUNT) {
        return Z52_COMMIT_ERR_REJECTED;
    }
    return z52_h265_bitrate_menu_pick(z52_h265_bitrate_tier_from_step(step));
}

/* ---- Slot 77: H.265 rate-row selector (hv_rate_0..3) ---- */

void z52_h265_bitrate_rate_before(uint64_t *regs) {
    volatile z52_h265_bitrate_state_t *st = z52_h265_bitrate_state();
    if (st->magic != Z52_H265_BITRATE_MAGIC) {
        return;
    }

    uint32_t cpu    = (z52_rtos_cpu_id() & 3u);
    uint64_t key    = regs[0];
    uint64_t dst    = regs[1];
    int      key_ok = (int)hb_dram_ok(key, 16ULL);
    int      dst_ok = (int)hb_dram_ok(dst, Z52_H265_RATE_ROW_BYTES);
    uint32_t k0     = 0u;
    uint32_t k1     = 0u;
    uint32_t k2     = 0u;
    uint32_t lv_m   = 0u;

    if (key_ok && dst_ok) {
        lv_m = z52_mmio_rd32((uintptr_t)FW_OG_LV_MODE_VA);
        k0   = z52_mmio_rd32((uintptr_t)key);
        k1   = z52_mmio_rd32((uintptr_t)(key + 4ULL));
        k2   = z52_mmio_rd32((uintptr_t)(key + 8ULL));
    }

    z52_h265_bitrate_eval_before(
        st,
        cpu,
        z52_is_armed(),
        z52_feature_enabled(Z52_FEAT_H265_BITRATE),
        lv_m,
        FW_HV_LV_MODE_PLAYBACK,
        key_ok,
        k0,
        k1,
        k2,
        dst,
        dst_ok);
}

void z52_h265_bitrate_rate_after(uint64_t *regs) {
    (void)regs;

    volatile z52_h265_bitrate_state_t *st = z52_h265_bitrate_state();
    if (st->magic != Z52_H265_BITRATE_MAGIC) {
        return;
    }

    uint32_t cpu = (z52_rtos_cpu_id() & 3u);
    uint64_t dst = st->saved_rate_dst[cpu];

    if (st->rate_match[cpu] == 0u ||
        dst == 0ULL ||
        !hb_dram_ok(dst, Z52_H265_RATE_ROW_BYTES)) {
        st->rate_match[cpu]     = 0u;
        st->saved_rate_dst[cpu] = 0ULL;
        return;
    }

    uint8_t row_copy[Z52_H265_RATE_ROW_BYTES];
    z52_mem_copy_from_vol(row_copy, (const volatile void *)(uintptr_t)dst, sizeof(row_copy));

    uint32_t scaled_bps = 0u;
    if (z52_h265_bitrate_eval_after(
            st,
            cpu,
            z52_is_armed(),
            z52_feature_enabled(Z52_FEAT_H265_BITRATE),
            row_copy,
            dst,
            &scaled_bps)) {
        z52_mmio_wr32((uintptr_t)(dst + Z52_H265_RATE_ROW_BPS_OFF), scaled_bps);
        z52_mem_wmb();
    }
}

#endif /* !Z52_H265_BITRATE_HOST_STANDALONE */
