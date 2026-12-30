#include "shutter_sound.h"
#include "z52_asset_svc.h"
#include "z52_cam_state.h"
#include "z52_crc32.h"
#include "z52_file_browse.h"
#include "z52_i18n.h"
#include "z52_mem.h"
#include "z52_settings.h"
#include "z52_ui_kit.h"
#include "z52_wav_io.h"
#include "shutter_pcm.h"

_Static_assert(Z52_SHUTTER_PCM_BYTES <= Z52_SHUTTER_PCM_BUF_BYTES, "Preset PCM exceeds buffer");
_Static_assert(Z52_WAV_WORK_BYTES_MIN <= Z52_SHUTTER_WORK_BYTES, "WAV work window exceeds staging slice");

static const uint32_t k_shutter_hw_vol[Z52_SHUTTER_VOL_LEVEL_COUNT] = {
    2u, /* 0: Low  -> WM8962 table idx 9 */
    4u, /* 1: Med  -> WM8962 table idx 11 (default) */
    5u, /* 2: High -> WM8962 table idx 12 (max hardware level) */
};

static uint32_t z52_shutter_hw_vol_for_level(uint32_t level) {
    if (level >= Z52_SHUTTER_VOL_LEVEL_COUNT) {
        level = Z52_SHUTTER_VOL_DEFAULT;
    }
    return k_shutter_hw_vol[level];
}

static uint64_t z52_shutter_pcm_buf_va(volatile const z52_shutter_sound_ram_t *ram) {
    return (uint64_t)(uintptr_t)&ram->custom_pcm[0];
}

static uint64_t z52_shutter_silent_buf_va(volatile const z52_shutter_sound_ram_t *ram) {
    return (uint64_t)(uintptr_t)&ram->silent_pcm[0];
}

/* Copy .ZSM PCM payload into custom_pcm, automatically applying -6 dB attenuation
 * to legacy .ZSM files (without Z52_ZSM_FLAG_DSP_V2) exported at 98% full-scale. */
static void z52_shutter_copy_zsm_pcm(
    volatile z52_shutter_sound_ram_t *ram,
    const uint8_t                    *zsm_buf,
    const z52_zsm_header_t           *hdr,
    uint32_t                          pcm_bytes) {
    const uint8_t *src = zsm_buf + Z52_ZSM_HDR_SIZE;
    if (hdr && (hdr->flags & Z52_ZSM_FLAG_DSP_V2) != 0u) {
        z52_mem_copy_to_vol(&ram->custom_pcm[0], src, pcm_bytes);
        return;
    }
    volatile uint8_t *dst = &ram->custom_pcm[0];
    for (uint32_t off = 0u; off + 1u < pcm_bytes; off += 2u) {
        int16_t s   = (int16_t)((uint16_t)src[off] | ((uint16_t)src[off + 1u] << 8u));
        int16_t att = (int16_t)(s / 2);
        uint16_t u  = (uint16_t)att;
        dst[off]      = (uint8_t)(u & 0xFFu);
        dst[off + 1u] = (uint8_t)((u >> 8u) & 0xFFu);
    }
}

static int z52_shutter_should_suppress(volatile const z52_shutter_sound_ram_t *ram) {
    if (z52_cam_is_audio_busy()) return 1;
    if (z52_cam_is_silent_mode()) return 1;
    if (ram->mech_shutter_sound == 0u && !z52_cam_is_electronic_shutter()) return 1;
    return 0;
}

static void copy_str_vol(volatile char *dst, uint32_t cap, const char *src) {
    uint32_t i = 0u;
    if (src) {
        while (i + 1u < cap && src[i] != '\0') {
            dst[i] = src[i];
            i++;
        }
    }
    while (i < cap) dst[i++] = '\0';
}

static void z52_shutter_sound_init_if_needed(volatile z52_shutter_sound_ram_t *ram) {
    volatile z52_shutter_sound_state_t *st = &ram->state;
    if (st->magic == Z52_SHUTTER_MAGIC && st->version == Z52_SHUTTER_VERSION) {
        return;
    }
    st->version             = Z52_SHUTTER_VERSION;
    st->mode                = Z52_SHUTTER_MODE_STOCK;
    st->applied_mode        = Z52_SHUTTER_MODE_STOCK;
    st->apply_count         = 0u;
    st->restore_count       = 0u;
    st->active_pcm_crc32    = 0u;
    st->persist_loaded      = 0u;
    st->persist_saves       = 0u;
    st->slots_backed_up     = 0u;
    st->slots_redirected    = 0u;
    st->verify_div          = 0u;
    ram->saved_ctrl.valid        = 0u;
    ram->saved_ctrl.shutter_en   = 0u;
    ram->saved_ctrl.shutter_type = 0u;
    ram->saved_ctrl.shutter_vol  = 0u;
    for (uint32_t i = 0u; i < Z52_SHUTTER_SLOT_COUNT; i++) {
        ram->orig_slots[i].ptr      = 0ULL;
        ram->orig_slots[i].byte_len = 0u;
        ram->orig_slots[i].reserved = 0u;
    }
    ram->pending_slot       = Z52_SHUTTER_MODE_STOCK;
    ram->rescan_req         = 0u;
    ram->last_select_err    = Z52_ASSET_OK;
    ram->active_file_size   = 0u;
    copy_str_vol(ram->active_name, 24u, "");
    ram->vol_level          = Z52_SHUTTER_VOL_DEFAULT;
    ram->mech_shutter_sound = Z52_SHUTTER_MECH_DEFAULT;
    ram->cfg_drive          = 0u;
    ram->cfg_pending_mask   = 0u;
    ram->cfg_loaded_gen     = 0u;
    ram->cfg_sync_div       = 0u;
    ram->cfg_synced_once    = 0u;
    ram->cfg_pending_drive  = 0u;
    ram->rear_curtain_saved = 0u;
    ram->cfg_pending_gen    = 0u;
    ram->orig_rear_curtain_id = 0u;
    z52_mem_zero_vol(&ram->silent_pcm[0], Z52_SHUTTER_SILENT_PCM_BYTES);
    z52_mem_dcache_clean((const void *)(uintptr_t)&ram->silent_pcm[0], Z52_SHUTTER_SILENT_PCM_BYTES);
    ram->wav_scanned        = 0u;
    ram->wav_loaded_slot   = 0u;
    ram->active_pcm_bytes  = 0u;
    ram->managed_drive     = 0u;
    ram->active_drive      = 0u;
    ram->active_has_cid    = 0u;
    ram->recovery_state    = Z52_SHUTTER_REC_IDLE;
    ram->managed_mount_gen = 0u;
    ram->active_mount_gen  = 0u;
    ram->active_full_crc   = 0u;
    ram->snor_witness      = 0u;
    for (uint32_t i = 0u; i < 16u; i++) ram->active_cid[i] = 0u;
    copy_str_vol(ram->active_short, 8u, "");
    for (uint32_t i = 0u; i < Z52_SHUTTER_WAV_SLOTS; i++) {
        ram->wav_slots[i].present    = 0u;
        ram->wav_slots[i].drive      = 0u;
        ram->wav_slots[i].full_crc32 = 0u;
        ram->wav_slots[i].file_size  = 0u;
        copy_str_vol(ram->wav_slots[i].name, 24u, "");
        copy_str_vol(ram->wav_slots[i].short_name, 8u, "");
    }
    z52_mem_wmb();
    st->magic = Z52_SHUTTER_MAGIC;
}

/* ---- Managed Asset Service Spec Callbacks ---- */

static int shutter_is_slot_in_use_cb(uint32_t slot, char drive, void *feat_ctx) {
    (void)feat_ctx;
    volatile z52_shutter_sound_ram_t *ram = z52_shutter_sound_ram();
    if (ram->state.magic != Z52_SHUTTER_MAGIC || ram->state.version != Z52_SHUTTER_VERSION) return 0;
    char d = z52_browse_norm_drive(drive);
    if (d == '\0') return 0;
    return ((ram->state.mode == slot || ram->state.applied_mode == slot) &&
            ram->recovery_state == Z52_SHUTTER_REC_VERIFIED &&
            (char)ram->active_drive == d) ? 1 : 0;
}

static void shutter_fill_meta(
    const uint8_t *buf, uint32_t len, const z52_zsm_header_t *hdr, z52_asset_file_meta_t *out_meta) {
    if (!out_meta) return;
    z52_mem_zero(out_meta, sizeof(*out_meta));
    out_meta->file_size     = len;
    out_meta->full_crc32    = z52_crc32(buf, len);
    out_meta->header_crc32  = z52_crc32(buf, (len >= 64u) ? 64u : len);
    out_meta->payload_crc32 = hdr ? hdr->pcm_crc32 : 0u;
    if (hdr) {
        z52_ui_strlcpy(out_meta->name, hdr->name, sizeof(out_meta->name));
        z52_ui_strlcpy(out_meta->short_name, hdr->short_name, sizeof(out_meta->short_name));
    }
    out_meta->name_hash = z52_asset_compute_name_hash(out_meta->name, out_meta->short_name);
}

static int32_t shutter_build_candidate_cb(
    const z52_file_ref_t  *ref,
    uint32_t               slot,
    uint32_t               option_val,
    const z52_asset_io_t  *io,
    uint8_t               *work_buf,
    uint32_t               work_cap,
    uint32_t              *out_len,
    z52_asset_file_meta_t *out_meta,
    void                  *feat_ctx) {
    (void)slot;
    (void)option_val;
    (void)feat_ctx;
    z52_zsm_header_t hdr;
    int32_t rc = z52_wav_build_candidate(ref, io, work_buf, work_cap, out_len, &hdr);
    if (rc != Z52_ASSET_OK) return rc;
    shutter_fill_meta(work_buf, out_len ? *out_len : 0u, &hdr, out_meta);
    return Z52_ASSET_OK;
}

