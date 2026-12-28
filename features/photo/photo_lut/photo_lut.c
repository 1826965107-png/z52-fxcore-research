#include "photo_lut.h"
#include "photo_lut_neutral.h"
#include "z52_asset_svc.h"
#include "z52_cam_state.h"
#include "z52_crc32.h"
#include "z52_pc_lut_icon.h"
#include "z52_cube_fit.h"
#include "z52_file_browse.h"
#include "z52_i18n.h"
#include "z52_isp_mipu.h"
#include "z52_lv_pipe.h"
#include "z52_mem.h"
#include "z52_osd.h"
#include "z52_ui_kit.h"

/* Pure-RO Layer-3 16-Slot Photo 3D LUT (Pure 2A Hardware MIPU + Native Neutral Stage-0).
 * All 16 slots are user-managed .ZPL files managed via z52_asset_svc on locked (drive, mount_gen)
 * with P-FS-01 two-phase writes, in-use protection, and 128-bit SD CID + SNOR witness recovery.
 */

#define Z52_PHOTO_STAGE_VA   (Z52_LUT_PHOTO_POOL_VA + 0x10000ULL)
#define Z52_PHOTO_STAGE_CAP  4096u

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

static uint8_t drive_to_lut_src(char drive) {
    char d = z52_browse_norm_drive(drive);
    if (d == 'A') return Z52_LUT_SRC_SD_A;
    if (d == 'B') return Z52_LUT_SRC_SD_B;
    if (d == 'Q') return Z52_LUT_SRC_QEMU_VFS;
    return Z52_LUT_SRC_NONE;
}

static void photo_lut_set_empty_slot(volatile z52_photo_lut_state_t *st, uint32_t slot) {
    if (slot < 1u || slot > Z52_PHOTO_LUT_SLOTS) return;
    uint32_t idx = slot - 1u;
    uint32_t bit = 1u << idx;
    st->loaded_mask        &= ~bit;
    st->imported_mask      &= ~bit;
    st->slot_crc[idx]       = 0u;
    st->slot_full_crc[idx]  = 0u;
    st->slot_file_size[idx] = 0u;
    st->slot_src[idx]       = Z52_LUT_SRC_NONE;
    st->slot_drive[idx]     = 0u;

    char shrt[8], num[8];
    z52_ui_strlcpy(shrt, "S", sizeof(shrt));
    z52_ui_fmt_u32(num, sizeof(num), slot, 2u);
    z52_ui_strlcat(shrt, num, sizeof(shrt));
    copy_str_vol(st->slot_names[idx], Z52_PHOTO_LUT_NAME_CAP, "");
    copy_str_vol(st->slot_shorts[idx], Z52_PHOTO_LUT_SHORT_CAP, shrt);
}

static void photo_lut_init_if_needed(volatile z52_photo_lut_state_t *st) {
    if (st->magic == Z52_PHOTO_LUT_MAGIC && st->version == Z52_PHOTO_LUT_VERSION) return;
    volatile uint8_t *raw = (volatile uint8_t *)st;
    for (uint32_t i = 0u; i < sizeof(z52_photo_lut_state_t); i++) raw[i] = 0u;

    st->version        = Z52_PHOTO_LUT_VERSION;
    st->mode           = Z52_PHOTO_LUT_MODE_OFF;
    st->active_disp    = 0xFFFFFFFFu;
    st->last_mode      = Z52_PHOTO_LUT_MODE_OFF;
    st->strength       = Z52_PHOTO_LUT_STRENGTH_100;
    st->last_strength  = Z52_PHOTO_LUT_STRENGTH_100;
    st->recovery_state = Z52_PHOTO_REC_IDLE;
    for (uint32_t s = 1u; s <= Z52_PHOTO_LUT_SLOTS; s++) {
        photo_lut_set_empty_slot(st, s);
    }
    z52_mem_wmb();
    st->magic = Z52_PHOTO_LUT_MAGIC;
}

static inline uint32_t photo_lut_strength_to_persist(uint32_t s) {
    return (s <= Z52_PHOTO_LUT_STRENGTH_MAX) ? ((s + 1u) & 3u) : 0u;
}

static inline uint32_t photo_lut_strength_from_persist(uint32_t enc) {
    return (enc + 3u) & 3u;
}

/* ---- Managed Asset Service Spec Callbacks ---- */

static int photo_lut_is_slot_in_use_cb(uint32_t slot, char drive, void *feat_ctx) {
    (void)feat_ctx;
    volatile z52_photo_lut_state_t *st = z52_photo_lut_state();
    if (st->magic != Z52_PHOTO_LUT_MAGIC || st->version != Z52_PHOTO_LUT_VERSION) return 0;
    char d = z52_browse_norm_drive(drive);
    if (d == '\0') return 0;
    return (st->mode == slot &&
            st->recovery_state == Z52_PHOTO_REC_VERIFIED &&
            (char)st->active_drive == d) ? 1 : 0;
}

