#ifndef Z52_MP_DISP_H
#define Z52_MP_DISP_H

#include <stdint.h>

/*
 * Layer 2 (runtime/drivers/): Pure-RO MoviePlay & Playback Cover LCD 3:2
 * full-screen display rect arbitrator (0 new Loader slots).
 *
 * Multiple features (live_photo, h265_opengate, nraw_opengate) need verified
 * 3:2 clips to display full-screen on the 3:2 LCD instead of Nikon's stock
 * 16:9 letterbox, while leaving EVF and HDMI 100% stock:
 *   1. MoviePlay Task 1 (FW_MP_TASK1_CB_SLOT_VA) & Task 2 (FW_MP_TASK2_CB_SLOT_VA):
 *      rewrites LCD entry[0] (1024x576 @ y=52..628 -> 1024x680 @ y=0..680).
 *   2. Single-image Playback Decode/Resize Worker (FW_PB_DEC_CB_SLOT_VA):
 *      rewrites LCD 16:9 cover rect (y=52..54, h=574/576 -> 1024x682 @ y=0, plus
 *      Overview/Histogram 16:9 sub-viewports -> 3:2 centered) for verified 3:2
 *      H.265 OpenGate (.MOV) and N-RAW OpenGate (.NEV / .MP4 proxy) clips with
 *      NCM2 (1920x1080) or NCM1 (640x360) preview JPEGs, keeping
 *      [img_info+0x39A/0x39C] untouched for JPEG SOF checks.
 *
 * Zero writable .data/.bss, zero libc, zero runtime/ui dependency.
 */

typedef int (*z52_mp_disp_query_fn_t)(uint32_t cur_fid, uint16_t info_w, uint16_t info_h);
/* Optional desqueeze ratio callback: returns 0 (off) or 1..7 matching the
 * monitor presets (1.25, 1.30, 1.33, 1.50, 1.60, 1.80, 2.00). */
typedef uint32_t (*z52_mp_disp_ratio_fn_t)(void);

enum {
    Z52_MP_DISP_OWNER_LIVE_PHOTO = 0u,
    Z52_MP_DISP_OWNER_H265_OG    = 1u,
    Z52_MP_DISP_OWNER_NRAW_OG    = 2u,
    Z52_MP_DISP_OWNER_MAX        = 3u,
};

typedef struct z52_mp_disp_nctg {
    uint32_t tag101_wh;     /* +0x0C4: 0x0A000F00 = H.265 3840x2560, 0x08700F00 = 3840x2160 */
    uint32_t tone_tag;      /* +0x0B0: 1=SDR (or Multi-Log), 2=N-Log, 3=HLG */
    uint16_t main_w;        /* +0x0A4: NCTG main width  (4032 / 6048 for NEV) */
    uint16_t main_h;        /* +0x0A6: NCTG main height (2688 / 4032 for 3:2 NEV) */
    uint16_t proxy_flag;    /* +0x0FA: 1 = proxy, 0 = main */
    uint16_t orig_w;        /* +0x102: tag 0x1015 proxy original width */
    uint16_t orig_h;        /* +0x104: tag 0x1015 proxy original height */
    uint8_t  proxy_valid;   /* +0x106: 1 when tag 0x1015 parsed */
    uint8_t  is_log;        /* 1 iff N-Log (+0xB0==2) or S-Log3/Log3G10 (+0xB0==1 + +0x360) */
} z52_mp_disp_nctg_t;

/* Pure helper (MoviePlay): validate stock 16:9 LCD entry[0] geometry
 * (stride=1024, buf_h=576, rect=(0, 52, 1024, 628)) and rewrite ONLY
 * buf_h=680, y0=0, y1=680 in place. Returns 1 if patched, 0 otherwise. */
int z52_mp_disp_patch_lcd_rect(uint8_t rect[28]);

/* Desqueeze-aware forms used by the MoviePlay and cover-preview dispatchers.
 * is_3_2 selects the 3:2 base (1024x680 MoviePlay / 1024x682 cover) or the
 * stock 16:9 base; ratio_idx selects the display squeeze reversal. The
 * original functions above remain the ratio=0, is_3_2=1 behavior. */
int z52_mp_disp_patch_lcd_rect_ex(
    uint8_t rect[28], uint32_t is_3_2, uint32_t ratio_idx);

/* Pure helper (Single-image Playback cover): validate LCD buffer (1024x682)
 * and 16:9 letterboxed destination rect (full-screen 1024x574/576 @ y=52..54
 * or Overview/Histogram sub-viewport), expanding vertically centered to 3:2
 * (even-aligned for IMPRSZ). Returns 1 if patched, 0 otherwise. */
int z52_mp_disp_patch_pb_cover_rect(
    uint16_t buf_w, uint16_t buf_h,
    uint16_t *dst_x, uint16_t *dst_y,
    uint16_t *dst_w, uint16_t *dst_h);

int z52_mp_disp_patch_pb_cover_rect_ex(
    uint16_t buf_w, uint16_t buf_h,
    uint16_t *dst_x, uint16_t *dst_y,
    uint16_t *dst_w, uint16_t *dst_h,
    uint32_t is_3_2, uint32_t ratio_idx);

/* Register an owner 3:2 query callback and CAS-install MoviePlay Task 1/2
 * and Playback Decode Worker dispatchers (rolling back cleanly on any failure).
 * Returns 1 on success, 0 on invalid arguments or foreign slot contents. */
int z52_mp_disp_set(uint32_t owner, z52_mp_disp_query_fn_t fn);

/* Register/clear the optional desqueeze ratio callback. Slot 1..3 wrappers
 * stay installed while this callback is registered; with ratio 0 every path
 * retains the stock / 3:2-owner behavior. */
int z52_mp_disp_set_desqueeze(z52_mp_disp_ratio_fn_t fn);
void z52_mp_disp_clear_desqueeze(void);

/* Clear an owner callback. Restores stock callback pointers only when all
 * owners (and pb_lut_owner for slot 3) are cleared AND FW_PB_MOVIEPLAY_ACTIVE_VA == 0. */
void z52_mp_disp_clear(uint32_t owner);

/* Arm/disarm single-image Playback static cover preview Custom Video 3D LUT
 * grading on FW_PB_DEC_CB_SLOT_VA (does not touch MoviePlay Task 1/2 slots).
 * Returns 1 on success, 0 on unmapped or foreign slot contents. */
int z52_mp_disp_set_pb_lut_owner(int enable);

/* Return bitmask of currently registered owners (diagnostics / tests). */
uint32_t z52_mp_disp_active_mask(void);

/* Lock-safe reader for Nikon's parsed NCTG RAM cache (FW_NCTG_PARSED_VA).
 * Acquires FW_NCTG_MUTEX_VA, verifies FW_NCTG_CACHE_FID_VA == cur_fid, and
 * populates *out. Returns 1 on cache hit, 0 otherwise. */
int z52_mp_disp_read_nctg_snapshot(uint32_t cur_fid, z52_mp_disp_nctg_t *out);

#endif /* Z52_MP_DISP_H */
