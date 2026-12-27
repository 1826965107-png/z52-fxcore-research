/*
 * Continuous Live Photo — Playback Delete Synchronization & Companion Cleanup.
 *
 * Pure-RO (data=0 B, bss=0 B), zero resident Loader modifications:
 *   - Shared helper z52_lp_unlink_companions() cleans managed DCIM/100LIVE_/
 *     companions (LIVE####.MOV, LIVE####.JPG, LVP_####.JPG) for one 4-digit file number.
 *   - Path A: tracks the currently viewed single-playback photo and unlinks its
 *     companions immediately when removed from stock DCF + filesystem.
 *   - Path B: detects any stock DCF total file-count decrease (single/multi/grid/
 *     delete-all) and sweeps orphaned DCIM/100LIVE_/ files across up to 16 passes
 *     (512 entries) using a surviving-entry cursor (recon_skip).
 */
#include "live_photo_internal.h"

uint32_t z52_lp_unlink_companions(char drive, uint32_t file_num) {
    char p[Z52_LP_PB_REAL_PATH_CAP];
    uint32_t removed = 0u;
    if (z52_lp_pb_format_real_mov_path(drive, file_num, p)) {
        if (fw_fs_unlink(p) == 0) removed++;
        p[26] = 'J'; p[27] = 'P'; p[28] = 'G'; /* LIVE####.JPG */
        if (fw_fs_unlink(p) == 0) removed++;
    }
    if (z52_lp_pb_format_real_android_path(drive, file_num, p)) {
        if (fw_fs_unlink(p) == 0) removed++;
    }
    return removed;
}

static void lp_pb_cache_invalidate_mgen(z52_lp_pb_state_t *pb, uint32_t mgen) {
    for (uint32_t i = 0u; i < Z52_LP_PB_CACHE_SLOTS; i++) {
        if (pb->cache[i].valid && pb->cache[i].mount_gen == mgen) {
            __atomic_store_n(&pb->cache[i].valid, 0u, __ATOMIC_RELEASE);
        }
    }
}

static inline int lp_pb_is_live_dir_entry(uint32_t dir_num, const uint8_t *ent) {
    if (dir_num != FW_DCF_LIVE_DIR_NUM) return 0;
    const volatile char *s = (const volatile char *)(ent + FW_DCF_DIRENT_SUFFIX_OFF);
    return (s[0] == 'L' && s[1] == 'I' && s[2] == 'V' && s[3] == 'E' && s[4] == '_') ? 1 : 0;
}

/* Unified stock DCF dir_table scanner on card (0='A', 1='B'), skipping DCIM/100LIVE_/.
 *   - find_file_num == 0: sums total stock files into *out_total; returns 1 on valid slot, 0 otherwise.
 *   - find_file_num != 0: checks whether any scanned stock dir holds find_file_num (any ext);
 *                         fails safe (returns 1) when slot is unmapped or file_num is out of range.
 * Sets *out_all_scanned = 0 if slot is unmapped or any valid stock dir is not yet scanned. */
static int lp_pb_dcf_scan_stock(uint32_t card, uint32_t find_file_num,
                                uint32_t *out_total, int *out_all_scanned) {
    if (out_total) *out_total = 0u;
    *out_all_scanned = 0;
    if (card > 1u || (find_file_num != 0u && find_file_num > 9999u)) {
        return (find_file_num != 0u) ? 1 : 0;
    }
    uintptr_t slot = ((const volatile uintptr_t *)(uintptr_t)FW_DCF_SLOT_PTRS_VA)[card];
    if ((slot & 7u) != 0u || z52_mem_to_pa((uint64_t)slot, FW_DCF_SLOT_SPAN_BYTES) == 0ULL) {
        return (find_file_num != 0u) ? 1 : 0;
    }
    lp_fw_dcf_lock();
    void *mtx = (void *)(slot + FW_DCF_SLOT_MUTEX_OFF);
    lp_fw_dcf_slot_lock(mtx);
    const uint8_t *dir_table = (const uint8_t *)(slot + FW_DCF_VOL_DIRTBL_OFF);
    const volatile uint32_t *bm = (const volatile uint32_t *)(const void *)dir_table;
    uint32_t total = 0u;
    int found = 0;
    int all_scanned = 1;
    for (uint32_t w = 0u; w < 29u && !found; w++) {
        uint32_t bits = bm[w];
        while (bits != 0u) {
            uint32_t b = (uint32_t)__builtin_ctz(bits);
            bits &= bits - 1u;
            uint32_t dir_num = (w << 5) + b + FW_DCF_DIRTBL_BITMAP_BASE;
            if (dir_num < FW_DCF_DIRTBL_MIN_DIR || dir_num > FW_DCF_DIRTBL_MAX_DIR) continue;
            const uint8_t *ent = dir_table + FW_DCF_DIRTBL_ENTRY100_OFF +
                                 (dir_num - FW_DCF_DIRTBL_MIN_DIR) * FW_DCF_DIRTBL_ENTRY_STRIDE;
            if (lp_pb_is_live_dir_entry(dir_num, ent)) continue;
            uint8_t flags = *(const volatile uint8_t *)(ent + FW_DCF_DIRENT_FLAGS_OFF);
            if ((flags & 0x01u) == 0u) continue;
            if ((flags & 0x04u) == 0u) {
                all_scanned = 0;
                continue;
            }
            if (find_file_num == 0u) {
                total += (uint32_t)(*(const volatile uint16_t *)(const void *)(ent + FW_DCF_DIRENT_COUNT_OFF));
            } else {
                void *dir = lp_fw_dcf_slot_find_dir((void *)slot, dir_num);
                if (!dir) continue;
                uint32_t wfid = ((card & 3u) << 29) | ((dir_num & 0x3FFu) << 19) |
                                ((find_file_num & 0x3FFFu) << 5) | FW_DCF_EXT_ANY;
                if (lp_fw_dcf_dir_find_node(dir, wfid) != (void *)0) {
                    found = 1;
                    break;
                }
            }
        }
    }
    lp_fw_dcf_slot_unlock(mtx);
    lp_fw_dcf_unlock();
    if (out_total) *out_total = total;
    *out_all_scanned = all_scanned;
    return (find_file_num == 0u) ? 1 : found;
}

