#include "z52_log_lut.h"
#include "z52_asset_svc.h"
#include "z52_cam_state.h"
#include "z52_crc32.h"
#include "z52_log_lut_tables.h"
#include "z52_lut_hud_icons.h"
#include "z52_mem.h"
#include "z52_cube_fit.h"
#include "z52_disp_va.h"
#include "z52_file_browse.h"
#include "z52_gate.h"
#include "z52_hud_addrs.h"
#include "z52_i18n.h"
#include "z52_lv_pipe.h"
#include "z52_mp_disp.h"
#include "z52_osd.h"
#include "z52_settings.h"
#include "z52_ui_kit.h"

static void copy_cstr_to_vol(volatile char *dst, const char *src, uint32_t cap) {
    if (cap == 0u) return;
    uint32_t i = 0u;
    if (src) {
        while (src[i] != '\0' && i < cap - 1u) {
            dst[i] = src[i];
            i++;
        }
    }
    while (i < cap) dst[i++] = '\0';
}

static uint8_t drive_to_lut_src(char drive) {
    char d = z52_browse_norm_drive(drive);
    if (d == 'A') return Z52_LUT_SRC_SD_A;
    if (d == 'B') return Z52_LUT_SRC_SD_B;
    if (d == 'Q') return Z52_LUT_SRC_QEMU_VFS;
    return Z52_LUT_SRC_NONE;
}

static void log_lut_set_empty_slot(volatile z52_log_lut_state_t *st, uint32_t slot) {
    if (slot < Z52_LOG_LUT_USER_MIN || slot > Z52_LOG_LUT_USER_MAX) return;
    uint32_t idx = slot - 1u;
    uint32_t bit = 1u << idx;
    st->loaded_mask        &= ~bit;
    st->imported_mask      &= ~bit;
    st->slot_crc[idx]       = 0u;
    st->slot_full_crc[idx]  = 0u;
    st->slot_file_size[idx] = 0u;
    st->slot_src[idx]       = Z52_LUT_SRC_NONE;
    st->slot_drive[idx]     = 0u;
    if (st->v3d_loaded_slot == slot && st->recovery_state != Z52_LOG_REC_VERIFIED) {
        st->v3d_loaded_slot = 0u;
        st->v3d_loaded_crc  = 0u;
    }

    char shrt[8], num[8];
    z52_ui_strlcpy(shrt, "S", sizeof(shrt));
    z52_ui_fmt_u32(num, sizeof(num), slot, 2u);
    z52_ui_strlcat(shrt, num, sizeof(shrt));
    copy_cstr_to_vol(st->slot_names[idx], "", Z52_LOG_LUT_NAME_CAP);
    copy_cstr_to_vol(st->slot_shorts[idx], shrt, Z52_LOG_LUT_SHORT_CAP);
}

static void log_lut_init_if_needed(volatile z52_log_lut_state_t *st) {
    if (st->magic == Z52_LOG_LUT_MAGIC && st->version == Z52_LOG_LUT_VERSION) return;

    volatile uint8_t *raw = (volatile uint8_t *)st;
    for (uint32_t i = 0u; i < sizeof(z52_log_lut_state_t); i++) raw[i] = 0u;

    st->version        = Z52_LOG_LUT_VERSION;
    st->mode           = Z52_LOG_LUT_MODE_OFF;
    st->pending_slot   = Z52_LOG_LUT_MODE_OFF;
    st->active_disp    = 0xFFFFFFFFu;
    st->last_mode      = Z52_LOG_LUT_MODE_OFF;
    st->hw_va_mode     = Z52_LOG_LUT_HW_VA_NONE;
    st->recovery_state = Z52_LOG_REC_IDLE;
    st->last_select_err = Z52_ASSET_OK;

    /* Slot 1: built-in Rec.709 (always available, zero card dependency) */
    st->loaded_mask = 1u;
    st->slot_src[0] = Z52_LUT_SRC_BUILTIN;
    st->slot_crc[0] = z52_crc32(k_z52_log_lut_slot1_rec709, Z52_ZLUT_TABLE_BYTES);
    copy_cstr_to_vol(st->slot_names[0], "Rec.709", Z52_LOG_LUT_NAME_CAP);
    copy_cstr_to_vol(st->slot_shorts[0], "709", Z52_LOG_LUT_SHORT_CAP);

    for (uint32_t slot = Z52_LOG_LUT_USER_MIN; slot <= Z52_LOG_LUT_USER_MAX; slot++) {
        log_lut_set_empty_slot(st, slot);
    }

    z52_mem_wmb();
    st->magic = Z52_LOG_LUT_MAGIC;
}

/* ---- Managed Asset Service Spec Callbacks ---- */

static int log_lut_is_slot_in_use_cb(uint32_t slot, char drive, void *feat_ctx) {
    (void)feat_ctx;
    volatile z52_log_lut_state_t *st = z52_log_lut_state();
    if (st->magic != Z52_LOG_LUT_MAGIC || st->version != Z52_LOG_LUT_VERSION) return 0;
    char d = z52_browse_norm_drive(drive);
    if (d == '\0') return 0;
    return (st->mode == slot &&
            st->recovery_state == Z52_LOG_REC_VERIFIED &&
            (char)st->active_drive == d) ? 1 : 0;
}

static void log_lut_fill_meta(
    const uint8_t *buf, uint32_t len, const z52_zvl_header_t *hdr, z52_asset_file_meta_t *out_meta) {
    if (!out_meta) return;
    z52_mem_zero(out_meta, sizeof(*out_meta));
    out_meta->file_size     = len;
    out_meta->full_crc32    = z52_crc32(buf, len);
    out_meta->header_crc32  = z52_crc32(buf, (len >= 64u) ? 64u : len);
    out_meta->payload_crc32 = hdr ? hdr->va_crc32 : 0u;
    if (hdr) {
        z52_ui_strlcpy(out_meta->name, hdr->name, sizeof(out_meta->name));
        z52_ui_strlcpy(out_meta->short_name, hdr->short_name, sizeof(out_meta->short_name));
    }
    out_meta->name_hash = z52_asset_compute_name_hash(out_meta->name, out_meta->short_name);
}

static int32_t log_lut_build_candidate_cb(
    const z52_file_ref_t  *ref,
    uint32_t               slot,
    uint32_t               option_val,
    const z52_asset_io_t  *io,
    uint8_t               *work_buf,
    uint32_t               work_cap,
    uint32_t              *out_len,
    z52_asset_file_meta_t *out_meta,
    void                  *feat_ctx) {
    (void)option_val;
    (void)feat_ctx;
    z52_zvl_header_t hdr;
    int32_t rc = z52_zvl_build_candidate(ref, slot, io, work_buf, work_cap, out_len, &hdr);
    if (rc != Z52_ASSET_OK) return rc;
    log_lut_fill_meta(work_buf, out_len ? *out_len : 0u, &hdr, out_meta);
    return Z52_ASSET_OK;
}

static int32_t log_lut_validate_buf_cb(
    const uint8_t         *buf,
    uint32_t               len,
    uint32_t               expected_slot,
    z52_asset_file_meta_t *out_meta,
    void                  *feat_ctx) {
    (void)feat_ctx;
    z52_zvl_header_t hdr;
    int32_t rc = z52_zvl_validate_and_decode(buf, len, expected_slot, &hdr, NULL);
    if (rc != Z52_ASSET_OK) return rc;
    log_lut_fill_meta(buf, len, &hdr, out_meta);
    return Z52_ASSET_OK;
}

