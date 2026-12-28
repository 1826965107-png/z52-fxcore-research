#include "shutter_sound.h"
#include "z52_asset_svc.h"
#include "z52_cam_state.h"
#include "z52_crc32.h"
#include "z52_file_browse.h"
#include "z52_i18n.h"
#include "z52_lut_io.h"
#include "z52_mem.h"
#include "z52_settings.h"
#include "z52_ui_kit.h"
#include "z52_wav_io.h"
#include "shutter_pcm.h"

_Static_assert(Z52_SHUTTER_PCM_BYTES <= Z52_SHUTTER_PCM_BUF_BYTES, "Preset PCM exceeds buffer");
_Static_assert(Z52_ZSM_FILE_SIZE_MAX <= Z52_SHUTTER_WORK_BYTES, "ZSM max file exceeds isolated work buffer");

static uint64_t z52_shutter_pcm_buf_va(volatile const z52_shutter_sound_ram_t *ram) {
    return (uint64_t)(uintptr_t)&ram->custom_pcm[0];
}

static void z52_shutter_sound_init_if_needed(volatile z52_shutter_sound_ram_t *ram) {
    volatile z52_shutter_sound_state_t *st = &ram->state;
    if (st->magic == Z52_SHUTTER_MAGIC) {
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
    ram->saved_ctrl.valid   = 0u;
    ram->saved_ctrl.shutter_en   = 0u;
    ram->saved_ctrl.shutter_type = 0u;
    ram->saved_ctrl.shutter_vol  = 0u;
    for (uint32_t i = 0u; i < Z52_SHUTTER_SLOT_COUNT; i++) {
        ram->orig_slots[i].ptr      = 0ULL;
        ram->orig_slots[i].byte_len = 0u;
        ram->orig_slots[i].reserved = 0u;
    }
    ram->wav_scanned       = 0u;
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
    for (uint32_t i = 0u; i < 8u; i++)  ram->active_short[i] = '\0';
    for (uint32_t i = 0u; i < Z52_SHUTTER_WAV_SLOTS; i++) {
        ram->wav_slots[i].present    = 0u;
        ram->wav_slots[i].drive      = 0u;
        ram->wav_slots[i].full_crc32 = 0u;
        ram->wav_slots[i].file_size  = 0u;
        ram->wav_slots[i].name[0]       = '\0';
        ram->wav_slots[i].short_name[0] = '\0';
    }
    z52_mem_wmb();
    st->magic = Z52_SHUTTER_MAGIC;
}

/* ---- Managed Asset Service Spec Callbacks ---- */

static int shutter_is_slot_in_use_cb(uint32_t slot, char drive, void *feat_ctx) {
    (void)feat_ctx;
    volatile z52_shutter_sound_ram_t *ram = z52_shutter_sound_ram();
    if (ram->state.magic != Z52_SHUTTER_MAGIC) return 0;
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
    /* Prefer active card when a verified WAV slot is active so selector matches active state */
    char cand[2] = {
        (ram->recovery_state == Z52_SHUTTER_REC_VERIFIED) ? (char)ram->active_drive : (char)ram->managed_drive,
        (ram->recovery_state == Z52_SHUTTER_REC_VERIFIED) ? (char)ram->managed_drive : (char)ram->active_drive,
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
            ram->wav_slots[i].name[0]       = '\0';
            ram->wav_slots[i].short_name[0] = '\0';
        }
        ram->managed_drive     = 0u;
        ram->managed_mount_gen = 0u;
        ram->wav_scanned       = 1u;
        z52_mem_wmb();
        return;
    }

    if (!z52_lut_scratch_try_lock()) return;
    uint8_t *work = z52_shutter_work_buf();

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
            for (uint32_t k = 0u; k < 24u; k++) ram->wav_slots[idx].name[k] = meta.name[k];
            for (uint32_t k = 0u; k < 8u; k++)  ram->wav_slots[idx].short_name[k] = meta.short_name[k];
        } else {
            ram->wav_slots[idx].present    = 0u;
            ram->wav_slots[idx].drive      = 0u;
            ram->wav_slots[idx].full_crc32 = 0u;
            ram->wav_slots[idx].file_size  = 0u;
            ram->wav_slots[idx].name[0]       = '\0';
            ram->wav_slots[idx].short_name[0] = '\0';
        }
    }

    z52_lut_scratch_unlock();
    ram->managed_drive     = (uint8_t)d;
    ram->managed_mount_gen = mgen;
    ram->wav_scanned       = 1u;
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
    if (z52_setting_read_shutter_sound_mode(&mode) == Z52_SETTING_STATUS_VALID) {
        st->persist_loaded = 1u;
        st->mode           = mode;
        if (mode >= Z52_SHUTTER_WAV_MIN && mode <= Z52_SHUTTER_WAV_MAX) {
            ram->recovery_state = Z52_SHUTTER_REC_PENDING;
        } else {
            ram->recovery_state = Z52_SHUTTER_REC_IDLE;
        }
        uint32_t w = 0u;
        if (z52_setting_read_shutter_sound_witness(&w) == Z52_SETTING_STATUS_VALID) {
            ram->snor_witness = (uint8_t)(w & 3u);
        }
        z52_mem_wmb();
        if (mode != Z52_SHUTTER_MODE_STOCK) {
            z52_gate_arm_from_menu();
        }
    }
}