static int32_t shutter_validate_buf_cb(
    const uint8_t         *buf,
    uint32_t               len,
    uint32_t               expected_slot,
    z52_asset_file_meta_t *out_meta,
    void                  *feat_ctx) {
    (void)expected_slot;
    (void)feat_ctx;
    z52_zsm_header_t hdr;
    uint32_t pcm_bytes = 0u;
    int32_t rc = z52_zsm_validate_and_decode(buf, len, &hdr, &pcm_bytes);
    if (rc != Z52_ASSET_OK) return rc;
    if (pcm_bytes < 4u || pcm_bytes > Z52_SHUTTER_PCM_BUF_BYTES || (pcm_bytes & 3u) != 0u) {
        return Z52_ASSET_ERR_FORMAT;
    }
    shutter_fill_meta(buf, len, &hdr, out_meta);
    return Z52_ASSET_OK;
}

static const z52_asset_spec_t k_shutter_asset_spec = {
    .asset_class     = Z52_ASSET_CLASS_SHUTTER_SND,
    .slot_min        = Z52_SHUTTER_WAV_MIN,
    .slot_max        = Z52_SHUTTER_WAV_MAX,
    .cfg_key_id      = Z52_SET_ID_SHUTTER_SOUND_RECOVERY,
    .import_dir      = "IMPORT\\SOUND",
    .lib_dir         = "Z52\\LIB\\SOUND",
    .ext             = "ZSM",
    .is_slot_in_use  = shutter_is_slot_in_use_cb,
    .build_candidate = shutter_build_candidate_cb,
    .validate_buffer = shutter_validate_buf_cb,
    .on_committed    = NULL,
    .feat_ctx        = NULL,
};

static char shutter_pick_browse_drive(volatile z52_shutter_sound_ram_t *ram, uint32_t *out_gen) {
    if (out_gen) *out_gen = 0u;
    /* Honor explicit user-selected management volume first (without altering active_drive),
     * then fall back to active_drive, then first mounted drive. */
    char cand[2] = {
        (char)ram->managed_drive,
        (char)ram->active_drive,
    };
    for (uint32_t i = 0u; i < 2u; i++) {
        char d = z52_browse_norm_drive(cand[i]);
        if (d != '\0') {
            uint32_t g = z52_fs_mount_gen(d);
            if ((g & 1u) != 0u) {
                if (out_gen) *out_gen = g;
                return d;
            }
        }
    }
    char drives[4];
    uint32_t gens[4];
    uint32_t cnt = 0u;
    if (z52_browse_detect_drives(NULL, drives, gens, &cnt) == Z52_ASSET_OK && cnt > 0u) {
        if ((gens[0] & 1u) != 0u) {
            if (out_gen) *out_gen = gens[0];
            return drives[0];
        }
    }
    return '\0';
}

static void z52_shutter_scan_drive(volatile z52_shutter_sound_ram_t *ram, char drive, uint32_t mgen) {
    char d = z52_browse_norm_drive(drive);
    if (d == '\0' || (mgen & 1u) == 0u) {
        for (uint32_t i = 0u; i < Z52_SHUTTER_WAV_SLOTS; i++) {
            ram->wav_slots[i].present    = 0u;
            ram->wav_slots[i].drive      = 0u;
            ram->wav_slots[i].full_crc32 = 0u;
            ram->wav_slots[i].file_size  = 0u;
            copy_str_vol(ram->wav_slots[i].name, 24u, "");
            copy_str_vol(ram->wav_slots[i].short_name, 8u, "");
        }
        ram->managed_drive     = 0u;
        ram->managed_mount_gen = 0u;
        ram->wav_scanned       = 1u;
        ram->rescan_req        = 0u;
        z52_mem_wmb();
        return;
    }

    if (!z52_staging_try_acquire(Z52_STAGE_OWNER_SHUTTER)) return;
    /* Strictly use shared staging pool under Z52_STAGE_OWNER_SHUTTER: NEVER touches active custom_pcm! */
    uint8_t *work = z52_staging_pool_ptr();

    for (uint32_t s = Z52_SHUTTER_WAV_MIN; s <= Z52_SHUTTER_WAV_MAX; s++) {
        uint32_t idx = s - Z52_SHUTTER_WAV_MIN;
        if (z52_asset_is_slot_write_locked(z52_asset_svc_global(), Z52_ASSET_CLASS_SHUTTER_SND, s, d)) {
            continue;
        }
        uint32_t flen = 0u;
        z52_asset_file_meta_t meta;
        if (z52_asset_read_slot_file(
                &k_shutter_asset_spec, d, mgen, s, NULL,
                work, Z52_SHUTTER_WORK_BYTES, &flen, &meta) == Z52_ASSET_OK) {
            ram->wav_slots[idx].present    = 1u;
            ram->wav_slots[idx].drive      = (uint8_t)d;
            ram->wav_slots[idx].full_crc32 = meta.full_crc32;
            ram->wav_slots[idx].file_size  = meta.file_size;
            copy_str_vol(ram->wav_slots[idx].name, 24u, meta.name);
            copy_str_vol(ram->wav_slots[idx].short_name, 8u, meta.short_name);
        } else {
            ram->wav_slots[idx].present    = 0u;
            ram->wav_slots[idx].drive      = 0u;
            ram->wav_slots[idx].full_crc32 = 0u;
            ram->wav_slots[idx].file_size  = 0u;
            copy_str_vol(ram->wav_slots[idx].name, 24u, "");
            copy_str_vol(ram->wav_slots[idx].short_name, 8u, "");
        }
    }

    z52_staging_release(Z52_STAGE_OWNER_SHUTTER);
    ram->managed_drive     = (uint8_t)d;
    ram->managed_mount_gen = mgen;
    ram->wav_scanned       = 1u;
    ram->rescan_req        = 0u;
    z52_mem_wmb();
}

void z52_shutter_sound_sync_from_persist(void) {
    volatile z52_shutter_sound_ram_t *ram = z52_shutter_sound_ram();
    volatile z52_shutter_sound_state_t *st = &ram->state;
    z52_shutter_sound_init_if_needed(ram);
    if (st->persist_loaded) {
        return;
    }
    uint32_t mode = Z52_SHUTTER_MODE_STOCK;
    int rd = z52_setting_read_shutter_sound_mode(&mode);
    if (rd == Z52_SETTING_STATUS_VALID || rd == Z52_SETTING_STATUS_OUT_OF_RANGE) {
        st->persist_loaded = 1u;
        if (mode >= Z52_SHUTTER_WAV_MIN && mode <= Z52_SHUTTER_WAV_MAX) {
            /* Separate pending persisted user slot from active mode:
             * NEVER mark an unverified WAV slot active before identity verification! */
            st->mode            = Z52_SHUTTER_MODE_STOCK;
            ram->pending_slot   = mode;
            ram->recovery_state = Z52_SHUTTER_REC_PENDING;
            z52_gate_arm_from_menu();
        } else if (mode >= Z52_SHUTTER_MODE_LEICA && mode <= Z52_SHUTTER_MODE_FILM) {
            /* Built-in presets 1..3 have zero card dependency -> restore directly */
            st->mode            = mode;
            ram->pending_slot   = Z52_SHUTTER_MODE_STOCK;
            ram->recovery_state = Z52_SHUTTER_REC_IDLE;
            z52_gate_arm_from_menu();
        } else {
            /* OFF / Stock (or out-of-range fallback) -> restore directly */
            st->mode            = Z52_SHUTTER_MODE_STOCK;
            ram->pending_slot   = Z52_SHUTTER_MODE_STOCK;
            ram->recovery_state = Z52_SHUTTER_REC_IDLE;
        }
        uint32_t w = 0u;
        if (z52_setting_read_shutter_sound_witness(&w) == Z52_SETTING_STATUS_VALID) {
            ram->snor_witness = (uint8_t)(w & 3u);
        }
        z52_mem_wmb();
    }
}

static void shutter_drop_pending_cfg(volatile z52_shutter_sound_ram_t *ram) {
    ram->cfg_pending_mask  = 0u;
    ram->cfg_pending_drive = 0u;
    ram->cfg_pending_gen   = 0u;
}

static void shutter_mark_pending_cfg(volatile z52_shutter_sound_ram_t *ram, uint8_t bit) {
    char pdrv = '\0';
    uint32_t pgen = 0u;
    if (!z52_card_cfg_resolve_loader_vol(NULL, &pdrv, &pgen) ||
        pdrv == '\0' || pdrv == 'Q' || (pgen & 1u) == 0u) {
        shutter_drop_pending_cfg(ram);
        return;
    }
    if (ram->cfg_pending_mask != 0u &&
        (ram->cfg_pending_drive != (uint8_t)pdrv || ram->cfg_pending_gen != pgen)) {
        ram->cfg_pending_mask = 0u;
    }
    ram->cfg_pending_drive = (uint8_t)pdrv;
    ram->cfg_pending_gen   = pgen;
    ram->cfg_pending_mask |= bit;
}

/* Synchronize SD-persisted volume & mechanical-shutter switch from single-owner card_cfg.
 * Zero SD I/O on fast path once synced for the active (drive, mount_gen); safe on cardless,
 * recording, corrupt, or unsupported-version CFG (defaults preserved, never overwrites,
 * never cross-writes across card eject or card swap). */