static const z52_asset_spec_t k_video_asset_spec = {
    .asset_class     = Z52_ASSET_CLASS_VIDEO_LUT,
    .slot_min        = Z52_LOG_LUT_USER_MIN,
    .slot_max        = Z52_LOG_LUT_USER_MAX,
    .cfg_key_id      = Z52_SET_ID_LOG_LUT_RECOVERY,
    .import_dir      = "IMPORT\\VIDEO",
    .lib_dir         = "Z52\\LIB\\VIDEO",
    .ext             = "ZVL",
    .is_slot_in_use  = log_lut_is_slot_in_use_cb,
    .build_candidate = log_lut_build_candidate_cb,
    .validate_buffer = log_lut_validate_buf_cb,
    .on_committed    = NULL,
    .feat_ctx        = NULL,
};

static uint32_t log_lut_active_log_curve(void) {
    uint32_t tag = z52_disp_va_get_baseline_tag();
    return (tag < Z52_LOG_LUT_CURVE_CNT) ? tag : 0u;
}

static const uint8_t *log_lut_slot1_table(uint32_t curve) {
    return k_z52_log_lut_slot1_curves[(curve < Z52_LOG_LUT_CURVE_CNT) ? curve : 0u];
}

static void log_lut_update_active_va(volatile z52_log_lut_state_t *st) {
    uint32_t mode = st->mode;
    if (mode == Z52_LOG_LUT_MODE_REC709) {
        st->sd_lut_va = (uint64_t)(uintptr_t)log_lut_slot1_table(log_lut_active_log_curve());
    } else if (mode >= Z52_LOG_LUT_USER_MIN && mode <= Z52_LOG_LUT_USER_MAX &&
               st->recovery_state == Z52_LOG_REC_VERIFIED) {
        st->sd_lut_va = Z52_LUT_VIDEO_3D_VA;
    } else {
        st->sd_lut_va = 0ULL;
    }
}

static void log_lut_sync_from_persist(volatile z52_log_lut_state_t *st) {
    if (st->persist_loaded != 0u) return;
    uint32_t saved = Z52_LOG_LUT_MODE_OFF;
    int status = z52_setting_read_log_lut_slot(&saved);
    if (status == Z52_SETTING_STATUS_VALID || status == Z52_SETTING_STATUS_OUT_OF_RANGE) {
        /* Separate pending persisted user slot from active mode:
         * S01 (builtin Rec.709) & OFF restore directly; S02..S16 MUST verify before activation. */
        if (saved == Z52_LOG_LUT_MODE_REC709) {
            st->mode           = Z52_LOG_LUT_MODE_REC709;
            st->pending_slot   = Z52_LOG_LUT_MODE_OFF;
            st->recovery_state = Z52_LOG_REC_IDLE;
        } else if (saved >= Z52_LOG_LUT_USER_MIN && saved <= Z52_LOG_LUT_USER_MAX) {
            st->mode           = Z52_LOG_LUT_MODE_OFF;
            st->pending_slot   = saved;
            st->recovery_state = Z52_LOG_REC_PENDING;
        } else {
            st->mode           = Z52_LOG_LUT_MODE_OFF;
            st->pending_slot   = Z52_LOG_LUT_MODE_OFF;
            st->recovery_state = Z52_LOG_REC_IDLE;
        }
        uint32_t w = 0u;
        if (z52_setting_read_log_lut_witness(&w) == Z52_SETTING_STATUS_VALID) {
            st->snor_witness = (uint8_t)(w & 3u);
        }
        log_lut_update_active_va(st);
        st->persist_loaded = 1u;
        z52_mem_wmb();
        if (saved != Z52_LOG_LUT_MODE_OFF && saved <= Z52_LOG_LUT_MODE_MAX) {
            z52_gate_arm_from_menu();
        }
    }
}