static int32_t lp_pb_enum_live_cb(const void *entry) {
    if (!entry) return 1;
    const uint8_t *e = (const uint8_t *)entry;
    if ((e[0x20Eu] & 0x10u) != 0u) return 0; /* Regular files only */
    char name[16];
    uint32_t n = 0u;
    while (n < 13u && e[n] != 0u) { name[n] = (char)e[n]; n++; }
    name[n] = '\0';
    uint32_t fnum = 0u;
    if (!z52_lp_pb_parse_live_filename(name, &fnum)) return 0;
    z52_lp_pb_state_t *pb = &lp_state()->pb;
    if (pb->recon_seen < pb->recon_skip) {
        pb->recon_seen++;
        return 0;
    }
    pb->recon_seen++;
    if (pb->recon_count >= Z52_LP_PB_RECON_BATCH) {
        pb->recon_more = 1u;
        return 1;
    }
    z52_mem_copy64(pb->recon_names[pb->recon_count], name, 13u);
    pb->recon_count++;
    return 0;
}

static inline int lp_pb_recon_should_abort(const z52_live_photo_state_t *st, char drive, uint32_t mgen) {
    return (z52_fs_mount_gen(drive) != mgen || z52_cam_is_recording() ||
            __atomic_load_n(&st->pb.redirect_active, __ATOMIC_ACQUIRE) != Z52_LP_PB_REDIR_IDLE ||
            __atomic_load_n(&st->mux_state, __ATOMIC_ACQUIRE) != Z52_LIVE_MUX_IDLE ||
            __atomic_load_n(&st->capture_state, __ATOMIC_ACQUIRE) != Z52_LIVE_CAP_IDLE) ? 1 : 0;
}

/* Reconcile DCIM/100LIVE_/ against live stock DCF index after in-camera deletion.
 * Runs strictly on background mux_task when capture & mux are idle and card mount_gen matches. */
static void lp_pb_reconcile_live_dir(z52_live_photo_state_t *st, uint32_t card, uint32_t mgen) {
    z52_lp_pb_state_t *pb = &st->pb;
    char drive = (card == 1u) ? 'B' : 'A';
    if (lp_pb_recon_should_abort(st, drive, mgen)) return;

    char dir_live[24];
    dir_live[0] = drive; dir_live[1] = ':'; dir_live[2] = '\\';
    z52_mem_copy64(dir_live + 3, "DCIM\\100LIVE_", 14u);

    uint32_t removed_total = 0u;
    pb->recon_skip = 0u;
    for (uint32_t pass = 0u; pass < 16u; pass++) {
        if (lp_pb_recon_should_abort(st, drive, mgen)) break;
        pb->recon_count = 0u;
        pb->recon_seen = 0u;
        pb->recon_more = 0u;
        int32_t erc = fw_fs_enum_dir(dir_live, 0xFFu, lp_pb_enum_live_cb);
        if (erc != 0 && pb->recon_count == 0u) {
            pb->reconcile_needed[card] = 0u;
            break;
        }
        uint32_t removed_batch = 0u;
        int aborted = 0;
        for (uint32_t i = 0u; i < pb->recon_count; i++) {
            if (lp_pb_recon_should_abort(st, drive, mgen)) {
                aborted = 1;
                break;
            }
            uint32_t fnum = 0u;
            if (!z52_lp_pb_parse_live_filename(pb->recon_names[i], &fnum)) continue;
            int all_scanned = 0;
            int exists = lp_pb_dcf_scan_stock(card, fnum, (uint32_t *)0, &all_scanned);
            if (!all_scanned) {
                aborted = 1;
                break;
            }
            if (!exists && z52_fs_mount_gen(drive) == mgen) {
                char full[Z52_LP_PB_REAL_PATH_CAP];
                z52_mem_copy64(full, dir_live, 16u);
                full[16] = '\\';
                z52_mem_copy64(full + 17, pb->recon_names[i], 13u);
                if (fw_fs_unlink(full) == 0) {
                    pb->orphans_deleted++;
                    removed_batch++;
                    removed_total++;
                }
            }
        }
        if (aborted) break;
        if (!pb->recon_more) {
            pb->reconcile_needed[card] = 0u;
            break;
        }
        /* Advance cursor only past surviving files; unlinked orphans dropped out of dir. */
        pb->recon_skip += (pb->recon_count - removed_batch);
    }
    if (removed_total > 0u) {
        lp_pb_cache_invalidate_mgen(pb, mgen);
    }
}