static void z52_shutter_sync_card_cfg(volatile z52_shutter_sound_ram_t *ram, int force_now) {
    /* Drop any recording-deferred pending edits immediately if their bound card unmounted/swapped */
    if (ram->cfg_pending_mask != 0u) {
        char pdrv = (char)ram->cfg_pending_drive;
        if (pdrv == '\0' || pdrv == 'Q' || (ram->cfg_pending_gen & 1u) == 0u ||
            z52_fs_mount_gen(pdrv) != ram->cfg_pending_gen) {
            shutter_drop_pending_cfg(ram);
            z52_mem_wmb();
        }
    }

    if (ram->cfg_drive != 0u && ram->cfg_loaded_gen != 0u &&
        z52_fs_mount_gen((char)ram->cfg_drive) == ram->cfg_loaded_gen) {
        if (ram->cfg_pending_mask == 0u || z52_fs_is_recording_active()) {
            return;
        }
    }

    if (!z52_fs_is_mounted()) {
        if (ram->cfg_drive != 0u || ram->cfg_loaded_gen != 0u || ram->cfg_pending_mask != 0u) {
            (void)z52_asset_cfg_ensure_loaded(z52_asset_svc_global(), NULL);
            ram->cfg_drive      = 0u;
            ram->cfg_loaded_gen = 0u;
            shutter_drop_pending_cfg(ram);
            z52_mem_wmb();
        }
        return;
    }

    if (z52_fs_is_recording_active()) {
        return;
    }

    if (!force_now && ram->cfg_synced_once && ram->cfg_loaded_gen == 0u) {
        uint32_t d = ram->cfg_sync_div + 1u;
        if (d < Z52_SHUTTER_VERIFY_DIV) {
            ram->cfg_sync_div = d;
            return;
        }
        ram->cfg_sync_div = 0u;
    }

    z52_asset_svc_ctx_t *svc = z52_asset_svc_global();
    int32_t lrc = z52_asset_cfg_ensure_loaded(svc, NULL);
    ram->cfg_synced_once = 1u;
    if (lrc != Z52_ASSET_OK) {
        ram->cfg_drive      = 0u;
        ram->cfg_loaded_gen = 0u;
        if (lrc == Z52_ASSET_ERR_STALE_MOUNT) {
            shutter_drop_pending_cfg(ram);
        }
        z52_mem_wmb();
        return;
    }

#ifdef Z52_RAM_CARD_CFG_VA
    z52_card_cfg_ctx_t *cfg = z52_card_cfg_global();
    if (cfg && z52_asset_cfg_try_lock(svc)) {
        int      cfg_ok    = (cfg->magic == Z52_CARD_CFG_CTX_MAGIC) ? 1 : 0;
        uint8_t  cfg_drv   = cfg_ok ? cfg->drive : 0u;
        uint32_t cfg_gen   = cfg_ok ? cfg->bound_mount_gen : 0u;
        uint8_t  cfg_vol   = cfg_ok ? z52_setting_get_shutter_sound_vol(cfg) : Z52_SHUTTER_VOL_DEFAULT;
        uint8_t  cfg_mech  = cfg_ok ? z52_setting_get_shutter_mech_sound(cfg) : Z52_SHUTTER_MECH_DEFAULT;
        z52_asset_cfg_unlock(svc);

        if (cfg_ok) {
            if (ram->cfg_pending_mask != 0u &&
                (cfg_drv != ram->cfg_pending_drive || cfg_gen != ram->cfg_pending_gen)) {
                shutter_drop_pending_cfg(ram);
            }

            if ((ram->cfg_pending_mask & 1u) != 0u) {
                int32_t crc = z52_asset_cfg_commit_u8(
                    svc, Z52_SET_ID_SHUTTER_SOUND_VOL, ram->vol_level, NULL);
                if (crc != Z52_ASSET_ERR_RECORDING) {
                    ram->cfg_pending_mask &= (uint8_t)~1u;
                }
            } else {
                ram->vol_level = (cfg_vol < Z52_SHUTTER_VOL_LEVEL_COUNT) ? cfg_vol : Z52_SHUTTER_VOL_DEFAULT;
            }

            if ((ram->cfg_pending_mask & 2u) != 0u) {
                int32_t crc = z52_asset_cfg_commit_u8(
                    svc, Z52_SET_ID_SHUTTER_MECH_SOUND, ram->mech_shutter_sound, NULL);
                if (crc != Z52_ASSET_ERR_RECORDING) {
                    ram->cfg_pending_mask &= (uint8_t)~2u;
                }
            } else {
                ram->mech_shutter_sound = (cfg_mech <= 1u) ? cfg_mech : Z52_SHUTTER_MECH_DEFAULT;
            }

            if (ram->cfg_pending_mask == 0u) {
                shutter_drop_pending_cfg(ram);
            }
            ram->cfg_drive      = cfg_drv;
            ram->cfg_loaded_gen = cfg_gen;
            z52_mem_wmb();
        }
    }
#endif
}

static void z52_shutter_sync_slot_backups(volatile z52_shutter_sound_ram_t *ram) {
    volatile const z52_shutter_slot_desc_t *hw_slots =
        (volatile const z52_shutter_slot_desc_t *)(uintptr_t)Z52_SHUTTER_SLOTS_VA;
    uint64_t pcm_va    = z52_shutter_pcm_buf_va(ram);
    uint64_t silent_va = z52_shutter_silent_buf_va(ram);
    uint32_t mask = ram->state.slots_backed_up;
    for (uint32_t i = 0u; i < Z52_SHUTTER_SLOT_COUNT; i++) {
        uint64_t cur_ptr = hw_slots[i].ptr;
        uint32_t cur_len = hw_slots[i].byte_len;
        if (cur_ptr != 0ULL && cur_len > 0u && cur_ptr != pcm_va && cur_ptr != silent_va) {
            ram->orig_slots[i].ptr      = cur_ptr;
            ram->orig_slots[i].byte_len = cur_len;
            ram->orig_slots[i].reserved = hw_slots[i].reserved;
            mask |= (1u << i);
        }
    }
    if (mask != ram->state.slots_backed_up) {
        z52_mem_wmb();
        ram->state.slots_backed_up = mask;
    }
}

static void z52_shutter_redirect_dynamic_slots(volatile z52_shutter_sound_ram_t *ram) {
    volatile z52_shutter_slot_desc_t *hw_slots =
        (volatile z52_shutter_slot_desc_t *)(uintptr_t)Z52_SHUTTER_SLOTS_VA;
    uint64_t pcm_va    = z52_shutter_pcm_buf_va(ram);
    uint64_t silent_va = z52_shutter_silent_buf_va(ram);
    uint32_t pcm_len = ram->active_pcm_bytes;
    if (pcm_len == 0u || pcm_len > Z52_SHUTTER_PCM_BUF_BYTES) {
        pcm_len = Z52_SHUTTER_PCM_BYTES;
    }
    uint32_t redir_mask = 0u;
    for (uint32_t i = 0u; i < Z52_SHUTTER_SLOT_COUNT; i++) {
        if (i == Z52_SHUTTER_REAR_CURTAIN_SLOT) {
            /* Slot 2 (sound_id=2, slow-shutter rear curtain): silent 64 B skip to avoid double-play */
            hw_slots[i].ptr      = silent_va;
            hw_slots[i].byte_len = Z52_SHUTTER_SILENT_PCM_BYTES;
        } else {
            hw_slots[i].ptr      = pcm_va;
            hw_slots[i].byte_len = pcm_len;
        }
        redir_mask |= (1u << i);
    }
    ram->state.slots_redirected = redir_mask;
    volatile uint32_t *p_rear =
        (volatile uint32_t *)(uintptr_t)Z52_SHUTTER_REAR_CURTAIN_TBL_VA;
    if (!ram->rear_curtain_saved) {
        uint32_t orig_rear = *p_rear;
        if (orig_rear != 0u) {
            ram->orig_rear_curtain_id = orig_rear;
            ram->rear_curtain_saved   = 1u;
        }
    }
    if (*p_rear != 0u) {
        *p_rear = 0u;
    }
    z52_mem_wmb();
    z52_mem_dcache_clean((const void *)(uintptr_t)Z52_SHUTTER_REAR_CURTAIN_TBL_VA,
                         (uint32_t)sizeof(uint32_t));
    z52_mem_dcache_clean((const void *)(uintptr_t)Z52_SHUTTER_SLOTS_VA,
                         Z52_SHUTTER_SLOT_COUNT * (uint32_t)sizeof(z52_shutter_slot_desc_t));
}

static void z52_shutter_restore_dynamic_slots(volatile z52_shutter_sound_ram_t *ram) {
    if (ram->rear_curtain_saved != 0u) {
        volatile uint32_t *p_rear =
            (volatile uint32_t *)(uintptr_t)Z52_SHUTTER_REAR_CURTAIN_TBL_VA;
        *p_rear = ram->orig_rear_curtain_id;
        ram->rear_curtain_saved = 0u;
        z52_mem_wmb();
        z52_mem_dcache_clean((const void *)(uintptr_t)Z52_SHUTTER_REAR_CURTAIN_TBL_VA,
                             (uint32_t)sizeof(uint32_t));
    }
    uint32_t redir_mask = ram->state.slots_redirected;
    if (redir_mask == 0u) {
        return;
    }
    uint32_t backed_mask = ram->state.slots_backed_up;
    volatile z52_shutter_slot_desc_t *hw_slots =
        (volatile z52_shutter_slot_desc_t *)(uintptr_t)Z52_SHUTTER_SLOTS_VA;
    for (uint32_t i = 0u; i < Z52_SHUTTER_SLOT_COUNT; i++) {
        if (((redir_mask >> i) & 1u) == 0u) {
            continue;
        }
        if ((backed_mask >> i) & 1u) {
            hw_slots[i].ptr      = ram->orig_slots[i].ptr;
            hw_slots[i].byte_len = ram->orig_slots[i].byte_len;
        } else {
            hw_slots[i].ptr      = 0ULL;
            hw_slots[i].byte_len = 0u;
        }
    }
    ram->state.slots_redirected = 0u;
    z52_mem_wmb();
    z52_mem_dcache_clean((const void *)(uintptr_t)Z52_SHUTTER_SLOTS_VA,
                         Z52_SHUTTER_SLOT_COUNT * (uint32_t)sizeof(z52_shutter_slot_desc_t));
}