static void photo_fill_meta(
    const uint8_t *buf, uint32_t len, const z52_zpl_header_t *hdr, z52_asset_file_meta_t *out_meta) {
    if (!out_meta) return;
    z52_mem_zero(out_meta, sizeof(*out_meta));
    out_meta->file_size     = len;
    out_meta->full_crc32    = z52_crc32(buf, len);
    out_meta->header_crc32  = z52_crc32(buf, (len >= 64u) ? 64u : len);
    out_meta->payload_crc32 = hdr ? hdr->payload_crc32 : 0u;
    if (hdr) {
        z52_ui_strlcpy(out_meta->name, hdr->name, sizeof(out_meta->name));
        z52_ui_strlcpy(out_meta->short_name, hdr->short_name, sizeof(out_meta->short_name));
    }
    out_meta->name_hash = z52_asset_compute_name_hash(out_meta->name, out_meta->short_name);
}

static int32_t photo_lut_build_candidate_cb(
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
    z52_zpl_header_t hdr;
    int32_t rc = z52_zpl_build_candidate(ref, io, work_buf, work_cap, out_len, &hdr);
    if (rc != Z52_ASSET_OK) return rc;
    photo_fill_meta(work_buf, out_len ? *out_len : 0u, &hdr, out_meta);
    return Z52_ASSET_OK;
}

static int32_t photo_lut_validate_buf_cb(
    const uint8_t         *buf,
    uint32_t               len,
    uint32_t               expected_slot,
    z52_asset_file_meta_t *out_meta,
    void                  *feat_ctx) {
    (void)expected_slot;
    (void)feat_ctx;
    z52_zpl_header_t hdr;
    int32_t rc = z52_zpl_validate_and_decode(buf, len, &hdr, NULL);
    if (rc != Z52_ASSET_OK) return rc;
    photo_fill_meta(buf, len, &hdr, out_meta);
    return Z52_ASSET_OK;
}

static const z52_asset_spec_t k_photo_asset_spec = {
    .asset_class     = Z52_ASSET_CLASS_PHOTO_LUT,
    .slot_min        = 1u,
    .slot_max        = Z52_PHOTO_LUT_SLOTS,
    .cfg_key_id      = Z52_SET_ID_PHOTO_LUT_RECOVERY,
    .import_dir      = "IMPORT\\PHOTO",
    .lib_dir         = "Z52\\LIB\\PHOTO",
    .ext             = "ZPL",
    .is_slot_in_use  = photo_lut_is_slot_in_use_cb,
    .build_candidate = photo_lut_build_candidate_cb,
    .validate_buffer = photo_lut_validate_buf_cb,
    .on_committed    = NULL,
    .feat_ctx        = NULL,
};

static void photo_lut_sync_from_persist(void) {
    volatile z52_photo_lut_state_t *st = z52_photo_lut_state();
    photo_lut_init_if_needed(st);
    if (st->persist_loaded) return;

    int any_ok = 0;
    uint32_t m = Z52_PHOTO_LUT_MODE_OFF;
    int st_slot = z52_setting_read_photo_lut_slot(&m);
    if (st_slot == Z52_SETTING_STATUS_VALID || st_slot == Z52_SETTING_STATUS_OUT_OF_RANGE) {
        st->mode     = m;
        st->tick_div = 0u;
        any_ok       = 1;
        if (m != Z52_PHOTO_LUT_MODE_OFF) {
            st->recovery_state = Z52_PHOTO_REC_PENDING;
            z52_gate_arm_from_menu();
        } else {
            st->recovery_state = Z52_PHOTO_REC_IDLE;
        }
    }

    uint32_t w = 0u;
    if (z52_setting_read_photo_lut_witness(&w) == Z52_SETTING_STATUS_VALID) {
        st->snor_witness = (uint8_t)(w & 3u);
    }

    uint32_t enc = 0u;
    if (z52_setting_read_photo_lut_strength(&enc) == Z52_SETTING_STATUS_VALID) {
        uint32_t s        = photo_lut_strength_from_persist(enc);
        st->strength      = s;
        st->last_strength = s;
        st->tick_div      = 0u;
        any_ok            = 1;
    }

    if (any_ok) {
        st->persist_loaded = 1u;
        z52_mem_wmb();
    }
}