static void z52_shutter_sync_slot_backups(volatile z52_shutter_sound_ram_t *ram) {
    volatile const z52_shutter_slot_desc_t *hw_slots =
        (volatile const z52_shutter_slot_desc_t *)(uintptr_t)Z52_SHUTTER_SLOTS_VA;
    uint64_t pcm_va = z52_shutter_pcm_buf_va(ram);
    uint32_t mask = ram->state.slots_backed_up;
    for (uint32_t i = 0u; i < Z52_SHUTTER_SLOT_COUNT; i++) {
        uint64_t cur_ptr = hw_slots[i].ptr;
        uint32_t cur_len = hw_slots[i].byte_len;
        if (cur_ptr != 0ULL && cur_len > 0u && cur_ptr != pcm_va) {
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
    uint64_t pcm_va = z52_shutter_pcm_buf_va(ram);
    uint32_t pcm_len = ram->active_pcm_bytes;
    if (pcm_len == 0u || pcm_len > Z52_SHUTTER_PCM_BUF_BYTES) {
        pcm_len = Z52_SHUTTER_PCM_BYTES;
    }
    uint32_t redir_mask = 0u;
    for (uint32_t i = 0u; i < Z52_SHUTTER_SLOT_COUNT; i++) {
        hw_slots[i].ptr      = pcm_va;
        hw_slots[i].byte_len = pcm_len;
        redir_mask |= (1u << i);
    }
    ram->state.slots_redirected = redir_mask;
    z52_mem_wmb();
    z52_mem_dcache_clean((const void *)(uintptr_t)Z52_SHUTTER_SLOTS_VA,
                         Z52_SHUTTER_SLOT_COUNT * (uint32_t)sizeof(z52_shutter_slot_desc_t));
}

static void z52_shutter_restore_dynamic_slots(volatile z52_shutter_sound_ram_t *ram) {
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

    if (z52_cam_is_silent_mode()) {
        if (*p_en != 0u) {
            *p_en = 0u;
            z52_mem_wmb();
        }
        return;
    }

    if (*p_en != 1u) *p_en = 1u;
    if (*p_type != 0u) *p_type = 0u;
    if (*p_vol != Z52_SHUTTER_DEFAULT_VOL) *p_vol = Z52_SHUTTER_DEFAULT_VOL;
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
    } else if (ram->wav_loaded_slot != mode) {
        return 1;
    }

    volatile const z52_shutter_slot_desc_t *hw_slots =
        (volatile const z52_shutter_slot_desc_t *)(uintptr_t)Z52_SHUTTER_SLOTS_VA;
    uint64_t pcm_va = z52_shutter_pcm_buf_va(ram);
    uint32_t redir_mask = ram->state.slots_redirected;
    uint32_t expected_len = ram->active_pcm_bytes ? ram->active_pcm_bytes : Z52_SHUTTER_PCM_BYTES;
    for (uint32_t i = 0u; i < Z52_SHUTTER_SLOT_COUNT; i++) {
        if (hw_slots[i].ptr != pcm_va ||
            hw_slots[i].byte_len != expected_len ||
            ((redir_mask >> i) & 1u) == 0u) {
            return 1;
        }
    }
    return 0;
}

static int z52_shutter_apply_decoded_pcm(volatile z52_shutter_sound_ram_t *ram, uint32_t pcm_bytes) {
    if (pcm_bytes == 0u || pcm_bytes > Z52_SHUTTER_PCM_BUF_BYTES) return 0;
    ram->active_pcm_bytes = pcm_bytes;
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
        if (ram->recovery_state != Z52_SHUTTER_REC_VERIFIED) return 0;
        if (ram->wav_loaded_slot == mode && ram->active_pcm_bytes > 0u) {
            pcm_bytes = ram->active_pcm_bytes;
        } else {
            if (!z52_shutter_active_volume_alive(ram)) return 0;
            if (!z52_lut_scratch_try_lock()) return 0;
            uint8_t *work = z52_shutter_work_buf();
            uint32_t flen = 0u;
            z52_asset_file_meta_t meta;
            int ok = 0;
            if (z52_asset_read_slot_file(
                    &k_shutter_asset_spec, (char)ram->active_drive, ram->active_mount_gen,
                    mode, NULL, work, Z52_SHUTTER_WORK_BYTES, &flen, &meta) == Z52_ASSET_OK &&
                (ram->active_full_crc == 0u || meta.full_crc32 == ram->active_full_crc)) {
                if (z52_zsm_validate_and_decode(work, flen, NULL, &pcm_bytes) == Z52_WAV_OK &&
                    pcm_bytes <= Z52_SHUTTER_PCM_BUF_BYTES) {
                    z52_mem_copy_to_vol(&ram->custom_pcm[0], work + Z52_ZSM_HDR_SIZE, pcm_bytes);
                    ram->wav_loaded_slot = mode;
                    ok = 1;
                }
            }
            z52_lut_scratch_unlock();
            if (!ok) return 0;
        }
    } else {
        return 0;
    }
    return z52_shutter_apply_decoded_pcm(ram, pcm_bytes);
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

static void z52_shutter_try_recover(volatile z52_shutter_sound_ram_t *ram) {
    if (ram->recovery_state != Z52_SHUTTER_REC_PENDING) return;
    uint32_t mode = ram->state.mode;
    if (mode < Z52_SHUTTER_WAV_MIN || mode > Z52_SHUTTER_WAV_MAX) {
        ram->recovery_state = Z52_SHUTTER_REC_IDLE;
        return;
    }
    if (z52_fs_is_recording_active()) return;
    if (!z52_lut_scratch_try_lock()) return;

    uint8_t *work = z52_shutter_work_buf();
    char     rec_drv = '\0';
    uint32_t rec_gen = 0u;
    uint8_t  rec_cid[16];
    uint8_t  rec_has_cid = 0u;
    uint32_t rec_len = 0u;
    z52_asset_file_meta_t meta;

    int32_t rrc = z52_asset_recover_selection(
        z52_asset_svc_global(), &k_shutter_asset_spec,
        mode, ram->snor_witness, NULL,
        work, Z52_SHUTTER_WORK_BYTES,
        &rec_drv, &rec_gen, rec_cid, &rec_has_cid, &rec_len, &meta);

    if (rrc == Z52_ASSET_RECOVER_OK) {
        uint32_t pcm_bytes = 0u;
        if (z52_zsm_validate_and_decode(work, rec_len, NULL, &pcm_bytes) == Z52_WAV_OK &&
            pcm_bytes <= Z52_SHUTTER_PCM_BUF_BYTES) {
            z52_mem_copy_to_vol(&ram->custom_pcm[0], work + Z52_ZSM_HDR_SIZE, pcm_bytes);
            uint32_t widx = mode - Z52_SHUTTER_WAV_MIN;
            ram->wav_slots[widx].present    = 1u;
            ram->wav_slots[widx].drive      = (uint8_t)rec_drv;
            ram->wav_slots[widx].full_crc32 = meta.full_crc32;
            ram->wav_slots[widx].file_size  = meta.file_size;
            for (uint32_t k = 0u; k < 24u; k++) ram->wav_slots[widx].name[k] = meta.name[k];
            for (uint32_t k = 0u; k < 8u; k++)  ram->wav_slots[widx].short_name[k] = meta.short_name[k];

            ram->wav_loaded_slot   = mode;
            ram->active_pcm_bytes  = pcm_bytes;
            ram->active_drive      = (uint8_t)rec_drv;
            ram->active_mount_gen  = rec_gen;
            ram->active_full_crc   = meta.full_crc32;
            ram->active_has_cid    = rec_has_cid;
            for (uint32_t i = 0u; i < 16u; i++) ram->active_cid[i] = rec_has_cid ? rec_cid[i] : 0u;
            for (uint32_t k = 0u; k < 8u; k++)  ram->active_short[k] = meta.short_name[k];
            ram->active_short[7]   = '\0';
            ram->managed_drive     = (uint8_t)rec_drv;
            ram->managed_mount_gen = rec_gen;
            ram->recovery_state    = Z52_SHUTTER_REC_VERIFIED;
        } else {
            ram->recovery_state = Z52_SHUTTER_REC_RESELECT;
        }
    } else if (rrc == Z52_ASSET_RECOVER_RESELECT) {
        ram->recovery_state = Z52_SHUTTER_REC_RESELECT;
    }

    z52_lut_scratch_unlock();
    z52_mem_wmb();
}

void z52_shutter_sound_tick(void) {
    volatile z52_shutter_sound_ram_t *ram = z52_shutter_sound_ram();
    volatile z52_shutter_sound_state_t *st = &ram->state;

    z52_shutter_sound_init_if_needed(ram);
    z52_shutter_sound_sync_from_persist();

    z52_asset_ensure_dirs(1u << 2, "IMPORT\\SOUND", "Z52\\LIB\\SOUND", NULL);
    if (!z52_fs_is_recording_active()) {
        (void)z52_asset_cfg_sync(z52_asset_svc_global(), NULL);
    }

    uint32_t target = Z52_SHUTTER_MODE_STOCK;
    if (z52_feature_enabled(Z52_FEAT_SHUTTER_SOUND)) {
        uint32_t req = st->mode;
        if (req >= Z52_SHUTTER_MODE_LEICA && req <= Z52_SHUTTER_MODE_FILM) {
            ram->recovery_state = Z52_SHUTTER_REC_IDLE;
            target = req;
        } else if (req >= Z52_SHUTTER_WAV_MIN && req <= Z52_SHUTTER_WAV_MAX) {
            if (ram->recovery_state == Z52_SHUTTER_REC_PENDING) {
                z52_shutter_try_recover(ram);
            }
            if (ram->recovery_state == Z52_SHUTTER_REC_VERIFIED && !z52_shutter_active_volume_alive(ram)) {
                ram->recovery_state   = Z52_SHUTTER_REC_RESELECT;
                ram->active_drive     = 0u;
                ram->active_mount_gen = 0u;
                ram->active_has_cid   = 0u;
                ram->active_full_crc  = 0u;
                for (uint32_t k = 0u; k < 8u; k++) ram->active_short[k] = '\0';
                ram->wav_loaded_slot  = 0u;
                ram->wav_scanned      = 0u;
            }
            if (ram->recovery_state == Z52_SHUTTER_REC_VERIFIED) {
                target = req;
            }
        }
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
        int suppress = (z52_cam_is_silent_mode() || z52_cam_is_audio_busy()) ? 1 : 0;
        uint32_t cur_en = *(volatile const uint32_t *)(uintptr_t)Z52_SHUTTER_SND_EN_VA;
        if ((suppress && cur_en != 0u) || (!suppress && cur_en == 0u)) {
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

/* ---- 16-slot selector & Asset Manager callbacks ---- */

static void z52_shutter_select_mode(uint32_t mode) {
    if (mode > Z52_SHUTTER_MODE_MAX) mode = Z52_SHUTTER_MODE_STOCK;
    volatile z52_shutter_sound_ram_t *ram = z52_shutter_sound_ram();
    volatile z52_shutter_sound_state_t *st = &ram->state;
    if (st->magic != Z52_SHUTTER_MAGIC) z52_shutter_sound_tick();

    if (mode <= Z52_SHUTTER_MODE_FILM) {
        st->persist_loaded    = 1u;
        st->mode              = mode;
        ram->active_drive     = 0u;
        ram->active_mount_gen = 0u;
        ram->active_has_cid   = 0u;
        ram->active_full_crc  = 0u;
        for (uint32_t k = 0u; k < 8u; k++) ram->active_short[k] = '\0';
        ram->snor_witness     = 0u;
        ram->recovery_state   = Z52_SHUTTER_REC_IDLE;
        z52_mem_wmb();

        if (mode != Z52_SHUTTER_MODE_STOCK) z52_gate_arm_from_menu();
        (void)z52_asset_clear_selection(z52_asset_svc_global(), &k_shutter_asset_spec, NULL);
        (void)z52_setting_set_shutter_sound_witness(0u);
        (void)z52_setting_set_shutter_sound_mode(mode);
        st->persist_saves++;
        z52_shutter_sound_tick();
        return;
    }

    uint32_t widx = mode - Z52_SHUTTER_WAV_MIN;
    if (!ram->wav_slots[widx].present) return;

    char drive = (char)ram->wav_slots[widx].drive;
    uint32_t mgen = (drive != '\0' && drive == (char)ram->managed_drive)
        ? ram->managed_mount_gen
        : z52_fs_mount_gen(drive);
    if (drive == '\0' || (mgen & 1u) == 0u) return;
    if (z52_asset_is_slot_write_locked(z52_asset_svc_global(), Z52_ASSET_CLASS_SHUTTER_SND, mode, drive)) {
        return;
    }

    if (!z52_lut_scratch_try_lock()) return;
    uint8_t *work = z52_shutter_work_buf();
    uint8_t new_witness = 0u;
    z52_asset_file_meta_t meta;
    z52_asset_recovery_rec_t rec;

    int32_t crc = z52_asset_confirm_selection(
        z52_asset_svc_global(), &k_shutter_asset_spec,
        drive, mgen, mode, ram->snor_witness, NULL,
        work, Z52_SHUTTER_WORK_BYTES, &new_witness, &meta, &rec);
    if (crc != Z52_ASSET_SEL_OK && crc != Z52_ASSET_SEL_PENDING_CFG) {
        z52_lut_scratch_unlock();
        return;
    }

    uint32_t pcm_bytes = 0u;
    int32_t drc = z52_zsm_validate_and_decode(work, meta.file_size, NULL, &pcm_bytes);
    if (drc == Z52_WAV_OK && pcm_bytes <= Z52_SHUTTER_PCM_BUF_BYTES) {
        z52_mem_copy_to_vol(&ram->custom_pcm[0], work + Z52_ZSM_HDR_SIZE, pcm_bytes);
    } else {
        drc = Z52_WAV_ERR_FORMAT;
    }
    z52_lut_scratch_unlock();
    if (drc != Z52_WAV_OK) return;

    st->persist_loaded        = 1u;
    st->mode                  = mode;
    ram->snor_witness         = new_witness;
    ram->active_drive         = (uint8_t)drive;
    ram->active_mount_gen     = mgen;
    ram->active_full_crc      = meta.full_crc32;
    ram->active_has_cid       = (rec.flags & Z52_ASSET_REC_F_HAS_CID) ? 1u : 0u;
    for (uint32_t i = 0u; i < 16u; i++) ram->active_cid[i] = rec.cid[i];
    for (uint32_t k = 0u; k < 8u; k++)  ram->active_short[k] = meta.short_name[k];
    ram->active_short[7]      = '\0';
    ram->recovery_state       = Z52_SHUTTER_REC_VERIFIED;
    ram->wav_loaded_slot      = mode;
    ram->active_pcm_bytes     = pcm_bytes;
    ram->wav_slots[widx].full_crc32 = meta.full_crc32;
    ram->wav_slots[widx].file_size  = meta.file_size;
    z52_mem_wmb();

    z52_gate_arm_from_menu();
    (void)z52_setting_set_shutter_sound_witness((uint32_t)new_witness);
    (void)z52_setting_set_shutter_sound_mode(mode);
    st->persist_saves++;
    z52_shutter_sound_tick();
}

static uint32_t shutter_pager_get_active(void) {
    z52_shutter_sound_sync_from_persist();
    volatile z52_shutter_sound_ram_t *ram = z52_shutter_sound_ram();
    if (ram->state.magic != Z52_SHUTTER_MAGIC) return Z52_SHUTTER_MODE_STOCK;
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
        z52_ui_strlcpy(out, (z52_ui_effective_lang() == FW_LANG_ZH) ? "02: 机械单反" : "02: Mech DSLR", cap);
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
    .on_select   = z52_shutter_select_mode,
    .format_item = shutter_pager_format_item,
};

uint32_t z52_shutter_sound_menu_get(void) {
    return shutter_pager_get_active();
}

void z52_shutter_sound_menu_open(void) {
    volatile z52_shutter_sound_ram_t *ram = z52_shutter_sound_ram();
    z52_shutter_sound_init_if_needed(ram);
    z52_shutter_sound_sync_from_persist();
    uint32_t mgen = 0u;
    char drv = shutter_pick_browse_drive(ram, &mgen);
    z52_shutter_scan_drive(ram, drv, mgen);
    z52_ui_pager_open(&k_shutter_pager);
}

int z52_shutter_sound_menu_pick(uint32_t row) {
    return z52_ui_pager_pick(&k_shutter_pager, row);
}

const char *z52_shutter_sound_menu_option_label(uint32_t row) {
    return z52_ui_pager_row_label(&k_shutter_pager, row);
}

const char *z52_shutter_sound_menu_short_label(uint32_t idx) {
    (void)idx;
    z52_shutter_sound_sync_from_persist();
    volatile z52_shutter_sound_ram_t *ram = z52_shutter_sound_ram();
    uint32_t lang = z52_ui_effective_lang();
    if (ram->state.magic != Z52_SHUTTER_MAGIC) return (lang == FW_LANG_ZH) ? "关" : "OFF";
    uint32_t m = ram->state.mode;
    if (m == 0u) return (lang == FW_LANG_ZH) ? "关" : "OFF";
    if (m == 1u) return "Leica";
    if (m == 2u) return (lang == FW_LANG_ZH) ? "单反" : "DSLR";
    if (m == 3u) return "Film";
    if (ram->recovery_state == Z52_SHUTTER_REC_RESELECT) {
        return (lang == FW_LANG_ZH) ? "重选" : "Resel";
    }
    if (ram->recovery_state != Z52_SHUTTER_REC_VERIFIED) {
        return (lang == FW_LANG_ZH) ? "关" : "OFF";
    }
    if (m >= Z52_SHUTTER_WAV_MIN && m <= Z52_SHUTTER_WAV_MAX) {
        if (ram->active_short[0] != '\0') {
            return (const char *)(uintptr_t)&ram->active_short[0];
        }
    }
    return "WAV";
}

/* ---- Asset Manager descriptor for "Import shutter WAV" ---- */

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

    /* Hold core lut_scratch_lock for the ENTIRE WAV decode + two-phase write + verify transaction */
    if (!z52_lut_scratch_try_lock()) return Z52_ASSET_ERR_BUSY;

    /* Isolated 96 KiB Z52_RAM_SHUTTER_WORK_VA workspace: NEVER touches active custom_pcm or applied_mode! */
    uint8_t *work = z52_shutter_work_buf();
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
            for (uint32_t k = 0u; k < 24u; k++) ram->wav_slots[idx].name[k] = meta.name[k];
            for (uint32_t k = 0u; k < 8u; k++)  ram->wav_slots[idx].short_name[k] = meta.short_name[k];
            z52_mem_wmb();
        }
    }
    z52_lut_scratch_unlock();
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
            ram->wav_slots[idx].name[0]       = '\0';
            ram->wav_slots[idx].short_name[0] = '\0';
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