static void z52_shutter_sync_fw_controls(volatile z52_shutter_sound_ram_t *ram) {
    volatile uint32_t *p_en   = (volatile uint32_t *)(uintptr_t)Z52_SHUTTER_SND_EN_VA;
    volatile uint32_t *p_type = (volatile uint32_t *)(uintptr_t)Z52_SHUTTER_SND_TYPE_VA;
    volatile uint32_t *p_vol  = (volatile uint32_t *)(uintptr_t)Z52_SHUTTER_VOL_VA;

    if (z52_cam_is_audio_busy()) {
        if (*p_en != 0u) {
            *p_en = 0u;
            z52_mem_wmb();
        }
        return;
    }

    if (!ram->saved_ctrl.valid) {
        ram->saved_ctrl.shutter_en   = *p_en;
        ram->saved_ctrl.shutter_type = *p_type;
        ram->saved_ctrl.shutter_vol  = *p_vol;
        z52_mem_wmb();
        ram->saved_ctrl.valid = 1u;
    }

    if (z52_cam_is_silent_mode() ||
        (ram->mech_shutter_sound == 0u && !z52_cam_is_electronic_shutter())) {
        if (*p_en != 0u) {
            *p_en = 0u;
            z52_mem_wmb();
        }
        return;
    }

    uint32_t hw_vol = z52_shutter_hw_vol_for_level(ram->vol_level);
    if (*p_en != 1u) *p_en = 1u;
    if (*p_type != 0u) *p_type = 0u;
    if (*p_vol != hw_vol) *p_vol = hw_vol;
    z52_mem_wmb();
}

static void z52_shutter_restore_fw_controls(volatile z52_shutter_sound_ram_t *ram) {
    if (!ram->saved_ctrl.valid) return;
    volatile uint32_t *p_en   = (volatile uint32_t *)(uintptr_t)Z52_SHUTTER_SND_EN_VA;
    volatile uint32_t *p_type = (volatile uint32_t *)(uintptr_t)Z52_SHUTTER_SND_TYPE_VA;
    volatile uint32_t *p_vol  = (volatile uint32_t *)(uintptr_t)Z52_SHUTTER_VOL_VA;

    *p_en   = ram->saved_ctrl.shutter_en;
    *p_type = ram->saved_ctrl.shutter_type;
    *p_vol  = ram->saved_ctrl.shutter_vol;
    ram->saved_ctrl.valid = 0u;
    z52_mem_wmb();
}

static void z52_shutter_restore_stock(volatile z52_shutter_sound_ram_t *ram) {
    z52_shutter_restore_dynamic_slots(ram);
    z52_shutter_restore_fw_controls(ram);
    uint32_t clear_len = ram->active_pcm_bytes ? ram->active_pcm_bytes : Z52_SHUTTER_PCM_BYTES;
    if (clear_len > Z52_SHUTTER_PCM_BUF_BYTES) clear_len = Z52_SHUTTER_PCM_BUF_BYTES;
    z52_mem_zero_vol(&ram->custom_pcm[0], clear_len);
    ram->active_pcm_bytes = 0u;
    ram->state.active_pcm_crc32 = 0u;
}

static int z52_shutter_active_volume_alive(volatile const z52_shutter_sound_ram_t *ram) {
    char d = (char)ram->active_drive;
    if (d == '\0') return 0;
    uint32_t cur_gen = z52_fs_mount_gen(d);
    if (cur_gen != ram->active_mount_gen || (cur_gen & 1u) == 0u) return 0;
    if (ram->active_has_cid) {
        uint8_t cur_cid[16];
        if (!z52_browse_read_cid(NULL, d, cur_cid)) return 0;
        for (uint32_t i = 0u; i < 16u; i++) {
            if (cur_cid[i] != ram->active_cid[i]) return 0;
        }
    }
    return 1;
}

/* Real-time check for active verified WAV slot: immediately invalidates to RESELECT and restores
 * stock playback on live eject/card swap so UI/label/apply paths never suffer TOCTOU before tick(). */
static int z52_shutter_verify_active_or_invalidate(volatile z52_shutter_sound_ram_t *ram) {
    volatile z52_shutter_sound_state_t *st = &ram->state;
    if (st->mode < Z52_SHUTTER_WAV_MIN || st->mode > Z52_SHUTTER_WAV_MAX) {
        return 0;
    }
    if (ram->recovery_state != Z52_SHUTTER_REC_VERIFIED) {
        return 0;
    }
    if (!z52_shutter_active_volume_alive(ram)) {
        ram->pending_slot     = st->mode;
        st->mode              = Z52_SHUTTER_MODE_STOCK;
        ram->recovery_state   = Z52_SHUTTER_REC_RESELECT;
        ram->active_drive     = 0u;
        ram->active_mount_gen = 0u;
        ram->active_has_cid   = 0u;
        ram->active_full_crc  = 0u;
        ram->active_file_size = 0u;
        for (uint32_t i = 0u; i < 16u; i++) ram->active_cid[i] = 0u;
        copy_str_vol(ram->active_name, 24u, "");
        copy_str_vol(ram->active_short, 8u, "");
        ram->wav_loaded_slot  = 0u;
        ram->wav_scanned      = 0u;
        if (st->applied_mode != Z52_SHUTTER_MODE_STOCK) {
            z52_shutter_restore_stock(ram);
            st->applied_mode = Z52_SHUTTER_MODE_STOCK;
            st->restore_count++;
            st->verify_div = 0u;
        }
        z52_mem_wmb();
        return 0;
    }
    return 1;
}

static int z52_shutter_needs_reapply(volatile const z52_shutter_sound_ram_t *ram, uint32_t mode) {
    if (mode >= Z52_SHUTTER_MODE_LEICA && mode <= Z52_SHUTTER_MODE_FILM) {
        static const uint32_t k_probe_offs[8] = {
            0u, 64u, 512u, 1536u, 3072u, 4608u, 6144u, 7680u,
        };
        const uint8_t *pcm = k_z52_shutter_presets[mode - 1u];
        volatile const uint8_t *buf = &ram->custom_pcm[0];

        for (uint32_t k = 0u; k < 8u; k++) {
            uint32_t off = k_probe_offs[k];
            uint32_t exp = (uint32_t)pcm[off] |
                           ((uint32_t)pcm[off + 1u] << 8u) |
                           ((uint32_t)pcm[off + 2u] << 16u) |
                           ((uint32_t)pcm[off + 3u] << 24u);
            uint32_t got = *(volatile const uint32_t *)(uintptr_t)(buf + off);
            if (got != exp) return 1;
        }
    } else if (ram->wav_loaded_slot != mode || ram->active_pcm_bytes == 0u) {
        return 1;
    }

    volatile const z52_shutter_slot_desc_t *hw_slots =
        (volatile const z52_shutter_slot_desc_t *)(uintptr_t)Z52_SHUTTER_SLOTS_VA;
    uint64_t pcm_va       = z52_shutter_pcm_buf_va(ram);
    uint64_t silent_va    = z52_shutter_silent_buf_va(ram);
    uint32_t redir_mask   = ram->state.slots_redirected;
    uint32_t expected_len = ram->active_pcm_bytes ? ram->active_pcm_bytes : Z52_SHUTTER_PCM_BYTES;
    for (uint32_t i = 0u; i < Z52_SHUTTER_SLOT_COUNT; i++) {
        uint64_t exp_va  = (i == Z52_SHUTTER_REAR_CURTAIN_SLOT) ? silent_va : pcm_va;
        uint32_t exp_len = (i == Z52_SHUTTER_REAR_CURTAIN_SLOT) ? Z52_SHUTTER_SILENT_PCM_BYTES : expected_len;
        if (hw_slots[i].ptr != exp_va ||
            hw_slots[i].byte_len != exp_len ||
            ((redir_mask >> i) & 1u) == 0u) {
            return 1;
        }
    }
    if (*(volatile const uint32_t *)(uintptr_t)Z52_SHUTTER_REAR_CURTAIN_TBL_VA != 0u) {
        return 1;
    }
    return 0;
}

static int z52_shutter_apply_decoded_pcm(volatile z52_shutter_sound_ram_t *ram, uint32_t pcm_bytes) {
    if (pcm_bytes < 4u || pcm_bytes > Z52_SHUTTER_PCM_BUF_BYTES || (pcm_bytes & 3u) != 0u) return 0;
    ram->active_pcm_bytes = pcm_bytes;
    z52_mem_zero_vol(&ram->silent_pcm[0], Z52_SHUTTER_SILENT_PCM_BYTES);
    z52_mem_dcache_clean((const void *)(uintptr_t)&ram->silent_pcm[0], Z52_SHUTTER_SILENT_PCM_BYTES);
    z52_mem_dcache_clean((const void *)(uintptr_t)&ram->custom_pcm[0], pcm_bytes);
    z52_shutter_sync_slot_backups(ram);
    z52_shutter_redirect_dynamic_slots(ram);
    z52_shutter_sync_fw_controls(ram);
    ram->state.active_pcm_crc32 = z52_crc32((const void *)(uintptr_t)&ram->custom_pcm[0], pcm_bytes);
    return 1;
}

