#ifndef Z52_MP_DISP_H
#define Z52_MP_DISP_H

#include <stdint.h>

/*
 * Layer 2 (runtime/drivers/): Pure-RO MoviePlay LCD 3:2 full-screen display
 * rect arbitrator (0 new Loader slots).
 *
 * Multiple features (live_photo, h265_opengate, nraw_opengate) need MoviePlay
 * to display verified 3:2 clips full-screen on the 3:2 LCD (1024x680) instead
 * of Nikon's stock 16:9 letterbox (1024x576 centered at y=52..628), while
 * leaving EVF (entry[1]) and HDMI (entry[2..3]) 100% stock.
 *
 * This driver arbitrates both MoviePlay worker callback slots:
 *   - Task 1 (FW_MP_TASK1_CB_SLOT_VA): on bit 0 (OPEN), queries registered
 *     owners in priority order (LIVE_PHOTO -> H265_OG -> NRAW_OG), latches
 *     (cur_fid, is_3_2), and patches LCD entry[0]; on bit 24 (DISP_SW),
 *     re-patches LCD entry[0] for the latched 3:2 session.
 *   - Task 2 (FW_MP_TASK2_CB_SLOT_VA): idempotently re-patches LCD entry[0]
 *     for the latched 3:2 session right before Task 2 consumes
 *     FW_MP_DISP_RECTS_VA, closing the 0x40726874..0x407268E4 display-switch
 *     race window.
 *
 * Zero writable .data/.bss, zero libc, zero runtime/ui dependency.
 */

typedef int (*z52_mp_disp_query_fn_t)(uint32_t cur_fid, uint16_t info_w, uint16_t info_h);

enum {
    Z52_MP_DISP_OWNER_LIVE_PHOTO = 0u,
    Z52_MP_DISP_OWNER_H265_OG    = 1u,
    Z52_MP_DISP_OWNER_NRAW_OG    = 2u,
    Z52_MP_DISP_OWNER_MAX        = 3u,
};

/* Pure helper: validate stock 16:9 LCD entry[0] geometry
 * (stride=1024, buf_h=576, rect=(0, 52, 1024, 628)) and rewrite ONLY
 * buf_h=680, y0=0, y1=680 in place. Returns 1 if patched, 0 otherwise. */
int z52_mp_disp_patch_lcd_rect(uint8_t rect[28]);

/* Register an owner 3:2 query callback and CAS-install both Task 1 & Task 2
 * dispatchers (rolling back Task 1 if Task 2 fails). Returns 1 on success,
 * 0 on invalid arguments or unexpected foreign callback slot contents. */
int z52_mp_disp_set(uint32_t owner, z52_mp_disp_query_fn_t fn);

/* Clear an owner callback. Restores stock Task 1 & Task 2 callback pointers
 * only when all owners are cleared AND FW_PB_MOVIEPLAY_ACTIVE_VA == 0. */
void z52_mp_disp_clear(uint32_t owner);

/* Return bitmask of currently registered owners (diagnostics / tests). */
uint32_t z52_mp_disp_active_mask(void);

/* Lock-safe reader for Nikon's parsed NCTG RAM cache (FW_NCTG_PARSED_VA).
 * Acquires FW_NCTG_MUTEX_VA, verifies FW_NCTG_CACHE_FID_VA == cur_fid, and
 * copies any non-NULL output fields. Returns 1 on cache hit, 0 otherwise. */
int z52_mp_disp_read_nctg_snapshot(
    uint32_t cur_fid,
    uint32_t *out_tag101_wh,
    uint16_t *out_proxy_flag,
    uint16_t *out_orig_w,
    uint16_t *out_orig_h,
    uint8_t  *out_proxy_valid);

#endif /* Z52_MP_DISP_H */
