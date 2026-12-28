#ifndef Z52_LIVE_PHOTO_INTERNAL_H
#define Z52_LIVE_PHOTO_INTERNAL_H

#include "live_photo.h"
#include "fw_api.h"
#include "z52_pb_bridge_addrs.h"
#include "z52_gate.h"
#include "z52_ram.h"
#include "z52_mem.h"
#include "z52_rtos.h"
#include "z52_cam_state.h"
#include "z52_fs.h"

static inline void lp_fw_dcf_lock(void) {
    ((void (*)(void))(uintptr_t)FW_DCF_GLOBAL_LOCK_VA)();
}

static inline void lp_fw_dcf_unlock(void) {
    ((void (*)(void))(uintptr_t)FW_DCF_GLOBAL_UNLOCK_VA)();
}

static inline void *lp_fw_dcf_get_ref(uint32_t fid) {
    return ((void *(*)(uint32_t))(uintptr_t)FW_DCF_GET_REF_VA)(fid);
}

static inline void lp_fw_dcf_put_ref(void *ref) {
    ((void (*)(void *))(uintptr_t)FW_DCF_PUT_REF_VA)(ref);
}

static inline const char *lp_fw_dcf_ref_get_path(void *ref) {
    return ((const char *(*)(void *))(uintptr_t)FW_DCF_REF_GET_PATH_VA)(ref);
}

static inline void lp_fw_dcf_slot_lock(void *mtx) {
    ((void (*)(void *, uint32_t, uint32_t))(uintptr_t)FW_DCF_SLOT_LOCK_VA)(mtx, 0x64u, 0x64u);
}

static inline void lp_fw_dcf_slot_unlock(void *mtx) {
    ((void (*)(void *))(uintptr_t)FW_DCF_SLOT_UNLOCK_VA)(mtx);
}

static inline void *lp_fw_dcf_slot_find_dir(void *slot, uint32_t dir_num) {
    return ((void *(*)(void *, uint32_t))(uintptr_t)FW_DCF_SLOT_FIND_DIR_VA)(slot, dir_num);
}

static inline void *lp_fw_dcf_dir_find_node(void *dir, uint32_t fid) {
    return ((void *(*)(void *, uint32_t, void *))(uintptr_t)FW_DCF_DIR_FIND_NODE_VA)(dir, fid, (void *)0);
}

static inline z52_live_photo_state_t *lp_state(void) {
#ifdef Z52_RAM_LIVE_PHOTO_VA
    return (z52_live_photo_state_t *)(uintptr_t)Z52_RAM_LIVE_PHOTO_VA;
#else
#  error "Z52_RAM_LIVE_PHOTO_VA must be provided by generated z52_ram_slots.h"
#endif
}

typedef struct lp_fs_ctx {
    z52_live_photo_state_t *st;
    char drive;
    uint32_t mount_gen;
} lp_fs_ctx_t;

/* Core (live_photo.c) */
z52_live_photo_state_t *z52_lp_init_if_needed(void);
void     z52_lp_ensure_mux_task(z52_live_photo_state_t *st);
void     z52_lp_ensure_worker(z52_live_photo_state_t *st);
void     z52_lp_preempt_with_cooldown(z52_live_photo_state_t *st, uint64_t cooldown_us);
void     z52_lp_preempt_all(z52_live_photo_state_t *st);
uint8_t *z52_lp_snap_slot_va(const z52_live_photo_state_t *st, uint32_t slot);

/* DCIM scan & native FS adapter (live_photo_dcim.c) */
void z52_lp_init_io_ops(z52_live_io_ops_t *io, lp_fs_ctx_t *fctx,
                        z52_live_photo_state_t *st, char drive, uint32_t mount_gen);
int  z52_lp_decode_file_id(uint32_t fid, char *out_drive,
                           uint32_t *out_dir_num, uint32_t *out_file_num);
int  z52_lp_find_still_jpeg(z52_live_photo_state_t *st, uint32_t file_id,
                            char *out_drive, char out_path[64], char out_digits[5]);

/* Hooks & LiveView OSD badge (live_photo_hooks.c) */
void z52_lp_update_badge(z52_live_photo_state_t *st);

/* Stage 3A/3B/3C Playback eviction, badge & MoviePlay bridge (live_photo_pb.c) */
void z52_lp_pb_tick(z52_live_photo_state_t *st);
int  z52_lp_pb_bg_step(z52_live_photo_state_t *st);
int  z52_lp_pb_is_in_playback_or_mp(void);
void z52_lp_pb_cache_invalidate(z52_live_photo_state_t *st, uint32_t fid);

/* Playback delete synchronization & companion cleanup (live_photo_pb_sync.c) */
uint32_t z52_lp_unlink_companions(char drive, uint32_t file_num);
void     z52_lp_pb_track_photo(z52_live_photo_state_t *st, uint32_t fid, uint32_t mgen,
                               char drive, uint32_t file_num);
void     z52_lp_pb_sync_deletes(z52_live_photo_state_t *st, int in_single, uint32_t cur_fid);

/* Pure Stage 3B/3C helpers (host-testable) */
uint32_t z52_lp_pb_make_media_fid(uint32_t orig_fid, uint8_t is_mp4);
int      z52_lp_pb_format_real_mov_path(char drive, uint32_t file_num, char out[Z52_LP_PB_REAL_PATH_CAP]);
int      z52_lp_pb_format_real_android_path(char drive, uint32_t file_num, char out[Z52_LP_PB_REAL_PATH_CAP]);
int      z52_lp_pb_make_virt_path(const char *orig_path, uint8_t is_mp4, char out[Z52_LP_PB_PATH_CAP]);
int      z52_lp_pb_path_eq_ci(const char *a, const char *b);
void     z52_lp_pb_patch_dcf_record(const uint8_t orig_rec[Z52_LP_PB_REC_BYTES],
                                    uint8_t fake_rec[Z52_LP_PB_REC_BYTES],
                                    uint16_t width, uint16_t height);
int      z52_lp_pb_cache_lookup(const z52_lp_pb_state_t *pb, uint32_t fid, uint32_t mgen,
                                z52_lp_pb_cache_entry_t *out_ent);
void     z52_lp_pb_cache_store(z52_lp_pb_state_t *pb, const z52_lp_pb_cache_entry_t *ent);
int      z52_lp_pb_is_single_page(uint16_t kind, uint16_t page_id);
int      z52_lp_pb_is_movieplay_page(uint16_t kind, uint16_t page_id);
int      z52_lp_pb_trim_moov_buf(uint8_t *b, uint32_t got, uint32_t moov_sz, uint16_t trim);
int      z52_lp_pb_parse_seft_tail(const uint8_t tail32[32], uint32_t file_size,
                                   uint32_t *out_mp_base, uint32_t *out_mp_len);
int      z52_lp_pb_tail_seek_calc(uint32_t cur_pos, uint32_t mp_len, int64_t off,
                                  uint32_t whence, uint32_t *out_new_pos);
int      z52_lp_pb_parse_live_filename(const char *name, uint32_t *out_file_num);

#endif /* Z52_LIVE_PHOTO_INTERNAL_H */