static int z52_shutter_apply_mode(volatile z52_shutter_sound_ram_t *ram, uint32_t mode) {
    uint32_t pcm_bytes = Z52_SHUTTER_PCM_BYTES;
    if (mode >= Z52_SHUTTER_MODE_LEICA && mode <= Z52_SHUTTER_MODE_FILM) {
        const uint8_t *pcm = k_z52_shutter_presets[mode - 1u];
        z52_mem_copy_to_vol(&ram->custom_pcm[0], pcm, Z52_SHUTTER_PCM_BYTES);
        ram->wav_loaded_slot = 0u;
    } else if (mode >= Z52_SHUTTER_WAV_MIN && mode <= Z52_SHUTTER_WAV_MAX) {
        /* Re-verify live volume (drive, mount_gen, 128-bit CID) BEFORE applying */
        if (!z52_shutter_verify_active_or_invalidate(ram)) return 0;
        if (ram->wav_loaded_slot == mode && ram->active_pcm_bytes > 0u &&
            ram->active_pcm_bytes <= Z52_SHUTTER_PCM_BUF_BYTES) {
            pcm_bytes = ram->active_pcm_bytes;
        } else {
            /* Delayed reload from SD: verify full identity (drive, mount_gen, 128-bit CID,
             * full_crc32, file_size, header + payload CRC32) in shared staging pool BEFORE
             * touching custom_pcm! */
            if (z52_fs_is_recording_active()) return 0;
            char drv = (char)ram->active_drive;
            if (z52_asset_is_slot_write_locked(
                    z52_asset_svc_global(), Z52_ASSET_CLASS_SHUTTER_SND, mode, drv)) {
                return 0;
            }
            if (!z52_staging_try_acquire(Z52_STAGE_OWNER_SHUTTER)) return 0;
            uint8_t *work = z52_staging_pool_ptr();
            uint32_t flen = 0u;
            z52_asset_file_meta_t meta;
            int ok = 0;
            if (z52_asset_read_slot_file(
                    &k_shutter_asset_spec, drv, ram->active_mount_gen,
                    mode, NULL, work, Z52_SHUTTER_WORK_BYTES, &flen, &meta) == Z52_ASSET_OK &&
                ram->active_full_crc != 0u && meta.full_crc32 == ram->active_full_crc &&
                ram->active_file_size != 0u && meta.file_size == ram->active_file_size &&
                flen == ram->active_file_size &&
                z52_shutter_active_volume_alive(ram)) {
                z52_zsm_header_t hdr;
                if (z52_zsm_validate_and_decode(work, flen, &hdr, &pcm_bytes) == Z52_ASSET_OK &&
                    pcm_bytes >= 4u && pcm_bytes <= Z52_SHUTTER_PCM_BUF_BYTES &&
                    (pcm_bytes & 3u) == 0u) {
                    z52_shutter_copy_zsm_pcm(ram, work, &hdr, pcm_bytes);
                    ram->wav_loaded_slot = mode;
                    ok = 1;
                }
            }
            z52_staging_release(Z52_STAGE_OWNER_SHUTTER);
            if (!ok) {
                /* File tampered / vanished / card changed during delayed load -> RESELECT */
                ram->pending_slot     = mode;
                ram->state.mode       = Z52_SHUTTER_MODE_STOCK;
                ram->recovery_state   = Z52_SHUTTER_REC_RESELECT;
                ram->active_drive     = 0u;
                ram->active_mount_gen = 0u;
                ram->active_has_cid   = 0u;
                ram->active_full_crc  = 0u;
                ram->active_file_size = 0u;
                for (uint32_t i = 0u; i < 16u; i++) ram->active_cid[i] = 0u;
                copy_str_vol(ram->active_name, 24u, "");
                copy_str_vol(ram->active_short, 8u, "");
                ram->wav_loaded_slot  = 0u;
                ram->wav_scanned      = 0u;
                if (ram->state.applied_mode != Z52_SHUTTER_MODE_STOCK) {
                    z52_shutter_restore_stock(ram);
                    ram->state.applied_mode = Z52_SHUTTER_MODE_STOCK;
                    ram->state.restore_count++;
                }
                z52_mem_wmb();
                return 0;
            }
        }
    } else {
        return 0;
    }
    return z52_shutter_apply_decoded_pcm(ram, pcm_bytes);
}

static void z52_shutter_try_recover(volatile z52_shutter_sound_ram_t *ram) {
    if (ram->recovery_state != Z52_SHUTTER_REC_PENDING) return;
    uint32_t slot = ram->pending_slot;
    if (slot < Z52_SHUTTER_WAV_MIN || slot > Z52_SHUTTER_WAV_MAX) {
        ram->pending_slot   = Z52_SHUTTER_MODE_STOCK;
        ram->recovery_state = Z52_SHUTTER_REC_IDLE;
        return;
    }
    if (z52_fs_is_recording_active()) return;
    if (!z52_staging_try_acquire(Z52_STAGE_OWNER_SHUTTER)) return;

    uint8_t *work = z52_staging_pool_ptr();
    char     rec_drv = '\0';
    uint32_t rec_gen = 0u;
    uint8_t  rec_cid[16];
    uint8_t  rec_has_cid = 0u;
    uint32_t rec_len = 0u;
    z52_asset_file_meta_t meta;

    uint8_t witness = ram->snor_witness;
    int32_t rrc = z52_asset_recover_selection(
        z52_asset_svc_global(), &k_shutter_asset_spec,
        slot, witness, NULL,
        work, Z52_SHUTTER_WORK_BYTES,
        &rec_drv, &rec_gen, rec_cid, &rec_has_cid, &rec_len, &meta);

    /* Abort publishing if MenuApp changed the selection while SD recovery was in flight. */
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    if (ram->recovery_state != Z52_SHUTTER_REC_PENDING ||
        ram->pending_slot != slot ||
        ram->snor_witness != witness ||
        ram->state.mode != Z52_SHUTTER_MODE_STOCK) {
        z52_staging_release(Z52_STAGE_OWNER_SHUTTER);
        return;
    }

    if (rrc == Z52_ASSET_RECOVER_OK) {
        uint32_t pcm_bytes = 0u;
        z52_zsm_header_t hdr;
        if (z52_zsm_validate_and_decode(work, rec_len, &hdr, &pcm_bytes) == Z52_ASSET_OK &&
            pcm_bytes >= 4u && pcm_bytes <= Z52_SHUTTER_PCM_BUF_BYTES &&
            (pcm_bytes & 3u) == 0u) {
            z52_shutter_copy_zsm_pcm(ram, work, &hdr, pcm_bytes);
            uint32_t widx = slot - Z52_SHUTTER_WAV_MIN;
            ram->wav_slots[widx].present    = 1u;
            ram->wav_slots[widx].drive      = (uint8_t)rec_drv;
            ram->wav_slots[widx].full_crc32 = meta.full_crc32;
            ram->wav_slots[widx].file_size  = meta.file_size;
            copy_str_vol(ram->wav_slots[widx].name, 24u, meta.name);
            copy_str_vol(ram->wav_slots[widx].short_name, 8u, meta.short_name);

            ram->state.mode        = slot;
            ram->pending_slot      = Z52_SHUTTER_MODE_STOCK;
            ram->wav_loaded_slot   = slot;
            ram->active_pcm_bytes  = pcm_bytes;
            ram->active_drive      = (uint8_t)rec_drv;
            ram->active_mount_gen  = rec_gen;
            ram->active_full_crc   = meta.full_crc32;
            ram->active_file_size  = meta.file_size;
            ram->active_has_cid    = rec_has_cid;
            for (uint32_t i = 0u; i < 16u; i++) ram->active_cid[i] = rec_has_cid ? rec_cid[i] : 0u;
            copy_str_vol(ram->active_name, 24u, meta.name);
            copy_str_vol(ram->active_short, 8u, meta.short_name);
            ram->managed_drive     = (uint8_t)rec_drv;
            ram->managed_mount_gen = rec_gen;
            ram->recovery_state    = Z52_SHUTTER_REC_VERIFIED;
        } else {
            ram->state.mode     = Z52_SHUTTER_MODE_STOCK;
            ram->recovery_state = Z52_SHUTTER_REC_RESELECT;
        }
    } else if (rrc == Z52_ASSET_RECOVER_RESELECT) {
        /* Unconfirmed / swapped card: keep pending_slot & SNOR untouched; mode stays STOCK! */
        ram->state.mode     = Z52_SHUTTER_MODE_STOCK;
        ram->recovery_state = Z52_SHUTTER_REC_RESELECT;
    }

    z52_staging_release(Z52_STAGE_OWNER_SHUTTER);
    z52_mem_wmb();
}

void z52_shutter_sound_tick(void) {
    volatile z52_shutter_sound_ram_t *ram = z52_shutter_sound_ram();
    volatile z52_shutter_sound_state_t *st = &ram->state;

    z52_shutter_sound_init_if_needed(ram);
    z52_shutter_sound_sync_from_persist();

    (void)z52_asset_cfg_flush_if_dirty(z52_asset_svc_global(), NULL);

    uint32_t target = Z52_SHUTTER_MODE_STOCK;
    if (z52_feature_enabled(Z52_FEAT_SHUTTER_SOUND)) {
        /* Consume deferred drive rescan requests safely when idle */
        if (ram->rescan_req != 0u && !z52_fs_is_recording_active()) {
            uint32_t rgen = 0u;
            char rdrv = shutter_pick_browse_drive(ram, &rgen);
            z52_shutter_scan_drive(ram, rdrv, rgen);
        }

        /* Attempt recovery of persisted user WAV slot (pending_slot isolated from active mode) */
        if (ram->recovery_state == Z52_SHUTTER_REC_PENDING &&
            st->mode == Z52_SHUTTER_MODE_STOCK) {
            z52_shutter_try_recover(ram);
        }

        uint32_t req = st->mode;
        if (req >= Z52_SHUTTER_MODE_LEICA && req <= Z52_SHUTTER_MODE_FILM) {
            ram->pending_slot   = Z52_SHUTTER_MODE_STOCK;
            ram->recovery_state = Z52_SHUTTER_REC_IDLE;
            target = req;
        } else if (req >= Z52_SHUTTER_WAV_MIN && req <= Z52_SHUTTER_WAV_MAX) {
            if (z52_shutter_verify_active_or_invalidate(ram)) {
                target = req;
            }
        } else {
            if (ram->recovery_state == Z52_SHUTTER_REC_VERIFIED) {
                ram->recovery_state = Z52_SHUTTER_REC_IDLE;
            }
        }
    }

    /* Sync SD-persisted volume & mechanical-shutter switch only when active or pending flush
     * (zero SD I/O on cold-boot LiveView ticks while shutter_sound is OFF). */
    if (target != Z52_SHUTTER_MODE_STOCK || ram->cfg_pending_mask != 0u) {
        z52_shutter_sync_card_cfg(ram, 0);
    }

    if (target != st->applied_mode) {
        if (target == Z52_SHUTTER_MODE_STOCK) {
            z52_shutter_restore_stock(ram);
            ram->wav_loaded_slot = 0u;
            st->applied_mode = Z52_SHUTTER_MODE_STOCK;
            st->restore_count++;
        } else if (target >= Z52_SHUTTER_WAV_MIN && z52_fs_is_recording_active()) {
            /* Defer SD .ZSM load until movie recording stops. */
        } else if (z52_shutter_apply_mode(ram, target)) {
            st->applied_mode = target;
            st->apply_count++;
        }
        st->verify_div = 0u;
        z52_mem_wmb();
    } else if (target != Z52_SHUTTER_MODE_STOCK) {
        int suppress = z52_shutter_should_suppress(ram);
        uint32_t cur_en   = *(volatile const uint32_t *)(uintptr_t)Z52_SHUTTER_SND_EN_VA;
        uint32_t cur_type = *(volatile const uint32_t *)(uintptr_t)Z52_SHUTTER_SND_TYPE_VA;
        uint32_t cur_vol  = *(volatile const uint32_t *)(uintptr_t)Z52_SHUTTER_VOL_VA;
        uint32_t want_vol = z52_shutter_hw_vol_for_level(ram->vol_level);
        if ((suppress && cur_en != 0u) ||
            (!suppress && (cur_en == 0u || cur_type != 0u || cur_vol != want_vol))) {
            z52_shutter_sync_fw_controls(ram);
        }

        uint32_t div = st->verify_div + 1u;
        if (div >= Z52_SHUTTER_VERIFY_DIV) {
            st->verify_div = 0u;
            if (z52_shutter_needs_reapply(ram, target)) {
                if (z52_shutter_apply_mode(ram, target)) {
                    st->apply_count++;
                    z52_mem_wmb();
                }
            } else {
                z52_shutter_sync_fw_controls(ram);
            }
        } else {
            st->verify_div = div;
        }
    }
}