static char photo_lut_pick_browse_drive(volatile z52_photo_lut_state_t *st, uint32_t *out_gen) {
    if (out_gen) *out_gen = 0u;
    /* Prefer active card when a verified user slot is active so selector matches active state */
    char cand[2] = {
        (st->recovery_state == Z52_PHOTO_REC_VERIFIED) ? (char)st->active_drive : (char)st->managed_drive,
        (st->recovery_state == Z52_PHOTO_REC_VERIFIED) ? (char)st->managed_drive : (char)st->active_drive,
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

static void photo_lut_scan_drive(volatile z52_photo_lut_state_t *st, char drive, uint32_t mgen) {
    char d = z52_browse_norm_drive(drive);
    if (d == '\0' || (mgen & 1u) == 0u) {
        for (uint32_t s = 1u; s <= Z52_PHOTO_LUT_SLOTS; s++) {
            photo_lut_set_empty_slot(st, s);
        }
        st->managed_drive     = 0u;
        st->managed_mount_gen = 0u;
        st->scan_done         = 1u;
        st->rescan_req        = 0u;
        z52_mem_wmb();
        return;
    }

    if (!z52_lut_scratch_try_lock()) return;

    uint8_t *stage = (uint8_t *)(uintptr_t)Z52_PHOTO_STAGE_VA;
    uint32_t vfs_gen = z52_lut_vfs_generation();

    for (uint32_t slot = 1u; slot <= Z52_PHOTO_LUT_SLOTS; slot++) {
        uint32_t idx = slot - 1u;
        uint32_t bit = 1u << idx;
        if (z52_asset_is_slot_write_locked(z52_asset_svc_global(), Z52_ASSET_CLASS_PHOTO_LUT, slot, d)) {
            continue;
        }
        uint32_t flen = 0u;
        z52_asset_file_meta_t meta;
        int32_t rc = z52_asset_read_slot_file(
            &k_photo_asset_spec, d, mgen, slot, NULL, stage, Z52_PHOTO_STAGE_CAP, &flen, &meta);
        if (rc == Z52_ASSET_OK) {
            /* Do NOT overwrite active slot grades in pool when scanning a different drive */
            int protect_active = (st->mode == slot &&
                                  st->recovery_state == Z52_PHOTO_REC_VERIFIED &&
                                  (char)st->active_drive != d);
            z52_mipu_grade_t *grades = protect_active ? NULL : z52_photo_lut_slot_grades(slot);
            if (z52_zpl_validate_and_decode(stage, flen, NULL, grades) == Z52_CUBE_OK) {
                st->loaded_mask        |= bit;
                st->imported_mask      |= bit;
                st->slot_crc[idx]       = meta.payload_crc32;
                st->slot_full_crc[idx]  = meta.full_crc32;
                st->slot_file_size[idx] = meta.file_size;
                st->slot_src[idx]       = drive_to_lut_src(d);
                st->slot_drive[idx]     = (uint8_t)d;
                copy_str_vol(st->slot_names[idx], Z52_PHOTO_LUT_NAME_CAP, meta.name);
                copy_str_vol(st->slot_shorts[idx], Z52_PHOTO_LUT_SHORT_CAP, meta.short_name);
                continue;
            }
            st->load_errors++;
        } else if (rc != Z52_ASSET_ERR_NOT_FOUND && rc != Z52_ASSET_ERR_STALE_MOUNT) {
            st->load_errors++;
        }
        photo_lut_set_empty_slot(st, slot);
    }

    z52_lut_scratch_unlock();

    st->managed_drive     = (uint8_t)d;
    st->managed_mount_gen = mgen;
    st->last_vfs_gen      = vfs_gen;
    st->scan_done         = 1u;
    st->rescan_req        = 0u;
    st->tick_div          = 0u;
    z52_mem_wmb();
}

static const z52_mipu_grade_t *photo_lut_get_grade(
    volatile const z52_photo_lut_state_t *st, uint32_t mode, uint32_t strength) {
    if (mode < 1u || mode > Z52_PHOTO_LUT_SLOTS) return NULL;
    if (st->recovery_state != Z52_PHOTO_REC_VERIFIED) return NULL;
    if (strength > Z52_PHOTO_LUT_STRENGTH_MAX) strength = Z52_PHOTO_LUT_STRENGTH_100;
    const z52_mipu_grade_t *grades = z52_photo_lut_slot_grades(mode);
    if (!grades) return NULL;
    const z52_mipu_grade_t *g = &grades[strength];
    if ((g->flags & Z52_MIPU_GRADE_VALID) == 0u) return NULL;
    return g;
}

static void photo_lut_publish_grade(volatile z52_photo_lut_state_t *st, uint32_t mode, uint32_t strength) {
    const z52_mipu_grade_t *grade = photo_lut_get_grade(st, mode, strength);
    if (grade != NULL) {
        uint32_t grade_key = (z52_lv_pipe_get_lut_gen() << 2) | (strength & 3u);
        z52_isp_mipu_set_native_pc(k_z52_neutral_recipe, NULL);
        z52_isp_mipu_set_base_profile(Z52_MIPU_BASE_NEUTRAL);
        z52_isp_mipu_set_grade(grade, grade_key, Z52_MIPU_SHOOT_PHOTO_ONLY);
    } else {
        z52_isp_mipu_clear();
    }
}

static int photo_lut_active_volume_alive(volatile const z52_photo_lut_state_t *st) {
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

static void photo_lut_try_recover(volatile z52_photo_lut_state_t *st) {
    if (st->recovery_state != Z52_PHOTO_REC_PENDING) return;
    if (st->mode < 1u || st->mode > Z52_PHOTO_LUT_SLOTS) {
        st->recovery_state = Z52_PHOTO_REC_IDLE;
        return;
    }
    if (z52_fs_is_recording_active()) return;
    if (!z52_lut_scratch_try_lock()) return;

    uint8_t *stage = (uint8_t *)(uintptr_t)Z52_PHOTO_STAGE_VA;
    char     rec_drv = '\0';
    uint32_t rec_gen = 0u;
    uint8_t  rec_cid[16];
    uint8_t  rec_has_cid = 0u;
    uint32_t rec_len = 0u;
    z52_asset_file_meta_t meta;

    int32_t rrc = z52_asset_recover_selection(
        z52_asset_svc_global(), &k_photo_asset_spec,
        st->mode, st->snor_witness, NULL,
        stage, Z52_PHOTO_STAGE_CAP,
        &rec_drv, &rec_gen, rec_cid, &rec_has_cid, &rec_len, &meta);

    if (rrc == Z52_ASSET_RECOVER_OK) {
        uint32_t slot = st->mode;
        z52_mipu_grade_t *grades = z52_photo_lut_slot_grades(slot);
        if (z52_zpl_validate_and_decode(stage, rec_len, NULL, grades) == Z52_CUBE_OK) {
            uint32_t idx = slot - 1u;
            uint32_t bit = 1u << idx;
            st->loaded_mask        |= bit;
            st->imported_mask      |= bit;
            st->slot_crc[idx]       = meta.payload_crc32;
            st->slot_full_crc[idx]  = meta.full_crc32;
            st->slot_file_size[idx] = meta.file_size;
            st->slot_src[idx]       = drive_to_lut_src(rec_drv);
            st->slot_drive[idx]     = (uint8_t)rec_drv;
            copy_str_vol(st->slot_names[idx], Z52_PHOTO_LUT_NAME_CAP, meta.name);
            copy_str_vol(st->slot_shorts[idx], Z52_PHOTO_LUT_SHORT_CAP, meta.short_name);

            st->active_drive      = (uint8_t)rec_drv;
            st->active_mount_gen  = rec_gen;
            st->active_has_cid    = rec_has_cid;
            for (uint32_t i = 0u; i < 16u; i++) st->active_cid[i] = rec_has_cid ? rec_cid[i] : 0u;
            copy_str_vol(st->active_short, Z52_PHOTO_LUT_SHORT_CAP, meta.short_name);
            st->managed_drive     = (uint8_t)rec_drv;
            st->managed_mount_gen = rec_gen;
            st->recovery_state    = Z52_PHOTO_REC_VERIFIED;
            st->last_mode         = 0xFFFFFFFFu;
        } else {
            st->recovery_state = Z52_PHOTO_REC_RESELECT;
        }
    } else if (rrc == Z52_ASSET_RECOVER_RESELECT) {
        st->recovery_state = Z52_PHOTO_REC_RESELECT;
    }

    z52_lut_scratch_unlock();
    z52_mem_wmb();
}

void z52_photo_lut_tick(void) {
    volatile z52_photo_lut_state_t *st = z52_photo_lut_state();
    photo_lut_init_if_needed(st);
    photo_lut_sync_from_persist();

    if (!z52_feature_enabled(Z52_FEAT_PHOTO_LUT)) {
        z52_isp_mipu_clear();
        z52_core_ram()->osd.active_mask &= ~Z52_OSD_OWNER_PHOTO_LUT;
        st->osd_painted = 0u;
        return;
    }

    z52_asset_ensure_dirs(1u << 1, "IMPORT\\PHOTO", "Z52\\LIB\\PHOTO", NULL);
    if (!z52_fs_is_recording_active()) {
        (void)z52_asset_cfg_sync(z52_asset_svc_global(), NULL);
    }

    uint32_t mode = st->mode;
    if (mode > Z52_PHOTO_LUT_MODE_MAX) {
        mode = Z52_PHOTO_LUT_MODE_OFF;
        st->mode = mode;
        st->recovery_state = Z52_PHOTO_REC_IDLE;
    }
    uint32_t strength = st->strength;
    if (strength > Z52_PHOTO_LUT_STRENGTH_MAX) {
        strength = Z52_PHOTO_LUT_STRENGTH_100;
        st->strength = strength;
    }

    if (mode == Z52_PHOTO_LUT_MODE_OFF) {
        z52_isp_mipu_clear();
        z52_core_ram()->osd.active_mask &= ~Z52_OSD_OWNER_PHOTO_LUT;
        st->osd_painted    = 0u;
        st->last_mode      = mode;
        st->recovery_state = Z52_PHOTO_REC_IDLE;
        return;
    }

    /* Persisted user slot recovery before applying any grade */
    if (st->recovery_state == Z52_PHOTO_REC_PENDING) {
        photo_lut_try_recover(st);
    }

    /* Detect live eject or physical card swap on the active volume */
    if (st->recovery_state == Z52_PHOTO_REC_VERIFIED && !photo_lut_active_volume_alive(st)) {
        st->recovery_state = Z52_PHOTO_REC_RESELECT;
        st->active_drive   = 0u;
        st->active_mount_gen = 0u;
        st->active_has_cid = 0u;
        copy_str_vol(st->active_short, Z52_PHOTO_LUT_SHORT_CAP, "");
        st->scan_done      = 0u;
        z52_isp_mipu_clear();
        z52_core_ram()->osd.active_mask &= ~Z52_OSD_OWNER_PHOTO_LUT;
        st->osd_painted = 0u;
        z52_mem_wmb();
        return;
    }

    if (st->recovery_state != Z52_PHOTO_REC_VERIFIED) {
        z52_isp_mipu_clear();
        z52_core_ram()->osd.active_mask &= ~Z52_OSD_OWNER_PHOTO_LUT;
        st->osd_painted = 0u;
        return;
    }

    if (mode != st->last_mode || strength != st->last_strength ||
        z52_isp_mipu_ram()->active == 0u) {
        st->last_mode     = mode;
        st->last_strength = strength;
        (void)z52_lv_pipe_bump_lut_gen();
        photo_lut_publish_grade(st, mode, strength);
    }
}

void z52_photo_lut_menu_pick(uint32_t mode) {
    if (mode > Z52_PHOTO_LUT_MODE_MAX) mode = Z52_PHOTO_LUT_MODE_OFF;
    volatile z52_photo_lut_state_t *st = z52_photo_lut_state();
    photo_lut_init_if_needed(st);
    photo_lut_sync_from_persist();

    if (mode == Z52_PHOTO_LUT_MODE_OFF) {
        st->persist_loaded   = 1u;
        st->mode             = Z52_PHOTO_LUT_MODE_OFF;
        st->last_mode        = Z52_PHOTO_LUT_MODE_OFF;
        st->active_drive     = 0u;
        st->active_mount_gen = 0u;
        st->active_has_cid   = 0u;
        copy_str_vol(st->active_short, Z52_PHOTO_LUT_SHORT_CAP, "");
        st->snor_witness     = 0u;
        st->recovery_state   = Z52_PHOTO_REC_IDLE;
        st->tick_div         = 0u;
        (void)z52_lv_pipe_bump_lut_gen();
        z52_isp_mipu_clear();
        z52_core_ram()->osd.active_mask &= ~Z52_OSD_OWNER_PHOTO_LUT;
        st->osd_painted = 0u;
        z52_mem_wmb();

        (void)z52_asset_clear_selection(z52_asset_svc_global(), &k_photo_asset_spec, NULL);
        (void)z52_setting_set_photo_lut_witness(0u);
        (void)z52_setting_set_photo_lut_slot(Z52_PHOTO_LUT_MODE_OFF);
        st->persist_saves++;
        return;
    }

    if ((st->loaded_mask & (1u << (mode - 1u))) == 0u) return;

    char drive = (char)st->slot_drive[mode - 1u];
    uint32_t mgen = (drive != '\0' && drive == (char)st->managed_drive)
        ? st->managed_mount_gen
        : z52_fs_mount_gen(drive);
    if (drive == '\0' || (mgen & 1u) == 0u) return;
    if (z52_asset_is_slot_write_locked(z52_asset_svc_global(), Z52_ASSET_CLASS_PHOTO_LUT, mode, drive)) {
        return;
    }

    if (!z52_lut_scratch_try_lock()) return;
    uint8_t *stage = (uint8_t *)(uintptr_t)Z52_PHOTO_STAGE_VA;
    uint8_t  new_witness = 0u;
    z52_asset_file_meta_t meta;
    z52_asset_recovery_rec_t rec;

    int32_t crc = z52_asset_confirm_selection(
        z52_asset_svc_global(), &k_photo_asset_spec,
        drive, mgen, mode, st->snor_witness, NULL,
        stage, Z52_PHOTO_STAGE_CAP, &new_witness, &meta, &rec);
    if (crc != Z52_ASSET_SEL_OK && crc != Z52_ASSET_SEL_PENDING_CFG) {
        z52_lut_scratch_unlock();
        return;
    }

    z52_mipu_grade_t *grades = z52_photo_lut_slot_grades(mode);
    int32_t drc = z52_zpl_validate_and_decode(stage, meta.file_size, NULL, grades);
    z52_lut_scratch_unlock();
    if (drc != Z52_CUBE_OK) return;

    uint32_t idx = mode - 1u;
    st->persist_loaded     = 1u;
    st->mode               = mode;
    st->last_mode          = mode;
    st->snor_witness       = new_witness;
    st->active_drive       = (uint8_t)drive;
    st->active_mount_gen   = mgen;
    st->active_has_cid     = (rec.flags & Z52_ASSET_REC_F_HAS_CID) ? 1u : 0u;
    for (uint32_t i = 0u; i < 16u; i++) st->active_cid[i] = rec.cid[i];
    copy_str_vol(st->active_short, Z52_PHOTO_LUT_SHORT_CAP, meta.short_name);
    st->recovery_state     = Z52_PHOTO_REC_VERIFIED;
    st->slot_crc[idx]      = meta.payload_crc32;
    st->slot_full_crc[idx] = meta.full_crc32;
    st->slot_file_size[idx]= meta.file_size;
    st->slot_src[idx]      = drive_to_lut_src(drive);
    st->slot_drive[idx]    = (uint8_t)drive;
    st->tick_div           = 0u;

    (void)z52_lv_pipe_bump_lut_gen();
    z52_gate_arm_from_menu();
    uint32_t strength = st->strength;
    if (strength > Z52_PHOTO_LUT_STRENGTH_MAX) strength = Z52_PHOTO_LUT_STRENGTH_100;
    photo_lut_publish_grade(st, mode, strength);
    z52_mem_wmb();

    (void)z52_setting_set_photo_lut_witness((uint32_t)new_witness);
    (void)z52_setting_set_photo_lut_slot(mode);
    st->persist_saves++;
}

/* ---- 16-Slot Scrolling Selector ---- */

static uint32_t photo_lut_pager_active(void) {
    volatile z52_photo_lut_state_t *st = z52_photo_lut_state();
    photo_lut_init_if_needed(st);
    photo_lut_sync_from_persist();
    if (st->mode >= 1u) {
        if (st->recovery_state != Z52_PHOTO_REC_VERIFIED) return 0u;
        if (st->managed_drive != 0u && st->active_drive != st->managed_drive) return 0u;
    }
    return (st->mode <= Z52_PHOTO_LUT_MODE_MAX) ? st->mode : 0u;
}

static void photo_lut_pager_format(uint32_t item_idx, char *out, uint32_t cap) {
    if (item_idx == 0u) {
        z52_ui_strlcpy(out, (z52_ui_effective_lang() == FW_LANG_ZH) ? "关闭" : "OFF", cap);
        return;
    }
    volatile z52_photo_lut_state_t *st = z52_photo_lut_state();
    char num[8];
    z52_ui_fmt_u32(num, sizeof(num), item_idx, 2u);
    z52_ui_strlcpy(out, num, cap);
    z52_ui_strlcat(out, ": ", cap);
    uint32_t idx = item_idx - 1u;
    if ((st->loaded_mask & (1u << idx)) != 0u && st->slot_names[idx][0] != '\0') {
        char tmp[Z52_PHOTO_LUT_NAME_CAP];
        for (uint32_t k = 0u; k < Z52_PHOTO_LUT_NAME_CAP; k++) tmp[k] = st->slot_names[idx][k];
        tmp[Z52_PHOTO_LUT_NAME_CAP - 1u] = '\0';
        z52_ui_strlcat(out, tmp, cap);
    } else {
        out[0] = 0;
    }
}

static const z52_ui_pager_desc_t k_photo_lut_pager = {
    .total_items = Z52_PHOTO_LUT_SLOTS + 1u,
    .get_active  = photo_lut_pager_active,
    .on_select   = z52_photo_lut_menu_pick,
    .format_item = photo_lut_pager_format,
};

uint32_t z52_photo_lut_menu_get(void) {
    return photo_lut_pager_active();
}

void z52_photo_lut_menu_on_open(void) {
    volatile z52_photo_lut_state_t *st = z52_photo_lut_state();
    photo_lut_init_if_needed(st);
    photo_lut_sync_from_persist();
    uint32_t mgen = 0u;
    char drv = photo_lut_pick_browse_drive(st, &mgen);
    photo_lut_scan_drive(st, drv, mgen);
    z52_ui_pager_open(&k_photo_lut_pager);
}

int z52_photo_lut_select_slot(uint32_t row) {
    return z52_ui_pager_pick(&k_photo_lut_pager, row);
}

const char *z52_photo_lut_menu_option_label(uint32_t row) {
    return z52_ui_pager_row_label(&k_photo_lut_pager, row);
}

const char *z52_photo_lut_menu_short_label(uint32_t idx) {
    (void)idx;
    volatile z52_photo_lut_state_t *st = z52_photo_lut_state();
    photo_lut_init_if_needed(st);
    photo_lut_sync_from_persist();
    uint32_t m = st->mode;
    uint32_t lang = z52_ui_effective_lang();
    if (m == 0u) return (lang == FW_LANG_ZH) ? "关" : "OFF";
    if (st->recovery_state == Z52_PHOTO_REC_RESELECT) {
        return (lang == FW_LANG_ZH) ? "重选" : "Resel";
    }
    if (st->recovery_state != Z52_PHOTO_REC_VERIFIED) {
        return (lang == FW_LANG_ZH) ? "关" : "OFF";
    }
    if (m <= Z52_PHOTO_LUT_SLOTS) {
        const char *p = (const char *)(uintptr_t)&st->active_short[0];
        if (p[0] != '\0') return p;
    }
    return "LUT";
}

/* ---- Strength Menu ---- */

uint32_t z52_photo_lut_strength_menu_get(void) {
    volatile z52_photo_lut_state_t *st = z52_photo_lut_state();
    photo_lut_init_if_needed(st);
    photo_lut_sync_from_persist();
    uint32_t s = st->strength;
    return (s <= Z52_PHOTO_LUT_STRENGTH_MAX) ? s : Z52_PHOTO_LUT_STRENGTH_100;
}

int z52_photo_lut_strength_menu_pick(uint32_t idx) {
    if (idx > Z52_PHOTO_LUT_STRENGTH_MAX) idx = Z52_PHOTO_LUT_STRENGTH_100;
    volatile z52_photo_lut_state_t *st = z52_photo_lut_state();
    photo_lut_init_if_needed(st);
    photo_lut_sync_from_persist();
    st->persist_loaded = 1u;
    st->strength       = idx;
    st->last_strength  = idx;
    st->tick_div       = 0u;
    (void)z52_lv_pipe_bump_lut_gen();
    if (st->mode != Z52_PHOTO_LUT_MODE_OFF && st->recovery_state == Z52_PHOTO_REC_VERIFIED) {
        photo_lut_publish_grade(st, st->mode, idx);
    }
    z52_mem_wmb();
    (void)z52_setting_set_photo_lut_strength(photo_lut_strength_to_persist(idx));
    st->persist_saves++;
    return 0;
}

/* ---- Asset Manager for "Import Photo LUT" ---- */

static void photo_lut_mgr_prepare_drive(char drive, uint32_t mount_gen) {
    volatile z52_photo_lut_state_t *st = z52_photo_lut_state();
    photo_lut_init_if_needed(st);
    photo_lut_scan_drive(st, drive, mount_gen);
}

static int photo_lut_mgr_get_slot_info(
    uint32_t slot, char drive, char *name_out, uint32_t name_cap,
    uint32_t *out_full_crc32, uint32_t *out_file_size) {
    if (out_full_crc32) *out_full_crc32 = 0u;
    if (out_file_size) *out_file_size = 0u;
    if (slot < 1u || slot > Z52_PHOTO_LUT_SLOTS) return 0;
    volatile z52_photo_lut_state_t *st = z52_photo_lut_state();
    photo_lut_init_if_needed(st);
    char d = z52_browse_norm_drive(drive);
    if (d == '\0') return 0;
    if ((char)st->managed_drive != d && !z52_fs_is_recording_active()) {
        uint32_t mgen = z52_fs_mount_gen(d);
        if ((mgen & 1u) != 0u) photo_lut_scan_drive(st, d, mgen);
    }
    uint32_t idx = slot - 1u;
    if ((st->loaded_mask & (1u << idx)) == 0u || (char)st->slot_drive[idx] != d) return 0;
    if (name_out && name_cap > 0u) {
        uint32_t k = 0u;
        while (k + 1u < name_cap && k < Z52_PHOTO_LUT_NAME_CAP && st->slot_names[idx][k] != '\0') {
            name_out[k] = st->slot_names[idx][k];
            k++;
        }
        name_out[k] = '\0';
    }
    if (out_full_crc32) *out_full_crc32 = st->slot_full_crc[idx];
    if (out_file_size)  *out_file_size  = st->slot_file_size[idx];
    return 1;
}

static int photo_lut_mgr_is_slot_in_use(uint32_t slot, char drive) {
    return photo_lut_is_slot_in_use_cb(slot, drive, NULL);
}

static int32_t photo_lut_mgr_import_file(
    const z52_file_ref_t *file_ref, const z52_slot_ref_t *slot_ref, uint32_t option) {
    if (!file_ref || !slot_ref) return Z52_ASSET_ERR_ARG;
    volatile z52_photo_lut_state_t *st = z52_photo_lut_state();
    photo_lut_init_if_needed(st);

    /* Hold core lut_scratch_lock for the ENTIRE fit + two-phase write + verify + decode */
    if (!z52_lut_scratch_try_lock()) return Z52_ASSET_ERR_BUSY;

    uint8_t *stage = (uint8_t *)(uintptr_t)Z52_PHOTO_STAGE_VA;
    z52_asset_file_meta_t meta;
    int32_t rc = z52_asset_exec_import_replace(
        z52_asset_svc_global(), &k_photo_asset_spec,
        file_ref, slot_ref, option, NULL,
        stage, Z52_PHOTO_STAGE_CAP, NULL, 0u, &meta);

    if (rc == Z52_ASSET_OK && slot_ref->slot >= 1u && slot_ref->slot <= Z52_PHOTO_LUT_SLOTS) {
        uint32_t slot = slot_ref->slot;
        uint32_t idx  = slot - 1u;
        uint32_t bit  = 1u << idx;
        int protect_active = (st->mode == slot &&
                              st->recovery_state == Z52_PHOTO_REC_VERIFIED &&
                              (char)st->active_drive != slot_ref->drive);
        if (!protect_active) {
            (void)z52_zpl_validate_and_decode(
                stage, meta.file_size, NULL, z52_photo_lut_slot_grades(slot));
        }
        if ((char)st->managed_drive == slot_ref->drive) {
            st->loaded_mask        |= bit;
            st->imported_mask      |= bit;
            st->slot_crc[idx]       = meta.payload_crc32;
            st->slot_full_crc[idx]  = meta.full_crc32;
            st->slot_file_size[idx] = meta.file_size;
            st->slot_src[idx]       = drive_to_lut_src(slot_ref->drive);
            st->slot_drive[idx]     = (uint8_t)slot_ref->drive;
            copy_str_vol(st->slot_names[idx], Z52_PHOTO_LUT_NAME_CAP, meta.name);
            copy_str_vol(st->slot_shorts[idx], Z52_PHOTO_LUT_SHORT_CAP, meta.short_name);
        }
        z52_mem_wmb();
    }
    z52_lut_scratch_unlock();
    return rc;
}

static int32_t photo_lut_mgr_delete_slot(const z52_slot_ref_t *slot_ref) {
    if (!slot_ref) return Z52_ASSET_ERR_ARG;
    int32_t rc = z52_asset_exec_delete(
        z52_asset_svc_global(), &k_photo_asset_spec, slot_ref, NULL, NULL, 0u);
    if (rc == Z52_ASSET_OK && slot_ref->slot >= 1u && slot_ref->slot <= Z52_PHOTO_LUT_SLOTS) {
        volatile z52_photo_lut_state_t *st = z52_photo_lut_state();
        if ((char)st->slot_drive[slot_ref->slot - 1u] == slot_ref->drive) {
            photo_lut_set_empty_slot(st, slot_ref->slot);
            z52_mem_wmb();
        }
    }
    return rc;
}

const z52_asset_mgr_desc_t z52_photo_lut_mgr_desc = {
    .asset_class      = Z52_ASSET_CLASS_PHOTO_LUT,
    .import_dir       = "IMPORT\\PHOTO",
    .ext_filter       = ".cube",
    .slot_min         = 1u,
    .slot_max         = Z52_PHOTO_LUT_SLOTS,
    .on_prepare_drive = photo_lut_mgr_prepare_drive,
    .get_slot_info    = photo_lut_mgr_get_slot_info,
    .is_slot_in_use   = photo_lut_mgr_is_slot_in_use,
    .import_file      = photo_lut_mgr_import_file,
    .delete_slot      = photo_lut_mgr_delete_slot,
};

/* ---- LiveView HUD Picture Control -> [PC] LUT Icon Selector (Slot 43 common PNG service) ---- */

void z52_photo_lut_select_png(const z52_png_select_req_t *req, z52_png_select_res_t *res) {
    if (!req || !res) return;
    res->bypass_cache = 1u;

    if (!z52_cam_is_photo_mode()) return;
    volatile z52_isp_mipu_ram_t *mipu = z52_isp_mipu_ram();
    if (mipu->magic != Z52_ISP_MIPU_MAGIC || mipu->active == 0u) return;

    int is_solid = (req->variant == Z52_PNG_VARIANT_SOLID);
    res->png_data = is_solid ? k_z52_png_pc_lut_solid : k_z52_png_pc_lut_outline;
    res->png_size = is_solid ? (uint32_t)sizeof(k_z52_png_pc_lut_solid)
                             : (uint32_t)sizeof(k_z52_png_pc_lut_outline);
    res->flags    = FW_PNG_ASSET_FLAGS_GRAY8;
    res->replace  = 1u;
}