static char log_lut_pick_browse_drive(volatile z52_log_lut_state_t *st, uint32_t *out_gen) {
    if (out_gen) *out_gen = 0u;
    /* Honor explicit user-selected management volume first (without altering active_drive),
     * then fall back to active_drive, then first mounted drive. */
    char cand[2] = {
        (char)st->managed_drive,
        (char)st->active_drive,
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

/* Scan managed <drive>:\Z52\LIB\VIDEO\S02..S16.ZVL slots on locked (drive, mgen) */
static void log_lut_scan_drive(volatile z52_log_lut_state_t *st, char drive, uint32_t mgen) {
    char d = z52_browse_norm_drive(drive);
    if (d == '\0' || (mgen & 1u) == 0u) {
        for (uint32_t s = Z52_LOG_LUT_USER_MIN; s <= Z52_LOG_LUT_USER_MAX; s++) {
            log_lut_set_empty_slot(st, s);
        }
        st->managed_drive     = 0u;
        st->managed_mount_gen = 0u;
        st->scan_done         = 1u;
        st->sd_probe_done     = 1u;
        st->sd_slot_loaded    = 0u;
        st->rescan_req        = 0u;
        log_lut_update_active_va(st);
        z52_mem_wmb();
        return;
    }

    if (!z52_lut_scratch_try_lock()) return;

    uint8_t *stage = (uint8_t *)(uintptr_t)Z52_LUT_VIDEO_3D_STAGE_VA;
    uint32_t vfs_gen = z52_lut_vfs_generation();

    for (uint32_t slot = Z52_LOG_LUT_USER_MIN; slot <= Z52_LOG_LUT_USER_MAX; slot++) {
        uint32_t idx = slot - 1u;
        uint32_t bit = 1u << idx;
        if (z52_asset_is_slot_write_locked(z52_asset_svc_global(), Z52_ASSET_CLASS_VIDEO_LUT, slot, d)) {
            continue;
        }
        uint32_t flen = 0u;
        z52_asset_file_meta_t meta;
        int32_t rc = z52_asset_read_slot_file(
            &k_video_asset_spec, d, mgen, slot, NULL,
            stage, Z52_LUT_VIDEO_3D_STAGE_SIZE, &flen, &meta);
        if (rc == Z52_ASSET_OK) {
            st->loaded_mask        |= bit;
            st->imported_mask      |= bit;
            st->slot_crc[idx]       = meta.payload_crc32;
            st->slot_full_crc[idx]  = meta.full_crc32;
            st->slot_file_size[idx] = meta.file_size;
            st->slot_src[idx]       = drive_to_lut_src(d);
            st->slot_drive[idx]     = (uint8_t)d;
            copy_cstr_to_vol(st->slot_names[idx], meta.name, Z52_LOG_LUT_NAME_CAP);
            copy_cstr_to_vol(st->slot_shorts[idx], meta.short_name, Z52_LOG_LUT_SHORT_CAP);
        } else {
            if (rc != Z52_ASSET_ERR_NOT_FOUND && rc != Z52_ASSET_ERR_STALE_MOUNT) st->load_errors++;
            log_lut_set_empty_slot(st, slot);
        }
    }

    z52_lut_scratch_unlock();

    st->managed_drive     = (uint8_t)d;
    st->managed_mount_gen = mgen;
    st->last_vfs_gen      = vfs_gen;
    st->scan_done         = 1u;
    st->sd_probe_done     = 1u;
    st->rescan_req        = 0u;
    st->sd_slot_loaded    = (st->imported_mask != 0u) ? 1u : 0u;
    log_lut_update_active_va(st);
    z52_mem_wmb();
}

static void log_lut_hw_va_teardown(volatile z52_log_lut_state_t *st) {
    if (st->hw_va_mode != Z52_LOG_LUT_HW_VA_NONE) {
        z52_disp_va_clear_m1_custom();
        z52_disp_va_clear_m0_custom(Z52_DISP_VA_M0_OWNER_VIDEO_SDR);
        st->hw_va_uploads++;
    }
    st->g14_auto_on = 0u;
    st->hw_va_mode  = Z52_LOG_LUT_HW_VA_NONE;
    st->hw_va_slot  = 0u;
    st->hw_va_crc   = 0u;
    st->osd_painted = 0u;
}

static int log_lut_active_volume_alive(volatile const z52_log_lut_state_t *st) {
    char d = (char)st->active_drive;
    if (d == '\0') return 0;
    uint32_t cur_gen = z52_fs_mount_gen(d);
    if (cur_gen != st->active_mount_gen || (cur_gen & 1u) == 0u) return 0;
    if (st->active_has_cid) {
        uint8_t cur_cid[16];
        if (!z52_browse_read_cid(NULL, d, cur_cid)) return 0;
        for (uint32_t i = 0u; i < 16u; i++) {
            if (cur_cid[i] != st->active_cid[i]) return 0;
        }
    }
    return 1;
}

/* Real-time check for active verified user slot: immediately invalidates to RESELECT on live
 * eject/swap so label, selector, and apply paths never suffer TOCTOU before the next tick(). */
static int log_lut_verify_active_or_invalidate(volatile z52_log_lut_state_t *st) {
    if (st->mode < Z52_LOG_LUT_USER_MIN || st->mode > Z52_LOG_LUT_USER_MAX ||
        st->recovery_state != Z52_LOG_REC_VERIFIED) {
        return 0;
    }
    if (!log_lut_active_volume_alive(st)) {
        st->pending_slot       = st->mode;
        st->mode               = Z52_LOG_LUT_MODE_OFF;
        st->last_mode          = Z52_LOG_LUT_MODE_OFF;
        st->recovery_state     = Z52_LOG_REC_RESELECT;
        st->active_drive       = 0u;
        st->active_mount_gen   = 0u;
        st->active_has_cid     = 0u;
        st->active_full_crc    = 0u;
        st->active_payload_crc = 0u;
        for (uint32_t i = 0u; i < 16u; i++) st->active_cid[i] = 0u;
        copy_cstr_to_vol(st->active_name, "", Z52_LOG_LUT_NAME_CAP);
        copy_cstr_to_vol(st->active_short, "", Z52_LOG_LUT_SHORT_CAP);
        st->v3d_loaded_slot    = 0u;
        st->v3d_loaded_crc     = 0u;
        st->scan_done          = 0u;
        st->pending_preview    = 0u;
        z52_lv_pipe_clear_video_3dlut();
        (void)z52_mp_disp_set_pb_lut_owner(0);
        log_lut_hw_va_teardown(st);
        uint32_t fc_active = ((z52_core_ram()->osd.active_mask & Z52_OSD_OWNER_FC) != 0u ||
                              z52_lv_pipe_fc_active()) ? 1u : 0u;
        uint32_t show_fc = (fc_active != 0u && (z52_cam_is_video_mode() || st->force_preview != 0u)) ? 1u : 0u;
        z52_disp_va_set_lut_hud_state(show_fc ? Z52_LUT_HUD_SHOW_FC : Z52_LUT_HUD_STOCK);
        z52_core_ram()->osd.active_mask &= ~Z52_OSD_OWNER_LOG_LUT;
        log_lut_update_active_va(st);
        z52_mem_wmb();
        return 0;
    }
    return 1;
}

static void log_lut_try_recover(volatile z52_log_lut_state_t *st) {
    if (st->recovery_state != Z52_LOG_REC_PENDING) return;
    uint32_t slot = st->pending_slot;
    if (slot < Z52_LOG_LUT_USER_MIN || slot > Z52_LOG_LUT_USER_MAX) {
        st->pending_slot   = Z52_LOG_LUT_MODE_OFF;
        st->recovery_state = Z52_LOG_REC_IDLE;
        return;
    }
    if (z52_fs_is_recording_active()) return;
    if (!z52_lut_scratch_try_lock()) return;

    uint8_t *stage = (uint8_t *)(uintptr_t)Z52_LUT_VIDEO_3D_STAGE_VA;
    char     rec_drv = '\0';
    uint32_t rec_gen = 0u;
    uint8_t  rec_cid[16];
    uint8_t  rec_has_cid = 0u;
    uint32_t rec_len = 0u;
    z52_asset_file_meta_t meta;

    uint8_t witness = st->snor_witness;
    int32_t rrc = z52_asset_recover_selection(
        z52_asset_svc_global(), &k_video_asset_spec,
        slot, witness, NULL,
        stage, Z52_LUT_VIDEO_3D_STAGE_SIZE,
        &rec_drv, &rec_gen, rec_cid, &rec_has_cid, &rec_len, &meta);

    /* Abort publishing if MenuApp changed the selection while SD recovery was in flight. */
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    if (st->recovery_state != Z52_LOG_REC_PENDING ||
        st->pending_slot != slot ||
        st->snor_witness != witness) {
        z52_lut_scratch_unlock();
        return;
    }

    if (rrc == Z52_ASSET_RECOVER_OK) {
        z52_video_3dlut_t *v3d = (z52_video_3dlut_t *)(uintptr_t)Z52_LUT_VIDEO_3D_VA;
        if (z52_zvl_validate_and_decode(stage, rec_len, slot, NULL, v3d) == Z52_CUBE_OK) {
            uint32_t idx = slot - 1u;
            uint32_t bit = 1u << idx;
            st->loaded_mask        |= bit;
            st->imported_mask      |= bit;
            st->slot_crc[idx]       = meta.payload_crc32;
            st->slot_full_crc[idx]  = meta.full_crc32;
            st->slot_file_size[idx] = meta.file_size;
            st->slot_src[idx]       = drive_to_lut_src(rec_drv);
            st->slot_drive[idx]     = (uint8_t)rec_drv;
            copy_cstr_to_vol(st->slot_names[idx], meta.name, Z52_LOG_LUT_NAME_CAP);
            copy_cstr_to_vol(st->slot_shorts[idx], meta.short_name, Z52_LOG_LUT_SHORT_CAP);

            st->mode               = slot;
            st->pending_slot       = Z52_LOG_LUT_MODE_OFF;
            st->last_mode          = 0xFFFFFFFFu;
            st->v3d_loaded_slot    = slot;
            st->v3d_loaded_crc     = v3d->crc32;
            st->active_drive       = (uint8_t)rec_drv;
            st->active_mount_gen   = rec_gen;
            st->active_full_crc    = meta.full_crc32;
            st->active_payload_crc = meta.payload_crc32;
            st->active_has_cid     = rec_has_cid;
            for (uint32_t i = 0u; i < 16u; i++) st->active_cid[i] = rec_has_cid ? rec_cid[i] : 0u;
            copy_cstr_to_vol(st->active_name, meta.name, Z52_LOG_LUT_NAME_CAP);
            copy_cstr_to_vol(st->active_short, meta.short_name, Z52_LOG_LUT_SHORT_CAP);
            st->managed_drive      = (uint8_t)rec_drv;
            st->managed_mount_gen  = rec_gen;
            st->sd_slot_loaded     = 1u;
            st->recovery_state     = Z52_LOG_REC_VERIFIED;
            st->hw_va_slot         = 0u;
            (void)z52_lv_pipe_bump_lut_gen();
            log_lut_update_active_va(st);
        } else {
            st->mode           = Z52_LOG_LUT_MODE_OFF;
            st->recovery_state = Z52_LOG_REC_RESELECT;
        }
    } else if (rrc == Z52_ASSET_RECOVER_RESELECT) {
        /* Unconfirmed / swapped card: keep pending_slot & SNOR untouched; mode stays OFF! */
        st->mode           = Z52_LOG_LUT_MODE_OFF;
        st->recovery_state = Z52_LOG_REC_RESELECT;
    }

    z52_lut_scratch_unlock();
    z52_mem_wmb();
}

static uint32_t compute_target_hw_va(
    volatile z52_log_lut_state_t *st,
    uint32_t                      mode,
    uint32_t                      fc_active,
    uint32_t                      display,
    uint32_t                      is_log_tone) {
    if (!z52_feature_enabled(Z52_FEAT_LOG_LUT) || mode == Z52_LOG_LUT_MODE_OFF || fc_active != 0u) {
        return Z52_LOG_LUT_HW_VA_NONE;
    }
    int usable = (mode == Z52_LOG_LUT_MODE_REC709) ||
                 (mode >= Z52_LOG_LUT_USER_MIN && mode <= Z52_LOG_LUT_USER_MAX &&
                  st->recovery_state == Z52_LOG_REC_VERIFIED);
    if (!usable) return Z52_LOG_LUT_HW_VA_NONE;

    if (st->force_preview == 0u) {
        int keep_in_menu = (display == 2u) &&
                           (st->pending_preview != 0u || mode >= Z52_LOG_LUT_USER_MIN);
        if (!z52_cam_is_video_mode() || is_log_tone == 0u || (display > 1u && !keep_in_menu) || z52_cam_is_hdr_disp()) {
            return Z52_LOG_LUT_HW_VA_NONE;
        }
    }
    return (mode == Z52_LOG_LUT_MODE_REC709) ? Z52_LOG_LUT_HW_VA_M1_SLOT1 : Z52_LOG_LUT_HW_VA_PASSTHROUGH;
}

static int log_lut_ensure_v3d_ready(volatile z52_log_lut_state_t *st, uint32_t slot) {
    if (slot < Z52_LOG_LUT_USER_MIN || slot > Z52_LOG_LUT_USER_MAX) return 0;
    if (!log_lut_verify_active_or_invalidate(st)) return 0;
    z52_video_3dlut_t *v3d = (z52_video_3dlut_t *)(uintptr_t)Z52_LUT_VIDEO_3D_VA;
    if (st->v3d_loaded_slot == slot &&
        v3d->magic == Z52_V3D_MAGIC &&
        v3d->grid == Z52_V3D_GRID &&
        v3d->crc32 == st->v3d_loaded_crc) {
        return 1;
    }
    if (z52_fs_is_recording_active()) return 0;
    if (!z52_lut_scratch_try_lock()) return 0;

    uint8_t *stage = (uint8_t *)(uintptr_t)Z52_LUT_VIDEO_3D_STAGE_VA;
    uint32_t flen = 0u;
    z52_asset_file_meta_t meta;
    int ok = 0;
    if (z52_asset_read_slot_file(
            &k_video_asset_spec, (char)st->active_drive, st->active_mount_gen,
            slot, NULL, stage, Z52_LUT_VIDEO_3D_STAGE_SIZE, &flen, &meta) == Z52_ASSET_OK &&
        (st->active_full_crc == 0u || meta.full_crc32 == st->active_full_crc)) {
        if (z52_zvl_validate_and_decode(stage, flen, slot, NULL, v3d) == Z52_CUBE_OK) {
            st->v3d_loaded_slot = slot;
            st->v3d_loaded_crc  = v3d->crc32;
            (void)z52_lv_pipe_bump_lut_gen();
            ok = 1;
        }
    }
    z52_lut_scratch_unlock();
    return ok;
}

void z52_log_lut_tick(void) {
    volatile z52_log_lut_state_t *st = z52_log_lut_state();
    log_lut_init_if_needed(st);
    log_lut_sync_from_persist(st);

    z52_lv_pipe_stats_t lv_st;
    z52_lv_pipe_get_stats(&lv_st);
    z52_core_ram()->osd.active_mask &= ~Z52_OSD_OWNER_LOG_LUT;
    st->lv_frames = lv_st.log_lut_frames;
    st->tick_div  = 0u;

    (void)z52_asset_cfg_flush_if_dirty(z52_asset_svc_global(), NULL);

    /* Consume explicit/external rescan requests (e.g. replaced slot or z52_ctl) safely when idle */
    if (st->rescan_req != 0u && !z52_fs_is_recording_active()) {
        uint32_t rgen = 0u;
        char rdrv = log_lut_pick_browse_drive(st, &rgen);
        log_lut_scan_drive(st, rdrv, rgen);
    }

    /* Persisted user slot recovery before applying any LUT (pending_slot isolated from active mode) */
    if (st->recovery_state == Z52_LOG_REC_PENDING) {
        log_lut_try_recover(st);
    }

    uint32_t mode = st->mode;
    if (mode > Z52_LOG_LUT_MODE_MAX) {
        mode = Z52_LOG_LUT_MODE_OFF;
        st->mode = mode;
        st->recovery_state = Z52_LOG_REC_IDLE;
    }

    if (mode >= Z52_LOG_LUT_USER_MIN) {
        (void)log_lut_verify_active_or_invalidate(st);
        mode = st->mode;
    } else if (st->recovery_state == Z52_LOG_REC_VERIFIED) {
        st->recovery_state = Z52_LOG_REC_IDLE;
    }

    if (mode != st->last_mode) {
        st->last_mode = mode;
        log_lut_update_active_va(st);
    }

    uint32_t cur_curve = log_lut_active_log_curve();
    int curve_changed = 0;
    if (cur_curve != st->last_log_curve) {
        st->last_log_curve = cur_curve;
        st->slot_crc[0]    = z52_crc32(log_lut_slot1_table(cur_curve), Z52_ZLUT_TABLE_BYTES);
        log_lut_update_active_va(st);
        curve_changed = 1;
    }

    uint32_t fc_active = ((z52_core_ram()->osd.active_mask & Z52_OSD_OWNER_FC) != 0u ||
                          z52_lv_pipe_fc_active()) ? 1u : 0u;
    uint32_t display     = z52_cam_disp_state();
    int      in_video    = z52_cam_is_video_mode();
    int      hdr_flag    = z52_cam_is_hdr_disp();
    uint32_t is_log_tone = z52_disp_va_is_video_log_tone();
    uint32_t target      = compute_target_hw_va(st, mode, fc_active, display, is_log_tone);

    int want_v3d = (z52_feature_enabled(Z52_FEAT_LOG_LUT) &&
                    fc_active == 0u &&
                    mode >= Z52_LOG_LUT_USER_MIN && mode <= Z52_LOG_LUT_USER_MAX &&
                    st->recovery_state == Z52_LOG_REC_VERIFIED &&
                    (st->force_preview != 0u || (in_video && !hdr_flag && is_log_tone != 0u)));
    if (want_v3d && log_lut_ensure_v3d_ready(st, mode) &&
        z52_lv_pipe_set_video_3dlut((const z52_video_3dlut_t *)(uintptr_t)Z52_LUT_VIDEO_3D_VA)) {
        /* Armed via Layer-2 LV pipeline driver + Playback static cover preview worker */
        (void)z52_mp_disp_set_pb_lut_owner(1);
    } else {
        z52_lv_pipe_clear_video_3dlut();
        (void)z52_mp_disp_set_pb_lut_owner(0);
        if (target == Z52_LOG_LUT_HW_VA_PASSTHROUGH) {
            target = Z52_LOG_LUT_HW_VA_NONE;
        }
    }

    if (target == Z52_LOG_LUT_HW_VA_NONE) {
        if (st->hw_va_mode != Z52_LOG_LUT_HW_VA_NONE) log_lut_hw_va_teardown(st);
        st->pending_preview = 0u;
        st->menu_paused = fc_active;
        st->osd_painted = 0u;
        uint32_t show_fc = (fc_active != 0u && (in_video || st->force_preview != 0u)) ? 1u : 0u;
        z52_disp_va_set_lut_hud_state(show_fc ? Z52_LUT_HUD_SHOW_FC : Z52_LUT_HUD_STOCK);
        return;
    }

    if (display == 2u && st->pending_preview == 0u) {
        st->pending_preview = 1u;
        st->hw_va_slot = 0u;
    }
    if (display <= 1u && st->pending_preview) {
        st->pending_preview = 0u;
        st->hw_va_slot = 0u;
    }
    uint32_t desired_crc = (mode == Z52_LOG_LUT_MODE_REC709)
        ? st->slot_crc[0]
        : ((mode >= Z52_LOG_LUT_USER_MIN && mode <= Z52_LOG_LUT_USER_MAX) ? st->active_payload_crc : 0u);
    if (target == st->hw_va_mode && mode == st->hw_va_slot && desired_crc == st->hw_va_crc &&
        !(target == Z52_LOG_LUT_HW_VA_M1_SLOT1 && curve_changed)) {
        st->menu_paused = 0u;
        st->osd_painted = 1u;
        z52_disp_va_set_lut_hud_state(Z52_LUT_HUD_SHOW_LUT);
        return;
    }

    if (target == Z52_LOG_LUT_HW_VA_M1_SLOT1) {
        z52_disp_va_clear_m1_custom();
        z52_disp_va_set_m0_from_m1_baseline(Z52_DISP_VA_M0_OWNER_VIDEO_SDR);
        st->hw_va_uploads++;
    } else if (target == Z52_LOG_LUT_HW_VA_PASSTHROUGH) {
        z52_disp_va_set_m1_passthrough();
        z52_disp_va_clear_m0_custom(Z52_DISP_VA_M0_OWNER_VIDEO_SDR);
        st->hw_va_uploads++;
    }

    st->hw_va_mode  = target;
    st->hw_va_slot  = mode;
    st->hw_va_crc   = desired_crc;
    st->menu_paused = 0u;
    st->osd_painted = 1u;
    st->active_disp = 1u;
    z52_disp_va_set_lut_hud_state(Z52_LUT_HUD_SHOW_LUT);
}

/* ---- 16-slot Scrolling Selector & Unified Panel ---- */

int z52_log_lut_pick_slot(uint32_t slot) {
    volatile z52_log_lut_state_t *st = z52_log_lut_state();
    log_lut_init_if_needed(st);
    log_lut_sync_from_persist(st);

    if (slot > Z52_LOG_LUT_MODE_MAX) {
        st->last_select_err = Z52_ASSET_ERR_ARG;
        return Z52_COMMIT_ERR_REJECTED;
    }

    if (slot <= Z52_LOG_LUT_MODE_REC709) {
        st->persist_loaded     = 1u;
        st->mode               = slot;
        st->pending_slot       = Z52_LOG_LUT_MODE_OFF;
        st->active_drive       = 0u;
        st->active_mount_gen   = 0u;
        st->active_has_cid     = 0u;
        st->active_full_crc    = 0u;
        st->active_payload_crc = 0u;
        for (uint32_t i = 0u; i < 16u; i++) st->active_cid[i] = 0u;
        copy_cstr_to_vol(st->active_name, "", Z52_LOG_LUT_NAME_CAP);
        copy_cstr_to_vol(st->active_short, "", Z52_LOG_LUT_SHORT_CAP);
        st->snor_witness       = 0u;
        st->recovery_state     = Z52_LOG_REC_IDLE;
        st->last_select_err    = Z52_ASSET_OK;
        st->pending_preview    = (slot != Z52_LOG_LUT_MODE_OFF) ? 1u : 0u;
        st->hw_va_slot         = 0u;
        log_lut_update_active_va(st);
        z52_lv_pipe_clear_video_3dlut();
        (void)z52_mp_disp_set_pb_lut_owner(0);
        z52_core_ram()->osd.active_mask &= ~Z52_OSD_OWNER_LOG_LUT;
        z52_mem_wmb();

        if (slot != Z52_LOG_LUT_MODE_OFF) z52_gate_arm_from_menu();
        else log_lut_hw_va_teardown(st);

        (void)z52_asset_clear_selection(z52_asset_svc_global(), &k_video_asset_spec, NULL);
        (void)z52_setting_set_log_lut_witness(0u);
        (void)z52_setting_set_log_lut_slot(slot);
        st->persist_saves++;
        z52_log_lut_tick();
        return Z52_COMMIT_OK;
    }

    uint32_t sidx = slot - 1u;
    if ((st->loaded_mask & (1u << sidx)) == 0u) {
        st->last_select_err = Z52_ASSET_ERR_NOT_FOUND;
        return Z52_COMMIT_ERR_REJECTED;
    }

    char drive = (char)st->slot_drive[sidx];
    uint32_t cur_gen = (drive != '\0') ? z52_fs_mount_gen(drive) : 0u;
    if (drive == '\0' || (cur_gen & 1u) == 0u ||
        (drive == (char)st->managed_drive && st->managed_mount_gen != 0u && cur_gen != st->managed_mount_gen)) {
        st->last_select_err = Z52_ASSET_ERR_STALE_MOUNT;
        return Z52_COMMIT_ERR_REJECTED;
    }
    if (z52_asset_is_slot_write_locked(z52_asset_svc_global(), Z52_ASSET_CLASS_VIDEO_LUT, slot, drive)) {
        st->last_select_err = Z52_ASSET_ERR_BUSY;
        return Z52_COMMIT_ERR_REJECTED;
    }

    if (!z52_lut_scratch_try_lock()) {
        st->last_select_err = Z52_ASSET_ERR_BUSY;
        return Z52_COMMIT_ERR_REJECTED;
    }

    uint8_t *stage = (uint8_t *)(uintptr_t)Z52_LUT_VIDEO_3D_STAGE_VA;
    uint32_t pre_len = 0u;
    z52_asset_file_meta_t pre_meta;

    /* 1. Pre-read & verify slot file + full_crc32/file_size identity + .ZVL header & payload
     *    BEFORE touching Z52/WL.CFG or overwriting the active Z52_LUT_VIDEO_3D_VA table! */
    int32_t rrc = z52_asset_read_slot_file(
        &k_video_asset_spec, drive, cur_gen, slot, NULL,
        stage, Z52_LUT_VIDEO_3D_STAGE_SIZE, &pre_len, &pre_meta);
    if (rrc != Z52_ASSET_OK) {
        z52_lut_scratch_unlock();
        st->last_select_err = rrc;
        return Z52_COMMIT_ERR_REJECTED;
    }
    if (st->slot_full_crc[sidx] != 0u &&
        (pre_meta.full_crc32 != st->slot_full_crc[sidx] || pre_meta.file_size != st->slot_file_size[sidx])) {
        z52_lut_scratch_unlock();
        st->rescan_req      = 1u;
        st->last_select_err = Z52_ASSET_ERR_SLOT_CHANGED;
        return Z52_COMMIT_ERR_REJECTED;
    }
    z52_zvl_header_t pre_hdr;
    int32_t vrc = z52_zvl_validate_and_decode(stage, pre_len, slot, &pre_hdr, NULL);
    if (vrc != Z52_CUBE_OK) {
        z52_lut_scratch_unlock();
        st->last_select_err = (vrc == Z52_ASSET_ERR_VERIFY) ? Z52_ASSET_ERR_VERIFY : Z52_ASSET_ERR_FORMAT;
        return Z52_COMMIT_ERR_REJECTED;
    }

    /* 2. All format & identity checks passed -> persist recovery selection to Z52/WL.CFG */
    uint8_t new_witness = 0u;
    z52_asset_file_meta_t meta;
    z52_asset_recovery_rec_t rec;

    int32_t crc = z52_asset_confirm_selection(
        z52_asset_svc_global(), &k_video_asset_spec,
        drive, cur_gen, slot, st->snor_witness, NULL,
        stage, Z52_LUT_VIDEO_3D_STAGE_SIZE, &new_witness, &meta, &rec);
    if (crc != Z52_ASSET_SEL_OK && crc != Z52_ASSET_SEL_PENDING_CFG) {
        z52_lut_scratch_unlock();
        st->last_select_err = crc;
        return Z52_COMMIT_ERR_REJECTED;
    }
    if (meta.full_crc32 != pre_meta.full_crc32 || meta.file_size != pre_meta.file_size ||
        z52_zvl_validate_and_decode(stage, meta.file_size, slot, NULL, NULL) != Z52_CUBE_OK) {
        z52_lut_scratch_unlock();
        st->rescan_req      = 1u;
        st->last_select_err = Z52_ASSET_ERR_SLOT_CHANGED;
        return Z52_COMMIT_ERR_REJECTED;
    }

    /* 3. Detach live LV 3D LUT pointer before decoding validated 17^3 LUT into VIDEO_3D_VA */
    z52_lv_pipe_clear_video_3dlut();
    (void)z52_mp_disp_set_pb_lut_owner(0);
    z52_video_3dlut_t *v3d = (z52_video_3dlut_t *)(uintptr_t)Z52_LUT_VIDEO_3D_VA;
    int32_t drc = z52_zvl_validate_and_decode(stage, meta.file_size, slot, NULL, v3d);
    z52_lut_scratch_unlock();
    if (drc != Z52_CUBE_OK) {
        st->last_select_err = Z52_ASSET_ERR_FORMAT;
        return Z52_COMMIT_ERR_REJECTED;
    }

    st->persist_loaded      = 1u;
    st->mode                = slot;
    st->pending_slot        = Z52_LOG_LUT_MODE_OFF;
    st->last_mode           = slot;
    st->snor_witness        = new_witness;
    st->active_drive        = (uint8_t)drive;
    st->active_mount_gen    = cur_gen;
    st->managed_drive       = (uint8_t)drive;
    st->managed_mount_gen   = cur_gen;
    st->active_full_crc     = meta.full_crc32;
    st->active_payload_crc  = meta.payload_crc32;
    st->active_has_cid      = (rec.flags & Z52_ASSET_REC_F_HAS_CID) ? 1u : 0u;
    for (uint32_t i = 0u; i < 16u; i++) st->active_cid[i] = rec.cid[i];
    copy_cstr_to_vol(st->active_name, meta.name, Z52_LOG_LUT_NAME_CAP);
    copy_cstr_to_vol(st->active_short, meta.short_name, Z52_LOG_LUT_SHORT_CAP);
    st->recovery_state      = Z52_LOG_REC_VERIFIED;
    st->slot_crc[sidx]      = meta.payload_crc32;
    st->slot_full_crc[sidx] = meta.full_crc32;
    st->slot_file_size[sidx]= meta.file_size;
    st->slot_src[sidx]      = drive_to_lut_src(drive);
    st->slot_drive[sidx]    = (uint8_t)drive;
    st->v3d_loaded_slot     = slot;
    st->v3d_loaded_crc      = v3d->crc32;
    st->last_select_err     = Z52_ASSET_OK;
    st->pending_preview     = 1u;
    st->hw_va_slot          = 0u;
    (void)z52_lv_pipe_bump_lut_gen();
    log_lut_update_active_va(st);
    z52_core_ram()->osd.active_mask &= ~Z52_OSD_OWNER_LOG_LUT;
    z52_mem_wmb();

    z52_gate_arm_from_menu();
    (void)z52_setting_set_log_lut_witness((uint32_t)new_witness);
    (void)z52_setting_set_log_lut_slot(slot);
    st->persist_saves++;
    z52_log_lut_tick();
    return Z52_COMMIT_OK;
}

static uint32_t log_lut_pager_active(void) {
    volatile z52_log_lut_state_t *st = z52_log_lut_state();
    log_lut_init_if_needed(st);
    log_lut_sync_from_persist(st);
    (void)log_lut_verify_active_or_invalidate(st);
    if (st->mode >= Z52_LOG_LUT_USER_MIN) {
        if (st->recovery_state != Z52_LOG_REC_VERIFIED) return 0u;
        if (st->managed_drive != 0u && st->active_drive != st->managed_drive) return 0u;
    }
    return (st->mode <= Z52_LOG_LUT_MODE_MAX) ? st->mode : 0u;
}

static void log_lut_pager_format(uint32_t item_idx, char *out, uint32_t cap) {
    if (item_idx == 0u) {
        z52_ui_strlcpy(out, (z52_ui_effective_lang() == FW_LANG_ZH) ? "关闭" : "OFF", cap);
        return;
    }
    volatile z52_log_lut_state_t *st = z52_log_lut_state();
    char num[8];
    z52_ui_fmt_u32(num, sizeof(num), item_idx, 2u);
    z52_ui_strlcpy(out, num, cap);
    z52_ui_strlcat(out, ": ", cap);
    if (item_idx == 1u) { z52_ui_strlcat(out, "Rec.709", cap); return; }
    uint32_t idx = item_idx - 1u;
    if ((st->loaded_mask & (1u << idx)) != 0u && st->slot_names[idx][0] != '\0') {
        char tmp[Z52_LOG_LUT_NAME_CAP];
        for (uint32_t k = 0u; k < Z52_LOG_LUT_NAME_CAP; k++) tmp[k] = st->slot_names[idx][k];
        tmp[Z52_LOG_LUT_NAME_CAP - 1u] = '\0';
        z52_ui_strlcat(out, tmp, cap);
    } else {
        out[0] = 0;
    }
}

static const z52_ui_pager_desc_t k_log_lut_pager = {
    .total_items = Z52_LOG_LUT_MODE_MAX + 1u,
    .get_active  = log_lut_pager_active,
    .on_select   = z52_log_lut_pick_slot,
    .format_item = log_lut_pager_format,
};

uint32_t z52_log_lut_menu_get(void) {
    return log_lut_pager_active();
}

void z52_log_lut_menu_open(void) {
    volatile z52_log_lut_state_t *st = z52_log_lut_state();
    log_lut_init_if_needed(st);
    log_lut_sync_from_persist(st);
    (void)log_lut_verify_active_or_invalidate(st);
    uint32_t mgen = 0u;
    char drv = log_lut_pick_browse_drive(st, &mgen);
    log_lut_scan_drive(st, drv, mgen);
    z52_ui_pager_open(&k_log_lut_pager);
}

int z52_log_lut_select_slot(uint32_t row) {
    z52_ui_shared_ram_t *r = z52_ui_ram();
    if (r->pager_owner != &k_log_lut_pager || row >= r->count) {
        volatile z52_log_lut_state_t *st = z52_log_lut_state();
        log_lut_init_if_needed(st);
        st->last_select_err = Z52_ASSET_ERR_NOT_FOUND;
        return Z52_COMMIT_ERR_REJECTED;
    }
    return z52_ui_pager_pick(&k_log_lut_pager, row);
}

const char *z52_log_lut_menu_option_label(uint32_t row) {
    return z52_ui_pager_row_label(&k_log_lut_pager, row);
}

/* Selector subpage footer showing active browse volume tag (03a3_assets.md). */
const char *z52_log_lut_select_subtitle(uint32_t lang, char *buf, uint32_t cap) {
    if (!buf || cap == 0u) return "";
    volatile z52_log_lut_state_t *st = z52_log_lut_state();
    log_lut_init_if_needed(st);
    char d = z52_browse_norm_drive((char)st->managed_drive);
    if (d == '\0') {
        buf[0] = '\0';
        return buf;
    }
    z52_ui_format_drive_tag(d, lang, buf, cap);
    return buf;
}

/* Parent Video Menu right-value summary:
 * "关"/"OFF", "709", "重选"/"Resel" (both REC_PENDING & REC_RESELECT), or verified slot badge. */
const char *z52_log_lut_menu_short_label(uint32_t idx) {
    static const char k_slot_numbers[][4] = {
        "S02", "S03", "S04", "S05", "S06", "S07", "S08", "S09",
        "S10", "S11", "S12", "S13", "S14", "S15", "S16"
    };
    (void)idx;
    volatile z52_log_lut_state_t *st = z52_log_lut_state();
    log_lut_init_if_needed(st);
    log_lut_sync_from_persist(st);
    (void)log_lut_verify_active_or_invalidate(st);
    uint32_t lang = z52_ui_effective_lang();
    if (st->recovery_state == Z52_LOG_REC_RESELECT || st->recovery_state == Z52_LOG_REC_PENDING) {
        return (lang == FW_LANG_ZH) ? "重选" : "Resel";
    }
    uint32_t m = st->mode;
    if (m == Z52_LOG_LUT_MODE_OFF) return (lang == FW_LANG_ZH) ? "关" : "OFF";
    if (m == Z52_LOG_LUT_MODE_REC709) return "709";
    if (m >= Z52_LOG_LUT_USER_MIN && m <= Z52_LOG_LUT_USER_MAX &&
        st->recovery_state == Z52_LOG_REC_VERIFIED) {
        const volatile char *label = st->active_short;
        if (label[0] == '\0') return k_slot_numbers[m - 2u];
        if (st->active_drive == st->managed_drive) {
            for (uint32_t i = 1u; i < Z52_LOG_LUT_SLOT_COUNT; ++i) {
                if (i == m - 1u || !(st->loaded_mask & (1u << i))) continue;
                uint32_t j = 0;
                while (j < Z52_LOG_LUT_SHORT_CAP && label[j] == st->slot_shorts[i][j]) {
                    if (!label[j]) return k_slot_numbers[m - 2u];
                    ++j;
                }
            }
        }
        return (const char *)(uintptr_t)label;
    }
    return (lang == FW_LANG_ZH) ? "关" : "OFF";
}

/* Panel Row 0 ("Current LUT") right-column value:
 * "关闭"/"OFF", "01: Rec.709", "请重新选择"/"Reselect" (both PENDING & RESELECT), or "S02 <name>". */
const char *z52_log_lut_panel_current_label(uint32_t lang, char *buf, uint32_t cap) {
    if (!buf || cap == 0u) return "";
    volatile z52_log_lut_state_t *st = z52_log_lut_state();
    log_lut_init_if_needed(st);
    log_lut_sync_from_persist(st);
    (void)log_lut_verify_active_or_invalidate(st);

    if (st->recovery_state == Z52_LOG_REC_RESELECT || st->recovery_state == Z52_LOG_REC_PENDING) {
        z52_ui_strlcpy(buf, (lang == FW_LANG_ZH) ? "请重新选择" : "Reselect", cap);
        return buf;
    }
    uint32_t m = st->mode;
    if (m == Z52_LOG_LUT_MODE_REC709) {
        z52_ui_strlcpy(buf, "01: Rec.709", cap);
        return buf;
    }
    if (m < Z52_LOG_LUT_USER_MIN || m > Z52_LOG_LUT_USER_MAX ||
        st->recovery_state != Z52_LOG_REC_VERIFIED) {
        z52_ui_strlcpy(buf, (lang == FW_LANG_ZH) ? "关闭" : "OFF", cap);
        return buf;
    }
    char num[8];
    char name[Z52_LOG_LUT_NAME_CAP];
    for (uint32_t k = 0u; k < Z52_LOG_LUT_NAME_CAP; k++) name[k] = st->active_name[k];
    name[Z52_LOG_LUT_NAME_CAP - 1u] = '\0';

    z52_ui_strlcpy(buf, "S", cap);
    z52_ui_fmt_u32(num, sizeof(num), m, 2u);
    z52_ui_strlcat(buf, num, cap);
    if (name[0] != '\0') {
        z52_ui_strlcat(buf, " ", cap);
        z52_ui_strlcat(buf, name, cap);
    }
    return buf;
}

/* ---- Asset Manager for "Import Video LUT" ---- */

static void log_lut_mgr_prepare_drive(char drive, uint32_t mount_gen) {
    volatile z52_log_lut_state_t *st = z52_log_lut_state();
    log_lut_init_if_needed(st);
    log_lut_scan_drive(st, drive, mount_gen);
}

static int log_lut_mgr_get_slot_info(
    uint32_t slot, char drive, char *name_out, uint32_t name_cap,
    uint32_t *out_full_crc32, uint32_t *out_file_size) {
    if (out_full_crc32) *out_full_crc32 = 0u;
    if (out_file_size) *out_file_size = 0u;
    if (slot < Z52_LOG_LUT_USER_MIN || slot > Z52_LOG_LUT_USER_MAX) return 0;
    volatile z52_log_lut_state_t *st = z52_log_lut_state();
    log_lut_init_if_needed(st);
    char d = z52_browse_norm_drive(drive);
    if (d == '\0') return 0;
    if ((char)st->managed_drive != d && !z52_fs_is_recording_active()) {
        uint32_t mgen = z52_fs_mount_gen(d);
        if ((mgen & 1u) != 0u) log_lut_scan_drive(st, d, mgen);
    }
    uint32_t idx = slot - 1u;
    if ((st->loaded_mask & (1u << idx)) == 0u || (char)st->slot_drive[idx] != d) return 0;
    if (name_out && name_cap > 0u) {
        uint32_t k = 0u;
        while (k + 1u < name_cap && k < Z52_LOG_LUT_NAME_CAP && st->slot_names[idx][k] != '\0') {
            name_out[k] = st->slot_names[idx][k];
            k++;
        }
        name_out[k] = '\0';
    }
    if (out_full_crc32) *out_full_crc32 = st->slot_full_crc[idx];
    if (out_file_size)  *out_file_size  = st->slot_file_size[idx];
    return 1;
}

static int log_lut_mgr_is_slot_in_use(uint32_t slot, char drive) {
    return log_lut_is_slot_in_use_cb(slot, drive, NULL);
}

static int32_t log_lut_mgr_import_file(
    const z52_file_ref_t *file_ref, const z52_slot_ref_t *slot_ref, uint32_t option) {
    if (!file_ref || !slot_ref) return Z52_ASSET_ERR_ARG;
    volatile z52_log_lut_state_t *st = z52_log_lut_state();
    log_lut_init_if_needed(st);

    /* Hold core lut_scratch_lock for the ENTIRE fit + two-phase write + verify transaction */
    if (!z52_lut_scratch_try_lock()) return Z52_ASSET_ERR_BUSY;

    /* Always stage into Z52_LUT_VIDEO_3D_STAGE_VA (NEVER touches active Z52_LUT_VIDEO_3D_VA!) */
    uint8_t *stage = (uint8_t *)(uintptr_t)Z52_LUT_VIDEO_3D_STAGE_VA;
    z52_asset_file_meta_t meta;
    int32_t rc = z52_asset_exec_import_replace(
        z52_asset_svc_global(), &k_video_asset_spec,
        file_ref, slot_ref, option, NULL,
        stage, Z52_LUT_VIDEO_3D_STAGE_SIZE, NULL, 0u, &meta);

    if (rc == Z52_ASSET_OK && slot_ref->slot >= Z52_LOG_LUT_USER_MIN && slot_ref->slot <= Z52_LOG_LUT_USER_MAX) {
        uint32_t slot = slot_ref->slot;
        uint32_t idx  = slot - 1u;
        uint32_t bit  = 1u << idx;
        if ((char)st->managed_drive == slot_ref->drive) {
            st->loaded_mask        |= bit;
            st->imported_mask      |= bit;
            st->slot_crc[idx]       = meta.payload_crc32;
            st->slot_full_crc[idx]  = meta.full_crc32;
            st->slot_file_size[idx] = meta.file_size;
            st->slot_src[idx]       = drive_to_lut_src(slot_ref->drive);
            st->slot_drive[idx]     = (uint8_t)slot_ref->drive;
            st->sd_slot_loaded      = 1u;
            copy_cstr_to_vol(st->slot_names[idx], meta.name, Z52_LOG_LUT_NAME_CAP);
            copy_cstr_to_vol(st->slot_shorts[idx], meta.short_name, Z52_LOG_LUT_SHORT_CAP);
        }
        st->fit_count++;
        z52_mem_wmb();
    }
    z52_lut_scratch_unlock();
    return rc;
}

static int32_t log_lut_mgr_delete_slot(const z52_slot_ref_t *slot_ref) {
    if (!slot_ref) return Z52_ASSET_ERR_ARG;
    int32_t rc = z52_asset_exec_delete(
        z52_asset_svc_global(), &k_video_asset_spec, slot_ref, NULL, NULL, 0u);
    if (rc == Z52_ASSET_OK && slot_ref->slot >= Z52_LOG_LUT_USER_MIN && slot_ref->slot <= Z52_LOG_LUT_USER_MAX) {
        volatile z52_log_lut_state_t *st = z52_log_lut_state();
        if ((char)st->slot_drive[slot_ref->slot - 1u] == slot_ref->drive) {
            log_lut_set_empty_slot(st, slot_ref->slot);
            st->sd_slot_loaded = (st->imported_mask != 0u) ? 1u : 0u;
            z52_mem_wmb();
        }
    }
    return rc;
}

const z52_asset_mgr_desc_t z52_log_lut_mgr_desc = {
    .asset_class      = Z52_ASSET_CLASS_VIDEO_LUT,
    .import_dir       = "IMPORT\\VIDEO",
    .ext_filter       = ".cube",
    .slot_min         = Z52_LOG_LUT_USER_MIN,
    .slot_max         = Z52_LOG_LUT_USER_MAX,
    .on_prepare_drive = log_lut_mgr_prepare_drive,
    .get_slot_info    = log_lut_mgr_get_slot_info,
    .is_slot_in_use   = log_lut_mgr_is_slot_in_use,
    .import_file      = log_lut_mgr_import_file,
    .delete_slot      = log_lut_mgr_delete_slot,
};

/* ---- LiveView HUD (ASSIST) -> (LUT) Icon Selector & Visibility Hooks (Slots 43, 44, 63) ---- */

void z52_log_lut_select_png(const z52_png_select_req_t *req, z52_png_select_res_t *res) {
    if (!req || !res) return;
    uint32_t hud_st = z52_disp_va_get_lut_hud_state();
    if (hud_st == Z52_LUT_HUD_STOCK) return;
    const uint8_t *png = NULL;
    uint32_t       sz  = 0u;
    if (hud_st == Z52_LUT_HUD_SHOW_FC) {
        if (req->variant == Z52_PNG_VARIANT_SOLID) { png = k_z52_png_fc_solid; sz = (uint32_t)sizeof(k_z52_png_fc_solid); }
        else { png = k_z52_png_fc_outline; sz = (uint32_t)sizeof(k_z52_png_fc_outline); }
    } else if (hud_st == Z52_LUT_HUD_SHOW_LUT) {
        if (req->variant == Z52_PNG_VARIANT_SOLID) { png = k_z52_png_lut_solid; sz = (uint32_t)sizeof(k_z52_png_lut_solid); }
        else { png = k_z52_png_lut_outline; sz = (uint32_t)sizeof(k_z52_png_lut_outline); }
    }
    if (png && sz) {
        res->png_data = png;
        res->png_size = sz;
        res->flags    = FW_PNG_ASSET_FLAGS_GRAY8;
        res->replace  = 1u;
    }
}

void z52_log_lut_assist_vis_set_before(uint64_t *regs) {
    if (!regs) return;
    uint32_t hud_st = z52_disp_va_get_lut_hud_state();
    if (hud_st == Z52_LUT_HUD_STOCK) return;
    regs[1] = 1ULL;
    if ((uint32_t)regs[0] == FW_HUD_SLOT_VIEW_ASSIST_STATE) {
        *(volatile uint8_t *)(uintptr_t)FW_HUD_STATE_ASSIST_VIS_VA = 1u;
    }
}

void z52_log_lut_slot45_commit_before(uint64_t *regs) {
    (void)regs;
    uint32_t hud_st  = z52_disp_va_get_lut_hud_state();
    uint32_t changed = z52_disp_va_consume_lut_hud_dirty();
    if (hud_st == Z52_LUT_HUD_SHOW_LUT || hud_st == Z52_LUT_HUD_SHOW_FC) {
        if (changed != 0u || *(volatile uint8_t *)(uintptr_t)(FW_HUD_SLOT_45_E1_VA + 1u) == 0u) {
            *(volatile uint16_t *)(uintptr_t)FW_HUD_SLOT_45_E0_VA = 0x0101u;
            *(volatile uint16_t *)(uintptr_t)FW_HUD_SLOT_45_E1_VA = 0x0101u;
        }
        z52_disp_va_set_lut_hud_forced(1u);
    } else if (z52_disp_va_get_lut_hud_forced() != 0u || changed != 0u) {
        z52_disp_va_set_lut_hud_forced(0u);
        *(volatile uint8_t *)(uintptr_t)FW_HUD_PREV_G11_VA   = 0xFFu;
        *(volatile uint8_t *)(uintptr_t)FW_HUD_SLOT_45_E0_VA = 1u;
        *(volatile uint8_t *)(uintptr_t)FW_HUD_SLOT_45_E1_VA = 1u;
    }
}