/* ---- 16-slot selector & unified Panel callbacks ---- */

int z52_shutter_sound_pick_slot(uint32_t mode) {
    volatile z52_shutter_sound_ram_t *ram = z52_shutter_sound_ram();
    volatile z52_shutter_sound_state_t *st = &ram->state;
    z52_shutter_sound_init_if_needed(ram);
    z52_shutter_sound_sync_from_persist();

    if (mode > Z52_SHUTTER_MODE_MAX) {
        ram->last_select_err = Z52_ASSET_ERR_ARG;
        return Z52_COMMIT_ERR_REJECTED;
    }

    if (mode <= Z52_SHUTTER_MODE_FILM) {
        st->persist_loaded    = 1u;
        st->mode              = mode;
        ram->pending_slot     = Z52_SHUTTER_MODE_STOCK;
        ram->active_drive     = 0u;
        ram->active_mount_gen = 0u;
        ram->active_has_cid   = 0u;
        ram->active_full_crc  = 0u;
        ram->active_file_size = 0u;
        for (uint32_t i = 0u; i < 16u; i++) ram->active_cid[i] = 0u;
        copy_str_vol(ram->active_name, 24u, "");
        copy_str_vol(ram->active_short, 8u, "");
        ram->snor_witness     = 0u;
        ram->recovery_state   = Z52_SHUTTER_REC_IDLE;
        ram->last_select_err  = Z52_ASSET_OK;
        z52_mem_wmb();

        if (mode != Z52_SHUTTER_MODE_STOCK) z52_gate_arm_from_menu();
        (void)z52_asset_clear_selection(z52_asset_svc_global(), &k_shutter_asset_spec, NULL);
        (void)z52_setting_set_shutter_sound_witness(0u);
        (void)z52_setting_set_shutter_sound_mode(mode);
        st->persist_saves++;
        z52_shutter_sound_tick();
        return Z52_COMMIT_OK;
    }

    uint32_t widx = mode - Z52_SHUTTER_WAV_MIN;
    if (!ram->wav_slots[widx].present) {
        ram->last_select_err = Z52_ASSET_ERR_NOT_FOUND;
        return Z52_COMMIT_ERR_REJECTED;
    }

    char drive = (char)ram->wav_slots[widx].drive;
    uint32_t cur_gen = (drive != '\0') ? z52_fs_mount_gen(drive) : 0u;
    if (drive == '\0' || (cur_gen & 1u) == 0u ||
        (drive == (char)ram->managed_drive && ram->managed_mount_gen != 0u &&
         cur_gen != ram->managed_mount_gen)) {
        ram->last_select_err = Z52_ASSET_ERR_STALE_MOUNT;
        return Z52_COMMIT_ERR_REJECTED;
    }
    if (z52_asset_is_slot_write_locked(z52_asset_svc_global(), Z52_ASSET_CLASS_SHUTTER_SND, mode, drive)) {
        ram->last_select_err = Z52_ASSET_ERR_BUSY;
        return Z52_COMMIT_ERR_REJECTED;
    }

    if (!z52_staging_try_acquire(Z52_STAGE_OWNER_SHUTTER)) {
        ram->last_select_err = Z52_ASSET_ERR_BUSY;
        return Z52_COMMIT_ERR_REJECTED;
    }
    /* Strictly use shared staging pool under Z52_STAGE_OWNER_SHUTTER: NEVER clobbers live custom_pcm! */
    uint8_t *work = z52_staging_pool_ptr();
    uint32_t pre_len = 0u;
    z52_asset_file_meta_t pre_meta;

    /* 1. Read & validate slot file + CRC/size identity + .ZSM payload BEFORE touching Z52/WL.CFG
     *    or active playback buffer custom_pcm! */
    int32_t rrc = z52_asset_read_slot_file(
        &k_shutter_asset_spec, drive, cur_gen, mode, NULL,
        work, Z52_SHUTTER_WORK_BYTES, &pre_len, &pre_meta);
    if (rrc != Z52_ASSET_OK) {
        z52_staging_release(Z52_STAGE_OWNER_SHUTTER);
        ram->last_select_err = rrc;
        return Z52_COMMIT_ERR_REJECTED;
    }
    if (ram->wav_slots[widx].full_crc32 != 0u &&
        (pre_meta.full_crc32 != ram->wav_slots[widx].full_crc32 ||
         pre_meta.file_size != ram->wav_slots[widx].file_size)) {
        z52_staging_release(Z52_STAGE_OWNER_SHUTTER);
        ram->rescan_req      = 1u;
        ram->last_select_err = Z52_ASSET_ERR_SLOT_CHANGED;
        return Z52_COMMIT_ERR_REJECTED;
    }
    uint32_t pre_pcm_bytes = 0u;
    if (z52_zsm_validate_and_decode(work, pre_len, NULL, &pre_pcm_bytes) != Z52_ASSET_OK ||
        pre_pcm_bytes < 4u || pre_pcm_bytes > Z52_SHUTTER_PCM_BUF_BYTES ||
        (pre_pcm_bytes & 3u) != 0u) {
        z52_staging_release(Z52_STAGE_OWNER_SHUTTER);
        ram->last_select_err = Z52_ASSET_ERR_FORMAT;
        return Z52_COMMIT_ERR_REJECTED;
    }

    /* 2. All format/identity checks passed -> persist recovery selection to Z52/WL.CFG */
    uint8_t new_witness = 0u;
    z52_asset_file_meta_t meta;
    z52_asset_recovery_rec_t rec;

    int32_t crc = z52_asset_confirm_selection(
        z52_asset_svc_global(), &k_shutter_asset_spec,
        drive, cur_gen, mode, ram->snor_witness, NULL,
        work, Z52_SHUTTER_WORK_BYTES, &new_witness, &meta, &rec);
    if (crc != Z52_ASSET_SEL_OK && crc != Z52_ASSET_SEL_PENDING_CFG) {
        z52_staging_release(Z52_STAGE_OWNER_SHUTTER);
        ram->last_select_err = crc;
        return Z52_COMMIT_ERR_REJECTED;
    }
    uint32_t pcm_bytes = 0u;
    z52_zsm_header_t hdr;
    if (meta.full_crc32 != pre_meta.full_crc32 || meta.file_size != pre_meta.file_size ||
        z52_zsm_validate_and_decode(work, meta.file_size, &hdr, &pcm_bytes) != Z52_ASSET_OK ||
        pcm_bytes < 4u || pcm_bytes > Z52_SHUTTER_PCM_BUF_BYTES ||
        (pcm_bytes & 3u) != 0u) {
        z52_staging_release(Z52_STAGE_OWNER_SHUTTER);
        ram->rescan_req      = 1u;
        ram->last_select_err = Z52_ASSET_ERR_SLOT_CHANGED;
        return Z52_COMMIT_ERR_REJECTED;
    }

    /* 3. Safe to switch active playback buffer custom_pcm & publish new active identity */
    z52_shutter_copy_zsm_pcm(ram, work, &hdr, pcm_bytes);
    z52_staging_release(Z52_STAGE_OWNER_SHUTTER);

    st->persist_loaded              = 1u;
    st->mode                        = mode;
    ram->pending_slot               = Z52_SHUTTER_MODE_STOCK;
    ram->snor_witness               = new_witness;
    ram->active_drive               = (uint8_t)drive;
    ram->active_mount_gen           = cur_gen;
    ram->managed_drive              = (uint8_t)drive;
    ram->managed_mount_gen          = cur_gen;
    ram->active_full_crc            = meta.full_crc32;
    ram->active_file_size           = meta.file_size;
    ram->active_has_cid             = (rec.flags & Z52_ASSET_REC_F_HAS_CID) ? 1u : 0u;
    for (uint32_t i = 0u; i < 16u; i++) ram->active_cid[i] = rec.cid[i];
    copy_str_vol(ram->active_name, 24u, meta.name);
    copy_str_vol(ram->active_short, 8u, meta.short_name);
    ram->recovery_state             = Z52_SHUTTER_REC_VERIFIED;
    ram->wav_loaded_slot            = mode;
    ram->active_pcm_bytes           = pcm_bytes;
    ram->wav_slots[widx].full_crc32 = meta.full_crc32;
    ram->wav_slots[widx].file_size  = meta.file_size;
    ram->wav_slots[widx].drive      = (uint8_t)drive;
    copy_str_vol(ram->wav_slots[widx].name, 24u, meta.name);
    copy_str_vol(ram->wav_slots[widx].short_name, 8u, meta.short_name);
    ram->last_select_err            = Z52_ASSET_OK;
    z52_mem_wmb();

    z52_gate_arm_from_menu();
    if (z52_feature_enabled(Z52_FEAT_SHUTTER_SOUND) &&
        z52_shutter_apply_decoded_pcm(ram, pcm_bytes)) {
        st->applied_mode = mode;
        st->apply_count++;
        st->verify_div = 0u;
        z52_mem_wmb();
    }
    (void)z52_setting_set_shutter_sound_witness((uint32_t)new_witness);
    (void)z52_setting_set_shutter_sound_mode(mode);
    st->persist_saves++;
    z52_shutter_sound_tick();
    return Z52_COMMIT_OK;
}