void z52_lp_pb_track_photo(z52_live_photo_state_t *st, uint32_t fid, uint32_t mgen,
                           char drive, uint32_t file_num) {
    z52_lp_pb_state_t *pb = &st->pb;
    if (pb->track_fid == fid && pb->track_mgen == mgen) return;
    pb->track_fid = fid;
    pb->track_mgen = mgen;
    pb->track_file_num = file_num;
    pb->track_drive = drive;
    pb->track_orig_path[0] = '\0';
    void *ref = lp_fw_dcf_get_ref(fid);
    if (ref) {
        const char *op = lp_fw_dcf_ref_get_path(ref);
        if (op) {
            uint32_t n = 0u;
            while (n + 1u < Z52_LP_PB_PATH_CAP && op[n] != '\0') {
                pb->track_orig_path[n] = op[n];
                n++;
            }
            pb->track_orig_path[n] = '\0';
        }
        lp_fw_dcf_put_ref(ref);
    }
}

void z52_lp_pb_sync_deletes(z52_live_photo_state_t *st, int in_single, uint32_t cur_fid) {
    z52_lp_pb_state_t *pb = &st->pb;
    if (__atomic_load_n(&pb->redirect_active, __ATOMIC_ACQUIRE) != Z52_LP_PB_REDIR_IDLE ||
        __atomic_load_n(&st->mux_state, __ATOMIC_ACQUIRE) != Z52_LIVE_MUX_IDLE ||
        __atomic_load_n(&st->capture_state, __ATOMIC_ACQUIRE) != Z52_LIVE_CAP_IDLE ||
        z52_cam_is_recording()) {
        return;
    }

    /* Path A: Instant single-photo delete detection for the tracked Playback image */
    if (pb->track_fid != 0u && (!in_single || cur_fid != pb->track_fid)) {
        uint32_t mgen = z52_fs_mount_gen(pb->track_drive);
        if ((mgen & 1u) != 0u && mgen == pb->track_mgen) {
            void *ref = lp_fw_dcf_get_ref(pb->track_fid);
            if (ref) {
                lp_fw_dcf_put_ref(ref);
            } else if (pb->track_orig_path[0] != '\0' &&
                       fw_fs_file_exists(pb->track_orig_path) < 0 &&
                       z52_fs_mount_gen(pb->track_drive) == pb->track_mgen) {
                uint32_t n = z52_lp_unlink_companions(pb->track_drive, pb->track_file_num);
                if (n > 0u) {
                    pb->orphans_deleted += n;
                    z52_lp_pb_cache_invalidate(st, pb->track_fid);
                }
            }
        }
        pb->track_fid = 0u;
        pb->track_orig_path[0] = '\0';
    }

    /* Path B: Detect any stock DCF total file-count decrease (single/multi/grid/delete-all)
     * and sweep orphaned DCIM/100LIVE_/ files on the affected card slot. */
    for (uint32_t card = 0u; card < 2u; card++) {
        char drive = (card == 1u) ? 'B' : 'A';
        uint32_t mgen = z52_fs_mount_gen(drive);
        if ((mgen & 1u) == 0u) {
            pb->dcf_last_mgen[card] = 0u;
            pb->dcf_last_total[card] = 0u;
            pb->reconcile_needed[card] = 0u;
            continue;
        }
        uint32_t total = 0u;
        int all_scanned = 0;
        if (!lp_pb_dcf_scan_stock(card, 0u, &total, &all_scanned) || !all_scanned) {
            continue;
        }
        if (pb->dcf_last_mgen[card] != mgen) {
            pb->dcf_last_mgen[card] = mgen;
            pb->dcf_last_total[card] = total;
            pb->reconcile_needed[card] = 0u;
        } else {
            if (total < pb->dcf_last_total[card]) {
                pb->reconcile_needed[card] = 1u;
            }
            pb->dcf_last_total[card] = total;
        }
        if (pb->reconcile_needed[card]) {
            lp_pb_reconcile_live_dir(st, card, mgen);
        }
    }
}