static uint32_t shutter_pager_get_active(void) {
    volatile z52_shutter_sound_ram_t *ram = z52_shutter_sound_ram();
    z52_shutter_sound_init_if_needed(ram);
    z52_shutter_sound_sync_from_persist();
    (void)z52_shutter_verify_active_or_invalidate(ram);
    uint32_t m = ram->state.mode;
    if (m >= Z52_SHUTTER_WAV_MIN) {
        if (ram->recovery_state != Z52_SHUTTER_REC_VERIFIED) return Z52_SHUTTER_MODE_STOCK;
        if (ram->managed_drive != 0u && ram->active_drive != ram->managed_drive) return Z52_SHUTTER_MODE_STOCK;
    }
    return (m <= Z52_SHUTTER_MODE_MAX) ? m : Z52_SHUTTER_MODE_STOCK;
}

static void shutter_pager_format_item(uint32_t item_idx, char *out, uint32_t cap) {
    if (item_idx == 0u) {
        z52_ui_strlcpy(out, (z52_ui_effective_lang() == FW_LANG_ZH) ? "关闭" : "OFF", cap);
        return;
    }
    if (item_idx == 1u) { z52_ui_strlcpy(out, "01: Leica M", cap); return; }
    if (item_idx == 2u) {
        z52_ui_strlcpy(out, "02: Mech DSLR", cap);
        return;
    }
    if (item_idx == 3u) { z52_ui_strlcpy(out, "03: Film Click", cap); return; }
    volatile z52_shutter_sound_ram_t *ram = z52_shutter_sound_ram();
    char num[8];
    z52_ui_fmt_u32(num, sizeof(num), item_idx, 2u);
    z52_ui_strlcpy(out, num, cap);
    z52_ui_strlcat(out, ": ", cap);
    if (item_idx >= Z52_SHUTTER_WAV_MIN && item_idx <= Z52_SHUTTER_WAV_MAX) {
        uint32_t idx = item_idx - Z52_SHUTTER_WAV_MIN;
        if (ram->wav_slots[idx].present && ram->wav_slots[idx].name[0] != '\0') {
            char tmp[24];
            for (uint32_t k = 0u; k < 24u; k++) tmp[k] = ram->wav_slots[idx].name[k];
            tmp[23] = '\0';
            z52_ui_strlcat(out, tmp, cap);
            return;
        }
    }
    out[0] = 0;
}

static const z52_ui_pager_desc_t k_shutter_pager = {
    .total_items = Z52_SHUTTER_MODE_MAX + 1u,
    .get_active  = shutter_pager_get_active,
    .on_select   = z52_shutter_sound_pick_slot,
    .format_item = shutter_pager_format_item,
};

uint32_t z52_shutter_sound_menu_get(void) {
    return shutter_pager_get_active();
}

void z52_shutter_sound_menu_open(void) {
    volatile z52_shutter_sound_ram_t *ram = z52_shutter_sound_ram();
    z52_shutter_sound_init_if_needed(ram);
    z52_shutter_sound_sync_from_persist();
    z52_shutter_sync_card_cfg(ram, 1);
    (void)z52_shutter_verify_active_or_invalidate(ram);
    uint32_t mgen = 0u;
    char drv = shutter_pick_browse_drive(ram, &mgen);
    z52_shutter_scan_drive(ram, drv, mgen);
    z52_ui_pager_open(&k_shutter_pager);
}

uint32_t z52_shutter_sound_vol_get(void) {
    volatile z52_shutter_sound_ram_t *ram = z52_shutter_sound_ram();
    z52_shutter_sound_init_if_needed(ram);
    z52_shutter_sync_card_cfg(ram, 1);
    uint32_t v = ram->vol_level;
    return (v < Z52_SHUTTER_VOL_LEVEL_COUNT) ? v : Z52_SHUTTER_VOL_DEFAULT;
}

int z52_shutter_sound_vol_set(uint32_t level) {
    if (level >= Z52_SHUTTER_VOL_LEVEL_COUNT) {
        return Z52_COMMIT_ERR_REJECTED;
    }
    volatile z52_shutter_sound_ram_t *ram = z52_shutter_sound_ram();
    z52_shutter_sound_init_if_needed(ram);
    z52_shutter_sync_card_cfg(ram, 1);
    ram->vol_level = (uint8_t)level;
    z52_mem_wmb();

    if (ram->state.applied_mode != Z52_SHUTTER_MODE_STOCK) {
        z52_shutter_sync_fw_controls(ram);
    }

    int32_t crc = z52_asset_cfg_commit_u8(
        z52_asset_svc_global(), Z52_SET_ID_SHUTTER_SOUND_VOL, (uint8_t)level, NULL);
    if (crc == Z52_ASSET_OK) {
        ram->cfg_pending_mask &= (uint8_t)~1u;
        if (ram->cfg_pending_mask == 0u) {
            shutter_drop_pending_cfg(ram);
        }
#ifdef Z52_RAM_CARD_CFG_VA
        z52_card_cfg_ctx_t *cfg = z52_card_cfg_global();
        if (cfg && cfg->magic == Z52_CARD_CFG_CTX_MAGIC) {
            ram->cfg_drive      = cfg->drive;
            ram->cfg_loaded_gen = cfg->bound_mount_gen;
        }
#endif
        z52_mem_wmb();
        return Z52_COMMIT_OK;
    }
    if (crc == Z52_ASSET_ERR_RECORDING) {
        if (ram->cfg_loaded_gen == 0u) {
            shutter_mark_pending_cfg(ram, 1u);
        }
        z52_mem_wmb();
        return Z52_COMMIT_APPLIED_PENDING;
    }
    /* No card / read-only QSD2 / locked corrupt or newer CFG: applied in RAM for current session */
    return Z52_COMMIT_OK;
}

uint32_t z52_shutter_sound_mech_get(void) {
    volatile z52_shutter_sound_ram_t *ram = z52_shutter_sound_ram();
    z52_shutter_sound_init_if_needed(ram);
    z52_shutter_sync_card_cfg(ram, 1);
    return (ram->mech_shutter_sound != 0u) ? 1u : 0u;
}

int z52_shutter_sound_mech_set(uint32_t enabled) {
    if (enabled > 1u) {
        return Z52_COMMIT_ERR_REJECTED;
    }
    volatile z52_shutter_sound_ram_t *ram = z52_shutter_sound_ram();
    z52_shutter_sound_init_if_needed(ram);
    z52_shutter_sync_card_cfg(ram, 1);
    ram->mech_shutter_sound = (uint8_t)enabled;
    z52_mem_wmb();

    if (ram->state.applied_mode != Z52_SHUTTER_MODE_STOCK) {
        z52_shutter_sync_fw_controls(ram);
    }

    int32_t crc = z52_asset_cfg_commit_u8(
        z52_asset_svc_global(), Z52_SET_ID_SHUTTER_MECH_SOUND, (uint8_t)enabled, NULL);
    if (crc == Z52_ASSET_OK) {
        ram->cfg_pending_mask &= (uint8_t)~2u;
        if (ram->cfg_pending_mask == 0u) {
            shutter_drop_pending_cfg(ram);
        }
#ifdef Z52_RAM_CARD_CFG_VA
        z52_card_cfg_ctx_t *cfg = z52_card_cfg_global();
        if (cfg && cfg->magic == Z52_CARD_CFG_CTX_MAGIC) {
            ram->cfg_drive      = cfg->drive;
            ram->cfg_loaded_gen = cfg->bound_mount_gen;
        }
#endif
        z52_mem_wmb();
        return Z52_COMMIT_OK;
    }
    if (crc == Z52_ASSET_ERR_RECORDING) {
        if (ram->cfg_loaded_gen == 0u) {
            shutter_mark_pending_cfg(ram, 2u);
        }
        z52_mem_wmb();
        return Z52_COMMIT_APPLIED_PENDING;
    }
    return Z52_COMMIT_OK;
}

int z52_shutter_sound_select_slot(uint32_t row) {
    z52_ui_shared_ram_t *r = z52_ui_ram();
    if (r->pager_owner != &k_shutter_pager || row >= r->count) {
        volatile z52_shutter_sound_ram_t *ram = z52_shutter_sound_ram();
        z52_shutter_sound_init_if_needed(ram);
        ram->last_select_err = Z52_ASSET_ERR_NOT_FOUND;
        return Z52_COMMIT_ERR_REJECTED;
    }
    return z52_ui_pager_pick(&k_shutter_pager, row);
}

const char *z52_shutter_sound_menu_option_label(uint32_t row) {
    return z52_ui_pager_row_label(&k_shutter_pager, row);
}

/* Selector subpage footer showing active browse volume tag (e.g. "A 卡" / "Card A"). */
const char *z52_shutter_sound_select_subtitle(uint32_t lang, char *buf, uint32_t cap) {
    if (!buf || cap == 0u) return "";
    volatile z52_shutter_sound_ram_t *ram = z52_shutter_sound_ram();
    z52_shutter_sound_init_if_needed(ram);
    char d = z52_browse_norm_drive((char)ram->managed_drive);
    if (d == '\0') {
        buf[0] = '\0';
        return buf;
    }
    z52_ui_format_drive_tag(d, lang, buf, cap);
    return buf;
}

/* Parent Camera Sounds menu right-column short badge:
 * Unverified/pending/stale user slots uniformly prompt "重选"/"Resel". */
const char *z52_shutter_sound_menu_short_label(uint32_t idx) {
    (void)idx;
    volatile z52_shutter_sound_ram_t *ram = z52_shutter_sound_ram();
    z52_shutter_sound_init_if_needed(ram);
    z52_shutter_sound_sync_from_persist();
    (void)z52_shutter_verify_active_or_invalidate(ram);
    uint32_t lang = z52_ui_effective_lang();
    if (ram->recovery_state == Z52_SHUTTER_REC_RESELECT ||
        ram->recovery_state == Z52_SHUTTER_REC_PENDING) {
        return (lang == FW_LANG_ZH) ? "重选" : "Resel";
    }
    uint32_t m = ram->state.mode;
    if (m == Z52_SHUTTER_MODE_STOCK) return (lang == FW_LANG_ZH) ? "关" : "OFF";
    if (m == Z52_SHUTTER_MODE_LEICA) return "Leica";
    if (m == Z52_SHUTTER_MODE_DSLR)  return "DSLR";
    if (m == Z52_SHUTTER_MODE_FILM)  return "Film";
    if (ram->recovery_state != Z52_SHUTTER_REC_VERIFIED) {
        return (lang == FW_LANG_ZH) ? "关" : "OFF";
    }
    if (m >= Z52_SHUTTER_WAV_MIN && m <= Z52_SHUTTER_WAV_MAX) {
        if (ram->active_short[0] != '\0') {
            return (const char *)(uintptr_t)&ram->active_short[0];
        }
        char *out = z52_ui_ram()->value_buf;
        uint32_t cap = (uint32_t)sizeof(z52_ui_ram()->value_buf);
        char num[8];
        z52_ui_strlcpy(out, "S", cap);
        z52_ui_fmt_u32(num, sizeof(num), m, 2u);
        z52_ui_strlcat(out, num, cap);
        return out;
    }
    return "WAV";
}

/* Panel Row 0 ("Current Sound" / "当前音效") right-column value:
 * "OFF"/"关闭", preset name, "Resel"/"重选" when pending/reselect, or "S04 <name>". */
const char *z52_shutter_sound_panel_current_label(uint32_t lang, char *buf, uint32_t cap) {
    if (!buf || cap == 0u) return "";
    volatile z52_shutter_sound_ram_t *ram = z52_shutter_sound_ram();
    z52_shutter_sound_init_if_needed(ram);
    z52_shutter_sound_sync_from_persist();
    (void)z52_shutter_verify_active_or_invalidate(ram);

    if (ram->recovery_state == Z52_SHUTTER_REC_RESELECT ||
        ram->recovery_state == Z52_SHUTTER_REC_PENDING) {
        z52_ui_strlcpy(buf, (lang == FW_LANG_ZH) ? "请重新选择" : "Reselect", cap);
        return buf;
    }
    uint32_t m = ram->state.mode;
    if (m == Z52_SHUTTER_MODE_STOCK) {
        z52_ui_strlcpy(buf, (lang == FW_LANG_ZH) ? "关闭" : "OFF", cap);
        return buf;
    }
    if (m == Z52_SHUTTER_MODE_LEICA) {
        z52_ui_strlcpy(buf, "Leica M", cap);
        return buf;
    }
    if (m == Z52_SHUTTER_MODE_DSLR) {
        z52_ui_strlcpy(buf, "Mech DSLR", cap);
        return buf;
    }
    if (m == Z52_SHUTTER_MODE_FILM) {
        z52_ui_strlcpy(buf, "Film Click", cap);
        return buf;
    }
    if (ram->recovery_state != Z52_SHUTTER_REC_VERIFIED || m > Z52_SHUTTER_WAV_MAX) {
        z52_ui_strlcpy(buf, (lang == FW_LANG_ZH) ? "关闭" : "OFF", cap);
        return buf;
    }
    char num[8];
    char name[24];
    for (uint32_t k = 0u; k < 24u; k++) name[k] = ram->active_name[k];
    name[23] = '\0';

    z52_ui_strlcpy(buf, "S", cap);
    z52_ui_fmt_u32(num, sizeof(num), m, 2u);
    z52_ui_strlcat(buf, num, cap);
    if (name[0] != '\0') {
        z52_ui_strlcat(buf, " ", cap);
        z52_ui_strlcat(buf, name, cap);
    }
    return buf;
}

/* ---- Asset Manager descriptor for "Manage Shutter Sound" ---- */

static void shutter_mgr_prepare_drive(char drive, uint32_t mount_gen) {
    volatile z52_shutter_sound_ram_t *ram = z52_shutter_sound_ram();
    z52_shutter_sound_init_if_needed(ram);
    z52_shutter_scan_drive(ram, drive, mount_gen);
}

static int shutter_mgr_get_slot_info(
    uint32_t slot, char drive, char *name_out, uint32_t name_cap,
    uint32_t *out_full_crc32, uint32_t *out_file_size) {
    if (out_full_crc32) *out_full_crc32 = 0u;
    if (out_file_size) *out_file_size = 0u;
    if (slot < Z52_SHUTTER_WAV_MIN || slot > Z52_SHUTTER_WAV_MAX) return 0;
    volatile z52_shutter_sound_ram_t *ram = z52_shutter_sound_ram();
    z52_shutter_sound_init_if_needed(ram);
    char d = z52_browse_norm_drive(drive);
    if (d == '\0') return 0;
    if ((char)ram->managed_drive != d && !z52_fs_is_recording_active()) {
        uint32_t mgen = z52_fs_mount_gen(d);
        if ((mgen & 1u) != 0u) z52_shutter_scan_drive(ram, d, mgen);
    }
    uint32_t idx = slot - Z52_SHUTTER_WAV_MIN;
    if (!ram->wav_slots[idx].present || (char)ram->wav_slots[idx].drive != d) return 0;
    if (name_out && name_cap > 0u) {
        uint32_t k = 0u;
        while (k + 1u < name_cap && k < 24u && ram->wav_slots[idx].name[k] != '\0') {
            name_out[k] = ram->wav_slots[idx].name[k];
            k++;
        }
        name_out[k] = '\0';
    }
    if (out_full_crc32) *out_full_crc32 = ram->wav_slots[idx].full_crc32;
    if (out_file_size)  *out_file_size  = ram->wav_slots[idx].file_size;
    return 1;
}

static int shutter_mgr_is_slot_in_use(uint32_t slot, char drive) {
    return shutter_is_slot_in_use_cb(slot, drive, NULL);
}

static int32_t shutter_mgr_import_file(
    const z52_file_ref_t *file_ref, const z52_slot_ref_t *slot_ref, uint32_t option) {
    if (!file_ref || !slot_ref) return Z52_ASSET_ERR_ARG;
    volatile z52_shutter_sound_ram_t *ram = z52_shutter_sound_ram();
    z52_shutter_sound_init_if_needed(ram);

    /* Hold shared staging pool ownership for the ENTIRE WAV decode + two-phase write + verify transaction */
    if (!z52_staging_try_acquire(Z52_STAGE_OWNER_SHUTTER)) return Z52_ASSET_ERR_BUSY;

    /* Shared Z52_SD_STAGING_VA workspace (224 KiB slice): NEVER touches active custom_pcm or applied_mode! */
    uint8_t *work = z52_staging_pool_ptr();
    z52_asset_file_meta_t meta;
    int32_t rc = z52_asset_exec_import_replace(
        z52_asset_svc_global(), &k_shutter_asset_spec,
        file_ref, slot_ref, option, NULL,
        work, Z52_SHUTTER_WORK_BYTES, NULL, 0u, &meta);

    if (rc == Z52_ASSET_OK && slot_ref->slot >= Z52_SHUTTER_WAV_MIN && slot_ref->slot <= Z52_SHUTTER_WAV_MAX) {
        if ((char)ram->managed_drive == slot_ref->drive) {
            uint32_t idx = slot_ref->slot - Z52_SHUTTER_WAV_MIN;
            ram->wav_slots[idx].present    = 1u;
            ram->wav_slots[idx].drive      = (uint8_t)slot_ref->drive;
            ram->wav_slots[idx].full_crc32 = meta.full_crc32;
            ram->wav_slots[idx].file_size  = meta.file_size;
            copy_str_vol(ram->wav_slots[idx].name, 24u, meta.name);
            copy_str_vol(ram->wav_slots[idx].short_name, 8u, meta.short_name);
            z52_mem_wmb();
        }
    }
    z52_staging_release(Z52_STAGE_OWNER_SHUTTER);
    return rc;
}

static int32_t shutter_mgr_delete_slot(const z52_slot_ref_t *slot_ref) {
    if (!slot_ref) return Z52_ASSET_ERR_ARG;
    int32_t rc = z52_asset_exec_delete(
        z52_asset_svc_global(), &k_shutter_asset_spec, slot_ref, NULL, NULL, 0u);
    if (rc == Z52_ASSET_OK && slot_ref->slot >= Z52_SHUTTER_WAV_MIN && slot_ref->slot <= Z52_SHUTTER_WAV_MAX) {
        volatile z52_shutter_sound_ram_t *ram = z52_shutter_sound_ram();
        uint32_t idx = slot_ref->slot - Z52_SHUTTER_WAV_MIN;
        if ((char)ram->wav_slots[idx].drive == slot_ref->drive) {
            ram->wav_slots[idx].present    = 0u;
            ram->wav_slots[idx].drive      = 0u;
            ram->wav_slots[idx].full_crc32 = 0u;
            ram->wav_slots[idx].file_size  = 0u;
            copy_str_vol(ram->wav_slots[idx].name, 24u, "");
            copy_str_vol(ram->wav_slots[idx].short_name, 8u, "");
            z52_mem_wmb();
        }
    }
    return rc;
}

const z52_asset_mgr_desc_t z52_shutter_mgr_desc = {
    .asset_class      = Z52_ASSET_CLASS_SHUTTER_SND,
    .import_dir       = "IMPORT\\SOUND",
    .ext_filter       = ".wav",
    .slot_min         = Z52_SHUTTER_WAV_MIN,
    .slot_max         = Z52_SHUTTER_WAV_MAX,
    .on_prepare_drive = shutter_mgr_prepare_drive,
    .get_slot_info    = shutter_mgr_get_slot_info,
    .is_slot_in_use   = shutter_mgr_is_slot_in_use,
    .import_file      = shutter_mgr_import_file,
    .delete_slot      = shutter_mgr_delete_slot,
};
